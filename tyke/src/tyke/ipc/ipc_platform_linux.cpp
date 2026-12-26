/**
 * @file ipc_platform_linux.cpp
 * @brief Linux 平台 IPC 实现。基于 Unix 域套接字 (SOCK_STREAM) + epoll 事件驱动模型的客户端和服务端。
 *
 *   I/O worker 按需扩容：Start 时先建 `io_worker_min_workers` 个，
 *   已建立连接数每跨过 `io_worker_threshold` 就追加 1 个，上限为
 *   `io_worker_max_workers`（默认 CPU 核数），只增不减。
 *
 * @warning 数据回调本身可能落在全局线程池上执行；I/O worker 只负责 framing、
 *          背压判断与派发，不要在 I/O 回调里做重活。
 *
 * @author Nick
 * @date 2026/04/19
 */

#ifndef _WIN32
    #include <fcntl.h>
    #include <sys/resource.h>

    #include <algorithm>
    #include <chrono>
    #include <atomic>
    #include <cerrno>
    #include <cstring>
    #include <deque>
    #include <mutex>
    #include <shared_mutex>
    #include <poll.h>
    #include <sys/epoll.h>
    #include <sys/eventfd.h>
    #include <sys/socket.h>
    #include <sys/un.h>
    #include <thread>
    #include <unistd.h>
    #include <unordered_map>

    #include "tyke/common/log_def.h"
    #include "tyke/common/tyke_utils.h"
    #include "tyke/component/thread_pool.h"
    #include <memory>

    #include "tyke/common/frame_consumer.h"
    #include "tyke/protocol/frame.h"
    #include "tyke/ipc/ipc_internal_platform.h"
    #include "tyke/protocol/frame_pipeline.h"

    #include "tyke/ipc/ipc_dispatch_queue.h"
    #include "tyke/ipc/ipc_budget.h"
    #include "tyke/common/transport_hook.h"

namespace tyke
{

    /// @brief fd 枯竭时监听 fd 的退避时长
    ///
    /// 100ms 是经验值：足够让客户端侧的 fd 释放、让告警落地，又不至于让
    /// "短暂 fd 紧张" 演变成明显的连接延迟。放在命名空间作用域而不是函数内
    /// `constexpr`，是为了能被 lambda 捕获——C++17 下局部 `constexpr` 变量被
    /// lambda 按值使用仍需显式捕获，漏掉就是编译错误。
    constexpr auto kListenerRearmDelay = std::chrono::milliseconds(100);
    class ClientConnectionImplLinux : public IClientConnectionImpl
    {
    public:
        ClientConnectionImplLinux() = default;

        ~ClientConnectionImplLinux() override
        {
            Close();
        }

        /** @brief 连接到抽象域套接字 (@tyke_<name>)。设置 SO_RCVTIMEO/SO_SNDTIMEO。
         *        使用非阻塞 connect + poll 实现连接超时，与 Windows WaitNamedPipe 行为对齐。
         */
        BoolResult Connect(std::string_view server_name, const uint32_t timeout_ms, const uint32_t rw_timeout_ms) override
        {
            LOG_INFO("ipc client connecting to: {}", server_name);
            // 给出具体的非法原因，而不是笼统的 "invalid server name"。
            if (std::string detail; utils::ValidateServerName(server_name, &detail) !=
                                    utils::ServerNameError::kOk)
            {
                return Status::Err("invalid server name '" + std::string(server_name) +
                                   "': " + detail);
            }
            if (server_name.size() + 5 >= sizeof(sockaddr_un::sun_path) - 1)
                return Status::Err("server name too long for unix domain socket: " +
                                   std::to_string(server_name.size()));
            {
                std::lock_guard<std::mutex> lock(fd_mutex_);
                if (fd_ >= 0)
                {
                    (void) shutdown(fd_, SHUT_RDWR);
                    close(fd_);
                    fd_ = -1;
                }
                fd_ = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
                if (fd_ < 0)
                    return Status::Err("socket creation failed");
                // 复用实例重新连接时，closed_ 必须复位。
                closed_.store(false, std::memory_order_release);
            }
            // 与 Windows 行为对齐：rw_timeout_ms=0 表示不设置超时（无限等待）
            {
                std::lock_guard<std::mutex> fd_lock(fd_mutex_);
                if (rw_timeout_ms > 0)
                {
                    timeval tv{};
                    tv.tv_sec  = rw_timeout_ms / 1000;
                    tv.tv_usec = (rw_timeout_ms % 1000) * 1000;
                    setsockopt(fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
                    setsockopt(fd_, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
                }
                snd_timeout_ms_ = rw_timeout_ms;
            }
            sockaddr_un addr{};
            addr.sun_family  = AF_UNIX;
            addr.sun_path[0] = '\0';
            // 必须先把 string_view 落成 std::string 再交给 snprintf("%s")。
            // string_view::data() **不保证 NUL 结尾**，直接当 C 字符串传会读到
            // view 边界之外（未定义行为）。Windows 侧本来就是 std::string 拼接，
            // 没这个问题。
            const std::string socket_name = "tyke_" + std::string(server_name);
            snprintf(addr.sun_path + 1, sizeof(addr.sun_path) - 1, "%s", socket_name.c_str());
            const int ret = connect(fd_, reinterpret_cast<sockaddr *>(&addr),
                                    sizeof(sa_family_t) + strlen(addr.sun_path + 1) + 1);
            if (ret < 0 && errno == EINPROGRESS)
            {
                pollfd pfd{};
                pfd.fd             = fd_;
                pfd.events         = POLLOUT;
                const int poll_ret = poll(&pfd, 1, static_cast<int>(timeout_ms));
                if (poll_ret <= 0)
                {
                    Close();
                    return Status::Err("connect timeout for: " + std::string(server_name));
                }
                int so_error  = 0;
                socklen_t len = sizeof(so_error);
                getsockopt(fd_, SOL_SOCKET, SO_ERROR, &so_error, &len);
                if (so_error != 0)
                {
                    Close();
                    return Status::Err(std::string("connect failed for: ") + std::string(server_name) +
                                       " errno=" + std::to_string(so_error));
                }
            }
            else if (ret < 0)
            {
                Close();
                return Status::Err(std::string("connect failed for: ") + std::string(server_name));
            }
            // 连接成功，恢复阻塞模式
            const int flags = fcntl(fd_, F_GETFL, 0);
            fcntl(fd_, F_SETFL, flags & ~O_NONBLOCK);
            return Status::Ok();
        }

        /** @brief 通过域套接字写入数据。使用 SO_SNDTIMEO 控制超时，与 Windows 超时参数对齐。 */
        BoolResult Write(const void *data, const size_t size, const uint32_t timeout_ms) override
        {
            if (size > static_cast<size_t>(kProtocolMaxMessageLen))
            {
                return Status::Err(InternalErrorCode::kMessageTooLarge,
                                   "message size " + std::to_string(size) + " exceeds limit " +
                                       std::to_string(kProtocolMaxMessageLen));
            }
            // 按请求覆盖发送超时，与 Windows 行为对齐。
            {
                std::lock_guard<std::mutex> fd_lock(fd_mutex_);
                if (fd_ >= 0 && snd_timeout_ms_ != timeout_ms)
                {
                    timeval tv{};
                    tv.tv_sec  = timeout_ms / 1000;
                    tv.tv_usec = (timeout_ms % 1000) * 1000;
                    if (setsockopt(fd_, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) == 0)
                        snd_timeout_ms_ = timeout_ms;
                }
            }
            bool expected = false;
            if (!in_use_.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
                return Status::Err("connection busy: concurrent operation detected");
            struct ScopedRelease
            {
                std::atomic<bool> &flag;
                ~ScopedRelease() { flag.store(false, std::memory_order_release); }
            } guard{in_use_};
            if (size <= frame::kFragmentChunkSize)
            {
                std::vector<uint8_t> frame;
                frame.reserve(frame::kFrameHeaderSize + size);
                frame::FrameParser::EncodeLe32(static_cast<uint32_t>(size + 1), frame);
                frame.push_back(frame::kMsgData);
                frame.insert(frame.end(), static_cast<const uint8_t *>(data),
                             static_cast<const uint8_t *>(data) + size);
                return WriteExact(frame.data(), frame.size());
            }

            const auto *ptr  = static_cast<const uint8_t *>(data);
            size_t remaining = size;
            size_t offset    = 0;
            while (remaining > 0)
            {
                const size_t chunk_size = std::min(remaining, static_cast<size_t>(frame::kFragmentChunkSize));
                // 分片载荷：8 字节分片头 + 数据块，直接按最终布局拼接。
                std::vector<uint8_t> fragment_payload;
                fragment_payload.reserve(frame::kFragmentHeaderSize + chunk_size);
                frame::FrameParser::EncodeLe32(static_cast<uint32_t>(size), fragment_payload);
                frame::FrameParser::EncodeLe32(static_cast<uint32_t>(offset), fragment_payload);
                fragment_payload.insert(fragment_payload.end(), ptr, ptr + chunk_size);
                auto frame        = frame::FrameParser::BuildFrame(frame::kMsgDataFragment, fragment_payload);
                auto write_result = WriteExact(frame.data(), frame.size());
                if (!write_result)
                    return write_result;
                ptr += chunk_size;
                offset += chunk_size;
                remaining -= chunk_size;
            }
            return Status::Ok();
        }

        /** @brief 写入一段已构建好的传输帧，不再封帧（用于批量帧等原始传输）。 */
        BoolResult WriteFrame(const void *data, const size_t size, const uint32_t timeout_ms) override
        {
            // 同 Write，fd_ 必须在锁内取快照。
            {
                std::lock_guard<std::mutex> fd_lock(fd_mutex_);
                if (fd_ >= 0 && snd_timeout_ms_ != timeout_ms)
                {
                    timeval tv{};
                    tv.tv_sec  = timeout_ms / 1000;
                    tv.tv_usec = (timeout_ms % 1000) * 1000;
                    if (setsockopt(fd_, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) == 0)
                        snd_timeout_ms_ = timeout_ms;
                }
            }
            bool expected = false;
            if (!in_use_.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
                return Status::Err("connection busy: concurrent operation detected");
            struct ScopedRelease
            {
                std::atomic<bool> &flag;
                ~ScopedRelease() { flag.store(false, std::memory_order_release); }
            } guard{in_use_};
            return WriteExact(static_cast<const uint8_t *>(data), size);
        }

        /** @brief 从域套接字循环读取。poll 超时 + recv，持续提取帧/重组分片，通过回调交付完整消息。
         * 线程模型：读与写使用**独立的守卫**（read_in_use_ / in_use_），
         * 允许一个线程阻塞在 ReadLoop 接收推送、另一个线程并发 Write。
         * 接收缓冲与分片重组状态挂在成员上，超时返回后再次进入 ReadLoop 不会
         * 丢掉未拼完整的半帧。
         */
        ReadLoopResult ReadLoop(const ClientRecvDataCallback &callback, uint32_t timeout_ms,
                                IFrameConsumer *frames) override
        {
            bool expected = false;
            if (!read_in_use_.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
                return ReadLoopResult::Error("read loop: connection busy (concurrent read detected)");
            struct ScopedRelease
            {
                std::atomic<bool> &flag;
                ~ScopedRelease() { flag.store(false, std::memory_order_release); }
            } guard{read_in_use_};
            uint8_t chunk[131072];
            while (true)
            {
                // 每轮先看是否已被主动关闭。Close() 会先 shutdown() 再
                // 置 closed_，被唤醒的读线程据此区分"主动关闭"和"对端断开"。
                if (closed_.load(std::memory_order_acquire))
                    return ReadLoopResult::ClosedByLocal();

                // 在 recv() 之前使用带超时的 poll()，使超时行为与 Windows WaitForSingleObject 路径一致。
                // timeout_ms == kIpcInfiniteTimeout(0xFFFFFFFF) 转型为 int 后为 -1，即 poll 的无限等待，
                // 与 Windows 侧 INFINITE 语义对齐。
                const int watch_fd = Fd();
                if (watch_fd < 0)
                    return ReadLoopResult::ClosedByLocal();
                pollfd pfd{};
                pfd.fd             = watch_fd;
                pfd.events         = POLLIN;
                const int poll_ret = poll(&pfd, 1, static_cast<int>(timeout_ms));
                if (poll_ret < 0)
                {
                    if (errno == EINTR)
                        continue;
                    return ReadLoopResult::Error("poll failed with errno " + std::to_string(errno));
                }
                if (poll_ret == 0)
                    return ReadLoopResult::Timeout(timeout_ms);

                // Close() 里的 shutdown() 会让 poll 立刻返回。此时 fd 可能
                // 已被关闭（甚至被复用），必须重新取一次再决定要不要 recv。
                if (closed_.load(std::memory_order_acquire))
                    return ReadLoopResult::ClosedByLocal();
                const int read_fd = Fd();
                if (read_fd < 0)
                    return ReadLoopResult::ClosedByLocal();

                const ssize_t n = recv(read_fd, chunk, sizeof(chunk), MSG_NOSIGNAL);
                if (n < 0)
                {
                    if (errno == EINTR)
                        continue;
                    // shutdown() 之后 recv 可能返回 ECONNRESET/ENOTCONN；
                    // 若这是主动关闭引起的，按"已关闭"处理而不是错误。
                    if (closed_.load(std::memory_order_acquire))
                        return ReadLoopResult::ClosedByLocal();
                    // ECONNRESET / ENOTCONN 表示对端已经消失。它不是
                    // "协议错误"，与 EOF 归为同一类"对端已关闭"——调用方通常
                    // 需要的是"重连"而不是"报警"。
                    if (errno == ECONNRESET || errno == ENOTCONN || errno == EPIPE)
                        return ReadLoopResult::PeerClosed();
                    return ReadLoopResult::Error("recv failed with errno " + std::to_string(errno));
                }
                if (n == 0)
                {
                    // 对端有序关闭（EOF）。这是**正常结束**，不是 IO 错误。
                    return ReadLoopResult::PeerClosed();
                }
                raw_buf_.insert(raw_buf_.end(), chunk, chunk + n);
                if (frames == nullptr)
                {
                    return ReadLoopResult::Error("client frame consumer not installed");
                }
                // 协议状态跨 ReadLoop 调用保留（读超时后再次进入要能接着上次的位置）。
                if (!frame_state_)
                {
                    frame_state_ = frames->NewConnection();
                }
                auto outcome = frames->ConsumeClient(*frame_state_, raw_buf_, plain_buf_);
                // 逐条交付本轮解析出的逻辑消息（批量帧按子消息边界拆分）；
                // 错误前已完整解析的消息仍然先交付，再返回错误结束读循环。
                for (const auto &msg : outcome.messages)
                {
                    if (callback(msg))
                    {
                        plain_buf_.clear();
                        return ReadLoopResult::StoppedByCallback();
                    }
                }
                plain_buf_.clear();
                if (outcome.failed)
                {
                    return ReadLoopResult::Error(outcome.error);
                }
            }
            // 正常不可达：n == 0 已在上面按 kPeerClosed 返回。
            return ReadLoopResult::PeerClosed();
        }

        /**
         * @brief 关闭客户端连接：唤醒阻塞的读线程、close(fd)、清空重组缓冲区。
         *
         * 与 Windows 的 `CancelIoEx(pipe_, nullptr)` 对齐。
         *
         * Linux 的 `close(fd)` **不会**唤醒阻塞在该 fd 上的 `poll()`/`recv()`，
         * 因此只 close 会让调用方的 `read_thread_.join()` 永久挂住。
         *
         * `shutdown(fd, SHUT_RDWR)` 才是 Linux 上"取消挂起 I/O"的正确手段：
         * 它让阻塞中的 poll() 返回、recv() 返回 0。
         */
        void Close() override
        {
            LOG_INFO("ipc client closing connection");
            int fd = -1;
            {
                std::lock_guard<std::mutex> lock(fd_mutex_);
                // 先置标志：被唤醒的读线程据此知道这是主动关闭。
                closed_.store(true, std::memory_order_release);
                fd = fd_;
                if (fd >= 0)
                {
                    // 关键：唤醒阻塞在 poll()/recv() 上的线程。
                    // 忽略返回值：对端已断开时 shutdown 可能返回 ENOTCONN，
                    // 这不影响"fd 即将被关闭"的结论。
                    (void) shutdown(fd, SHUT_RDWR);
                    close(fd);
                    fd_ = -1;
                }
            }
            frame_state_.reset();
            raw_buf_.clear();
            plain_buf_.clear();
        }

        bool IsValid() const override
        {
            std::lock_guard<std::mutex> lock(fd_mutex_);
            return fd_ >= 0;
        }

        /// @brief 取当前 fd 的快照（线程安全）。已关闭时返回 -1。
        [[nodiscard]] int Fd() const
        {
            std::lock_guard<std::mutex> lock(fd_mutex_);
            return fd_;
        }

    private:
        BoolResult WriteExact(const void *data, size_t size) const
        {
            const int fd = Fd();
            if (fd < 0)
                return Status::Err("write failed: connection closed");
            auto ptr         = static_cast<const uint8_t *>(data);
            size_t remaining = size;
            while (remaining > 0)
            {
                const ssize_t sent = send(fd, ptr, remaining, MSG_NOSIGNAL);
                if (sent < 0)
                {
                    if (errno == EINTR)
                        continue;
                    return Status::Err("send failed with errno " + std::to_string(errno));
                }
                if (sent == 0)
                    return Status::Err("send returned 0");
                ptr += sent;
                remaining -= sent;
            }
            return Status::Ok();
        }

        /// @brief fd 及其状态
        ///
        /// 读线程可能在 `poll()`/`recv()` 里阻塞，而 `Close()` 来自另一个线程。
        /// 用互斥保护 fd 的读取与关闭，避免"关掉之后又被读到旧值"以及
        /// "读到 -1 之后又去 recv"。`closed_` 用原子是因为读循环每轮都要查。
        mutable std::mutex fd_mutex_;
        int fd_ = -1;
        /// @brief 当前生效的发送超时（ms），由 fd_mutex_ 保护
        uint32_t snd_timeout_ms_ = 0;
        std::atomic<bool> closed_{false};
        /// @brief 分片重组状态
        /// @brief 协议层私有的读循环状态（半帧/分片重组），随连接存活。
        std::unique_ptr<IFrameState> frame_state_;
        // 读/写各自独立的守卫：in_use_ 保护写路径，read_in_use_ 保护读路径，
        // 二者可并发，从而支持"一条连接同时收发"（全双工长连接）。
        std::atomic<bool> in_use_{false};
        std::atomic<bool> read_in_use_{false};
        // 跨 ReadLoop 调用保留的接收缓冲：一次超时返回不得丢弃尚未拼完整的半帧。
        std::vector<uint8_t> raw_buf_;
        std::vector<uint8_t> plain_buf_;
    };

    constexpr int kMaxEvents = 100;

    /// @brief listen_fd_ 与 wakeup_fd_ 在 epoll_event.data.ptr 里的哨兵
    ///
    /// 客户端事件的 data.ptr 存的是 **ClientId**（u64 正好填满 8 字节的
    /// data 联合体）；这两个静态标记用来区分"监听 fd / 唤醒 fd / 某条连接"。
    ///
    /// 为什么存 ClientId 而不是 ctx 指针：事件从内核返回到被处理之间存在
    /// 窗口，期间该连接可能已被别的线程关闭并释放，解指针就是
    /// use-after-free。存 ClientId 后，
    /// 事件到达时持 `mutex_` 做一次 O(1) 哈希查找拿 shared_ptr 拷贝即可，
    /// 生命周期天然安全——这也正是 Windows IOCP 的做法（完成包 key
    /// 就是 client_id，随后在 clients_ 里 find）。
    ///
    /// 两个哨兵的地址一定非 0，而 ClientId 从 1 开始分配，因此三者不会混淆。
    inline char kListenTagStorage = 0;
    inline char kWakeupTagStorage = 0;
    inline char *const kListenTag = &kListenTagStorage;
    inline char *const kWakeupTag = &kWakeupTagStorage;

    // Linux 与 Windows 均使用多个对称 I/O worker：Linux worker 共享同一 epoll fd
    // 并用 EPOLLONESHOT 保证同一连接一次只被一个 worker 处理；Windows worker 从
    // 同一 IOCP 完成端口取包。worker 数按连接数与阈值动态扩容。
    // 原子计数器，为每个客户端生成唯一 ClientId。与 Windows 端 g_next_client_id 对齐：
    // 以永不复用的单调计数器作为 map 键和业务标识，避免以原始 fd 为键时，
    // fd 在 close 后被 accept4 复用而发生的身份串扰 / 错误关闭。
    static std::atomic<ClientId> g_next_linux_client_id{1};

    class ServerImplLinux : public IServerImpl, public std::enable_shared_from_this<ServerImplLinux>
    {
        struct ClientContext
        {
            int fd;
            ClientId cid = 0;
            std::vector<uint8_t> raw_recv_buf;
            std::vector<uint8_t> pending_writes;
            /// @brief pending_writes 的字节数
            ///
            /// 由 write_mutex 保护。
            size_t pending_write_bytes = 0;
            std::atomic<bool> writing{false};
            std::atomic<bool> closed{false};
            /// @brief 过载回包已入队：不再处理后续帧，待写排空后关闭。
            std::atomic<bool> closing{false};
            /// @brief 豁免逃生：该连接不占用跨连接/进程预算（由 SetConnectionExempt 设置）。
            std::atomic<bool> exempt{false};
            /// @brief 该连接已向跨连接/进程写预算保留的字节数（由 write_mutex 保护）。
            size_t reserved = 0;
            /// @brief 读侧过载：待回包的原始消息（由 write_mutex 保护，worker 直接调用过载回调前暂存，
            ///        避免在持 write_mutex 时重入 SendToClient）。
            std::vector<uint8_t> overload_raw;
            bool overload_pending = false;
            std::mutex write_mutex;
            /// @brief 分片重组状态
            /// @brief 协议层私有的每连接状态（分片重组等）：传输层只持有句柄。
            std::unique_ptr<IFrameState> frame_state;

            /// @brief 每连接串行派发器，与 Windows 侧同一实现。
            std::shared_ptr<PerConnectionDispatcher> dispatcher =
                std::make_shared<PerConnectionDispatcher>();

            /// @brief 每连接只构建一次的派发 handler/scheduler
            ///
            /// 生命周期：handler 持有 server 的 shared_ptr，保证回调执行期间
            /// 服务端对象仍然存活
            PerConnectionDispatcher::Handler dispatch_handler;
            PerConnectionDispatcher::Scheduler dispatch_scheduler;

            /// @brief 单次读缓冲大小，按 options.read_chunk_size 惰性分配。
            std::vector<uint8_t> read_buf;

            /// @brief 该 fd 是否已加入 epoll
            ///
            /// `Arm()` 第一次必须用 `EPOLL_CTL_ADD`，之后才是 `EPOLL_CTL_MOD`。
            /// 若一律用 MOD，内核对新 fd 返回 ENOENT，连接就永远进不了 epoll
            /// ——表现为"客户端连上了但服务端一条消息都收不到"。
            std::atomic<bool> registered{false};

            /// @brief 该连接当前是否处于"已 arm、等待事件"状态
            ///
            /// 由 `write_mutex` 保护。EPOLLONESHOT 下这个标志等价于
            /// "此刻没有 I/O worker 正在处理这条连接"。
            bool armed = false;

            /// @brief 处理期间有 SendToClient 想写入时置位
            ///
            /// 此时不能直接 arm（会与正在处理的 worker 撞车），只能登记需求，
            /// 由 worker 收尾时的统一 arm 把 EPOLLOUT 带上。由 `write_mutex` 保护。
            bool need_write_arm = false;

            explicit ClientContext(int f, ClientId c) : fd(f), cid(c), writing(false), closed(false)
            {
            }
        };

    public:
        ServerImplLinux() : running_(false), listen_fd_(-1), epoll_fd_(-1), wakeup_fd_(-1)
        {
        }

        /** @brief 启动 epoll 服务端：创建非阻塞监听套接字、绑定抽象域套接字、启动单线程事件循环。 */
        BoolResult Start(std::string_view server_name, ServerRecvDataCallback callback,
                         IFrameConsumer *frames) override
        {
            LOG_INFO("ipc server starting on: {}", server_name);
            // 给出具体的非法原因，而不是笼统的 "invalid server name"。
            if (std::string detail; utils::ValidateServerName(server_name, &detail) !=
                                    utils::ServerNameError::kOk)
            {
                return Status::Err(InternalErrorCode::kInvalidArgument,
                                   "invalid server name '" + std::string(server_name) + "': " + detail);
            }
            if (server_name.size() + 5 >= sizeof(sockaddr_un::sun_path) - 1)
                return Status::Err(InternalErrorCode::kInvalidArgument,
                                   "server name too long for unix domain socket: " +
                                       std::to_string(server_name.size()));
            if (running_.load())
                return Status::Err(InternalErrorCode::kAlreadyStarted, "server already running");
            if (frames == nullptr)
            {
                return Status::Err("frame consumer is required");
            }
            frames_      = frames;
            callback_    = std::move(callback);
            server_name_ = std::string(server_name);
            {
                const ServerOptions options = CurrentOptions();
                budget_.dispatch.set_limit(options.max_pending_bytes);
                budget_.write.set_limit(options.max_pending_write_bytes);
            }
            listen_fd_   = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
            if (listen_fd_ < 0)
                return Status::Err(InternalErrorCode::kConnectFailed, "socket creation failed");
            sockaddr_un addr{};
            addr.sun_family  = AF_UNIX;
            addr.sun_path[0] = '\0';
            // 必须先把 string_view 落成 std::string 再交给 snprintf("%s")。
            // string_view::data() **不保证 NUL 结尾**，直接当 C 字符串传会读到
            // view 边界之外（未定义行为）。Windows 侧本来就是 std::string 拼接，
            // 没这个问题。
            const std::string socket_name = "tyke_" + std::string(server_name);
            snprintf(addr.sun_path + 1, sizeof(addr.sun_path) - 1, "%s", socket_name.c_str());
            if (bind(listen_fd_, reinterpret_cast<sockaddr *>(&addr),
                     sizeof(sa_family_t) + strlen(addr.sun_path + 1) + 1) <
                0)
            {
                close(listen_fd_);
                return Status::Err(InternalErrorCode::kConnectFailed, "bind failed");
            }
            if (listen(listen_fd_, SOMAXCONN) < 0)
            {
                close(listen_fd_);
                return Status::Err(InternalErrorCode::kConnectFailed, "listen failed");
            }
            epoll_fd_ = epoll_create1(0);
            // 必须用 EFD_SEMAPHORE。
            //
            // 普通 eventfd 的语义是"一次 read 把整个计数清零"，也就是
            // **一次 write 唤醒所有等待者**（惊群）+ 只有第一个能读到值。
            // 多 worker 共享同一个 eventfd 时，这会导致 Stop() 只唤醒一个
            // worker，其余仍阻塞在 epoll_wait，join() 永久挂住。
            //
            // EFD_SEMAPHORE 让每次 read 只减 1，于是"N 次 write 唤醒 N 个
            // worker"，与 Windows IOCP 的 N 次 PostQueuedCompletionStatus
            // 语义逐字一致。
            wakeup_fd_ = eventfd(0, EFD_NONBLOCK | EFD_SEMAPHORE);
            if (epoll_fd_ < 0 || wakeup_fd_ < 0)
            {
                close(listen_fd_);
                if (epoll_fd_ >= 0)
                    close(epoll_fd_);
                if (wakeup_fd_ >= 0)
                    close(wakeup_fd_);
                return Status::Err(InternalErrorCode::kConnectFailed, "epoll/eventfd creation failed");
            }
            epoll_event ev{};
            // 用 data.ptr + 哨兵代替 data.fd。
            ev.events   = EPOLLIN | EPOLLONESHOT;
            ev.data.ptr = kListenTag;
            epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, listen_fd_, &ev);
            ev.events   = EPOLLIN;
            ev.data.ptr = kWakeupTag;
            epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, wakeup_fd_, &ev);

            // 先尝试把 soft 抬到 hard（默认开），再按结果算预算。
            RaiseFdLimitIfRequested();
            if (auto budget = CheckFdBudget(); !budget)
            {
                close(listen_fd_);
                close(epoll_fd_);
                close(wakeup_fd_);
                listen_fd_ = epoll_fd_ = wakeup_fd_ = -1;
                return Status::Err(budget.error());
            }

            OpenReserveFd();

            running_ = true;
            // 先解析扩容参数，`ResolveIoThreadCount()` 依赖 `growth_.initial`。
            ResolveWorkerGrowthPlan();
            const uint32_t io_threads = ResolveIoThreadCount();
            {
                std::lock_guard<std::mutex> lock(workers_mutex_);
                workers_.reserve(io_threads);
                for (uint32_t i = 0; i < io_threads; ++i)
                {
                    workers_.emplace_back(&ServerImplLinux::WorkerProc, this);
                }
            }
            LOG_INFO("epoll server started with {} worker(s), mode=on-demand, cap={}, threshold={}",
                     io_threads, growth_.cap, growth_.threshold);
            return Status::Ok();
        }

        /// @brief 启动时的 I/O worker 数：按需扩容的初始值。
        uint32_t ResolveIoThreadCount() const
        {
            return growth_.initial;
        }

        /**
         * @brief 按需扩容的解析结果
         * 字段在 `Start()` 内解析一次，之后只读，无需加锁。
         */
        struct WorkerGrowthPlan
        {
            uint32_t threshold = 0; ///< 每个 worker 承载的连接数阈值（非连接上限）。
            uint32_t cap       = 0; ///< worker 数量硬上限。
            uint32_t initial   = 0; ///< 启动时创建的 worker 数。
        };

        /**
         * @brief 解析按需扩容参数
         *
         * 只在 `Start()` 调用一次，结果写入 `growth_`；`Start()` 之后
         * `options_` 按约定只读，因此运行期扩容路径不再取 `options_mutex_`。
         *
         * 归一化规则：
         * - `io_worker_threshold == 0` → 默认值（当前 16；0 不能做除数）；
         * - `io_worker_max_workers == 0` → CPU 核数；**显式值优先**，不会被
         *   CPU 核数改小，只夹到 `kIpcMaxIoThreads(64)` 防线程爆炸；
         * - `io_worker_min_workers == 0` → 1，且不超过上限。
         */
        void ResolveWorkerGrowthPlan()
        {
            growth_                     = WorkerGrowthPlan{};
            const ServerOptions options = CurrentOptions();

            unsigned hw = std::thread::hardware_concurrency();
            if (hw == 0)
                hw = kIpcMinIoThreads;

            // 手动配置的 max 优先，不再被 CPU 核数悄悄改小；只保留
            // kIpcMaxIoThreads 这个"防配错"的硬上限。
            uint32_t cap = std::min<unsigned>(hw, kIpcMaxIoThreads);
            if (options.io_worker_max_workers != 0)
                cap = options.io_worker_max_workers;
            cap = std::min(std::max<uint32_t>(cap, 1), kIpcMaxIoThreads);

            uint32_t initial = options.io_worker_min_workers == 0 ? 1 : options.io_worker_min_workers;
            initial          = std::min(std::max<uint32_t>(initial, 1), cap);

            growth_.threshold = options.io_worker_threshold == 0
                                    ? kIpcDefaultIoWorkerThreshold
                                    : options.io_worker_threshold;
            growth_.cap       = cap;
            growth_.initial   = initial;
        }

        /**
         * @brief accept 之后按负载补建 worker
         *
         * 目标数量 = `clamp(ceil(已建立连接数 / threshold), initial, cap)`。
         * 例如阈值 16、上限 8：1…16 条连接 1 个，17…32 条 2 个，……，
         * 113 条起 8 个封顶。
         *
         * @note `threshold` 是**每个 worker 承载的连接数**，不是连接上限：
         *       这里只决定"需要几个 worker"，不拒绝任何连接。
         *
         * 并发安全：多个 worker 可能同时 accept，这里用 `workers_mutex_`
         * 串行化"目标判断 + 建线程"；`running_` 在同一把锁内复查，确保
         * `Stop()` 先置 false 后不会再有新线程被建出来（否则 join 集合
         * 可能漏掉刚建的线程，Stop 会永久阻塞）。
         *
         * @note 建线程失败（系统线程数耗尽）只记 ERROR 并停止本次补建，
         *       不影响已有 worker 继续服务；后续 accept 会再次尝试。
         */
        void MaybeGrowWorkers()
        {
            const size_t connected = connected_count_.load(std::memory_order_acquire);
            if (connected == 0)
                return;
            // ceil 除法（`(n + t - 1) / t`）；用 64 位避免 n 很大时溢出。
            const uint64_t need = (static_cast<uint64_t>(connected) + growth_.threshold - 1) /
                                  growth_.threshold;
            const uint32_t target = std::min<uint32_t>(
                growth_.cap,
                static_cast<uint32_t>(std::min<uint64_t>(need, growth_.cap)));
            if (target <= growth_.initial)
                return;

            std::lock_guard<std::mutex> lock(workers_mutex_);
            if (!running_.load(std::memory_order_acquire))
                return;
            while (workers_.size() < target)
            {
                try
                {
                    workers_.emplace_back(&ServerImplLinux::WorkerProc, this);
                }
                catch (const std::system_error &e)
                {
                    LOG_ERROR("failed to create on-demand ipc worker: {}, connected={}, current={}",
                              e.what(), connected, workers_.size());
                    break;
                }
                // 新 worker 启动后会立刻阻塞在 epoll_wait。共享 epoll fd 上
                // 如果没有待处理事件，它会一直等下去——旧 worker 里已经 fetch_add
                // 的连接事件不会因"多了一个等待者"而重新上报。这里给 eventfd
                // 加 1，保证至少有一个 worker（通常是新线程）立刻醒来回到循环，
                // 让"建线程"与"实际参与事件处理"发生在同一时刻。
                // 写失败（EAGAIN=计数已满）无碍：计数满说明已有可读事件在排队。
                constexpr uint64_t kOne = 1;
                if (write(wakeup_fd_, &kOne, sizeof(kOne)) < 0 && errno != EAGAIN)
                {
                    LOG_DEBUG("eventfd wakeup for new worker failed, errno={}", errno);
                }
                LOG_INFO("on-demand ipc worker created: count={}, connected={}, threshold={}",
                         workers_.size(), connected, growth_.threshold);
            }
        }

        /**
         * @brief 把 `RLIMIT_NOFILE` 的 soft 提升到 hard
         *
         * 这解决了"`ulimit -n`=1024 与 `max_connections`=1024 撞车"的问题：
         * 按 POSIX，非特权进程本就可以把 soft 抬到 hard 以内，无需 root、
         * 无需改 `/etc/security/limits.conf`、不影响其它进程。
         *
         * @note 失败不是错误：可能 hard 本身就很低，或者容器/沙箱禁止 setrlimit。
         *       此时保持原样，交给 `CheckFdBudget()` 按剩余预算裁剪。
         */
        void RaiseFdLimitIfRequested() const
        {
            if (!CurrentOptions().raise_fd_limit)
                return;
            rlimit limit{};
            if (getrlimit(RLIMIT_NOFILE, &limit) != 0)
            {
                LOG_WARN("getrlimit(RLIMIT_NOFILE) failed, errno={}", errno);
                return;
            }
            if (limit.rlim_cur >= limit.rlim_max)
                return; // 已经是 hard，无事可做。
            const auto before = static_cast<unsigned long long>(limit.rlim_cur);
            rlimit want       = limit;
            want.rlim_cur     = want.rlim_max;
            if (setrlimit(RLIMIT_NOFILE, &want) != 0)
            {
                LOG_WARN("raise RLIMIT_NOFILE {} -> {} failed, errno={}; "
                         "staying with the current soft limit",
                         before, static_cast<unsigned long long>(want.rlim_max), errno);
                return;
            }
            LOG_INFO("raised RLIMIT_NOFILE soft limit {} -> {} (hard limit)",
                     before, static_cast<unsigned long long>(want.rlim_max));
        }

        /**
         * @brief 依据 fd 预算决定**有效**连接上限
         *
         * 做三件事：
         * 1. 取当前 soft 上限（`RaiseFdLimitIfRequested()` 之后的值）；
         * 2. 若 `max_connections + kIpcReservedFds` 超过它，按
         *    `clamp_max_connections_to_fd_budget` 决定是"裁剪并 WARN"还是
         *    "保持原值"；
         * 3. `validate_fd_budget=true` 时，预算不足直接失败。
         *
         * @return 成功时通过 `effective_limit_` 暴露有效上限（0 = 不限制）。
         */
        BoolResult CheckFdBudget()
        {
            const size_t want = ConfiguredMaxConnections();
            effective_limit_.store(want, std::memory_order_release);
            if (want == 0)
                return Status::Ok(); // 用户显式要求"不限制"，尊重它。
            rlimit limit{};
            if (getrlimit(RLIMIT_NOFILE, &limit) != 0)
                return Status::Ok(); // 拿不到就跳过，不因此拒绝启动。
            const auto available = static_cast<size_t>(limit.rlim_cur);
            if (available >= want + kIpcReservedFds)
                return Status::Ok();

            const auto affordable     = available > kIpcReservedFds ? available - kIpcReservedFds : 0;
            const std::string message = "fd budget too small: RLIMIT_NOFILE(soft)=" +
                                        std::to_string(available) + " < max_connections(" + std::to_string(want) +
                                        ") + reserved(" + std::to_string(kIpcReservedFds) + ")";

            if (CurrentOptions().validate_fd_budget)
            {
                return Status::Err(message);
            }
            if (CurrentOptions().clamp_max_connections_to_fd_budget)
            {
                effective_limit_.store(affordable, std::memory_order_release);
                LOG_WARN("{}; effective connection limit clamped to {} for this server "
                         "(ServerOptions::max_connections stays {}). "
                         "Raise `ulimit -n` / set ServerOptions::raise_fd_limit=true, "
                         "or set ServerOptions::validate_fd_budget=true to fail fast.",
                         message, affordable, want);
            }
            else
            {
                LOG_WARN("{}; server continues with the configured limit and may hit "
                         "EMFILE under load. Set ServerOptions::validate_fd_budget=true "
                         "to fail fast instead.",
                         message);
            }
            return Status::Ok();
        }

        void Stop() override
        {
            LOG_INFO("ipc server stopping");
            if (!running_.exchange(false))
                return;
            // 先持 `workers_mutex_` 取 worker 数。锁内 `running_` 已是 false，
            // 因此正在 accept 的 `MaybeGrowWorkers()` 要么已经追加完毕（会被
            // 下面统计到），要么阻塞到本锁释放后看到 false 直接返回。这样
            // 唤醒包的数量与 join 的集合一定覆盖所有 worker。
            size_t worker_count = 0;
            {
                std::lock_guard<std::mutex> lock(workers_mutex_);
                worker_count = workers_.size();
            }
            // eventfd 写入必须检查返回值。
            //
            // 出现概率极低，但代价是进程卡死，因此退化为"最多等 100ms，
            // 超时后强行关闭 epoll fd 让 epoll_wait 返回 EBADF 而退出"。
            // 这条兜底路径只在 eventfd 异常时走到，正常运行仍然是
            // "写一次 → worker 立刻醒"。
            constexpr uint64_t one = 1;
            bool woke              = false;
            for (int attempt = 0; attempt < 2 && !woke; ++attempt)
            {
                const ssize_t n = write(wakeup_fd_, &one, sizeof(one));
                if (n == static_cast<ssize_t>(sizeof(one)))
                {
                    woke = true;
                }
                else if (n < 0 && errno == EAGAIN)
                {
                    // 计数已满：说明 worker 手里已经攒了足够多的唤醒包，
                    // 它下一次 epoll_wait 就会立刻返回，无需再写。
                    woke = true;
                }
                else if (n < 0 && errno == EINTR)
                {
                    continue;
                }
                else
                {
                    LOG_WARN("eventfd wakeup failed, errno={}", errno);
                    break;
                }
            }
            // 每个 worker 一个唤醒包（与 Windows IOCP 的
            // `for (i < workers_.size() + 1) PostQueuedCompletionStatus(...)` 对齐）。
            // eventfd 的计数会累加，写 N 次即让 N 个 epoll_wait 各返回一次。
            // 用 Stop 开头在锁内取的 `worker_count`，而不是直接读
            // `workers_.size()`——后者在其他线程追加时会读到未同步的尺寸。
            for (size_t i = 1; i < worker_count && woke; ++i)
            {
                if (write(wakeup_fd_, &one, sizeof(one)) != static_cast<ssize_t>(sizeof(one)))
                {
                    LOG_WARN("eventfd fan-out wakeup failed at worker {}, errno={}", i, errno);
                    break;
                }
            }
            // join 期间**不能**持 `workers_mutex_`。worker 自己可能正阻塞
            // 在 `MaybeGrowWorkers()` 的加锁上（它刚 accept 完），若 Stop 持锁
            // 等 join，就会形成"Stop 等 worker 退出、worker 等 Stop 放锁"的死锁。
            // 此时 `running_ == false` 且上文已在锁内取过尺寸，扩容线程要么
            // 已完成追加（被统计进 `worker_count`），要么稍后看到 false 直接
            // 返回，因此 `workers_` 不会再增长，可以安全地无锁遍历。
            for (auto &w : workers_)
            {
                if (w.joinable())
                    w.join();
            }
            {
                std::lock_guard<std::mutex> lock(workers_mutex_);
                workers_.clear();
            }
            if (!woke)
            {
                LOG_ERROR("worker did not receive wakeup, forcing epoll shutdown");
            }
            std::vector<ClientId> closed_ids;
            {
                // 与 CloseClient 对齐：对每个客户端走幂等 teardown（cid 索引 + closed 守卫），
                // 避免与仍在执行的 ThreadPool 回调并发 double-close / fd 复用。
                std::unique_lock<std::shared_mutex> lock(mutex_);
                const std::vector<std::shared_ptr<ClientContext>> snapshots = [this]() {
                    std::vector<std::shared_ptr<ClientContext>> result;
                    result.reserve(clients_.size());
                    for (const auto &[cid, ctx] : clients_)
                        result.push_back(ctx);
                    return result;
                }();
                for (const auto &ctx : snapshots)
                {
                    closed_ids.push_back(ctx->cid);
                    CloseClientLocked(ctx);
                    // 服务端自身停止：线程池即将停摆，排空任务不可能再执行，
                    // 队列留着只会延长 shared_ptr 的生命周期。
                    ctx->dispatcher->Clear();
                }
                // 与 Windows 侧 Stop() 的 clients_.clear() 对齐：ClientContext 的
                // dispatch_handler 持有 ServerImplLinux 的 shared_ptr（self），
                // 若 Stop 后仍把 ctx 留在 clients_ 里就形成引用环，
                // ServerImplLinux 永不析构 → 每个连接泄漏 read_buf / 派发器 / 连接对象。
                clients_.clear();
            }
            close(listen_fd_);
            close(epoll_fd_);
            close(wakeup_fd_);
            CloseReserveFd();
            effective_limit_.store(0, std::memory_order_release);
            listen_rearm_pending_.store(false, std::memory_order_release);
            connected_count_.store(0, std::memory_order_release);
            // 锁外触发断开回调：上层清理可能回调进 SendToClient，持锁会自死锁。
            for (const auto cid : closed_ids)
            {
                NotifyDisconnected(cid);
            }
        }

        /** @brief 注册连接断开回调 */
        void SetDisconnectedCallback(ClientDisconnectedCallback callback) override
        {
            std::lock_guard<std::mutex> lock(disconnect_callback_mutex_);
            disconnected_callback_ = std::move(callback);
        }

        /** @brief 注册连接建立回调 */
        void SetConnectedCallback(ClientConnectedCallback callback) override
        {
            std::lock_guard<std::mutex> lock(connected_callback_mutex_);
            connected_callback_ = std::move(callback);
        }

        /** @brief 设置服务端参数，必须在 Start() 前调用。 */
        void SetOptions(const ServerOptions &options) override
        {
            std::lock_guard<std::mutex> lock(options_mutex_);
            options_ = options;
            budget_.dispatch.set_limit(options.max_pending_bytes);
            budget_.write.set_limit(options.max_pending_write_bytes);
        }

        /** @brief 豁免逃生：该连接不占用跨连接/进程预算（仍受每连接限额约束）。 */
        bool SetConnectionExempt(const ClientId id, const bool exempt) override
        {
            std::shared_ptr<ClientContext> ctx;
            {
                std::shared_lock<std::shared_mutex> lock(mutex_);
                const auto it = clients_.find(id);
                if (it == clients_.end())
                    return false;
                ctx = it->second;
            }
            ctx->exempt.store(exempt, std::memory_order_release);
            return true;
        }

        [[nodiscard]] ServerBudgetSnapshot GetBudgetSnapshot() const override
        {
            return budget_.snapshot();
        }

        /** @brief 当前已启动的 I/O worker 数 */
        [[nodiscard]] uint32_t GetIoWorkerCount() const override
        {
            std::lock_guard<std::mutex> lock(workers_mutex_);
            return static_cast<uint32_t>(workers_.size());
        }

        /** @brief 当前已建立（尚未断开）的连接数 */
        [[nodiscard]] size_t GetConnectedClientCount() const override
        {
            return connected_count_.load(std::memory_order_acquire);
        }

        /** @brief 当前是否处于监听状态 */
        [[nodiscard]] bool IsRunning() const override
        {
            return running_.load(std::memory_order_acquire);
        }

        /** @brief 注册对端身份回调 */
        void SetCredentialsCallback(ClientCredentialsCallback callback) override
        {
            std::lock_guard<std::mutex> lock(credentials_callback_mutex_);
            credentials_callback_ = std::move(callback);
        }

        /** @brief 注册背压回调（队列超限时上报原始消息）。 */
        void SetOverloadCallback(ClientOverloadCallback callback) override
        {
            std::lock_guard<std::mutex> lock(overload_callback_mutex_);
            overload_callback_ = std::move(callback);
        }

        BoolResult SendToClient(const ClientId id, const std::vector<uint8_t> &data) override
        {
            if (data.size() > static_cast<size_t>(kProtocolMaxMessageLen))
            {
                return Status::Err(InternalErrorCode::kMessageTooLarge,
                                   "message size " + std::to_string(data.size()) + " exceeds limit " +
                                       std::to_string(kProtocolMaxMessageLen));
            }
            std::shared_ptr<ClientContext> ctx;
            {
                std::shared_lock<std::shared_mutex> lock(mutex_);
                const auto it = clients_.find(id);
                if (it == clients_.end())
                    return Status::Err(InternalErrorCode::kNotFound, "client not found: " + std::to_string(id));
                ctx = it->second;
            }
            // 若连接已关闭（CloseClient 并发调用），拒绝发送，避免向复用后的 fd 写数据。
            if (ctx->closed.load(std::memory_order_acquire))
                return Status::Err(InternalErrorCode::kPeerClosed, "client already closed: " + std::to_string(id));

            const ServerOptions options = CurrentOptions();
            const size_t write_cap      = options.max_pending_write_bytes_per_client;

            if (data.size() <= frame::kFragmentChunkSize)
            {
                auto frame = frame::FrameParser::BuildFrame(frame::kMsgData, data);
                std::unique_lock<std::mutex> lock(ctx->write_mutex);
                if (ctx->closed.load(std::memory_order_acquire) ||
                    ctx->closing.load(std::memory_order_acquire))
                    return Status::Err(InternalErrorCode::kPeerClosed, "client already closed: " + std::to_string(id));
                // 写队列必须有字节上限，否则一个从不读取的客户端能让服务端
                // 内存无限增长。
                if (write_cap != 0 && ctx->pending_write_bytes + frame.size() > write_cap)
                {
                    LOG_WARN("Write queue full, dropping slow client: client_id={}, pending_write_bytes={}, "
                             "incoming={}, limit={}",
                             id, ctx->pending_write_bytes, frame.size(), write_cap);
                    // 在锁内直接关闭该连接：语义上"写队列满"等价于"这个客户端
                    // 读不动了"，继续为它缓冲只会把服务端拖垮。
                    lock.unlock();
                    CloseClient(id);
                    return Status::Err(InternalErrorCode::kOverloaded, "write queue full: " + std::to_string(id));
                }
                const bool exempt            = ctx->exempt.load(std::memory_order_acquire);
                const bool is_overload_reply = g_overload_target == static_cast<const void *>(ctx.get());
                if (!exempt && !is_overload_reply)
                {
                    // 跨连接预算（服务端级 + 进程级）：拒绝只回 Overloaded，不关连接。
                    if (!budget_.write.try_reserve(frame.size()))
                    {
                        return Status::Err(InternalErrorCode::kOverloaded,
                                           "server write budget exhausted: " + std::to_string(id));
                    }
                    if (!ProcessBudget().try_reserve(frame.size()))
                    {
                        budget_.write.release(frame.size());
                        return Status::Err(InternalErrorCode::kOverloaded,
                                           "process write budget exhausted: " + std::to_string(id));
                    }
                    ctx->reserved += frame.size();
                }
                ctx->pending_writes.insert(ctx->pending_writes.end(), frame.begin(), frame.end());
                ctx->pending_write_bytes += frame.size();
                if (!ctx->writing)
                {
                    if (!StartWrite(ctx))
                        return Status::Err(InternalErrorCode::kWriteFailed, "SendToClient: StartWrite failed");
                }
                if (is_overload_reply)
                {
                    // 过载回包已入队：不再读后续帧，写完由工作线程关闭连接。
                    ctx->closing.store(true, std::memory_order_release);
                }
                return Status::Ok();
            }

            // 分片路径：先算总帧长，超限就别往队列里塞半截。
            const size_t frame_total = [&data]() -> size_t {
                size_t total     = 0;
                size_t remaining = data.size();
                while (remaining > 0)
                {
                    const size_t chunk = std::min(remaining, static_cast<size_t>(frame::kFragmentChunkSize));
                    total += frame::kFrameHeaderSize + frame::kFragmentHeaderSize + chunk;
                    remaining -= chunk;
                }
                return total;
            }();

            size_t offset    = 0;
            size_t remaining = data.size();
            // 同小消息路径，这里也必须能先解锁再关闭连接。
            std::unique_lock<std::mutex> lock(ctx->write_mutex);
            if (ctx->closed.load(std::memory_order_acquire) ||
                ctx->closing.load(std::memory_order_acquire))
                return Status::Err(InternalErrorCode::kPeerClosed, "client already closed: " + std::to_string(id));
            // 分片路径同样受限。
            if (write_cap != 0 && ctx->pending_write_bytes + frame_total > write_cap)
            {
                LOG_WARN("Write queue full (fragmented), dropping slow client: client_id={}, "
                         "pending_write_bytes={}, incoming={}, limit={}",
                         id, ctx->pending_write_bytes, frame_total, write_cap);
                lock.unlock();
                CloseClient(id);
                return Status::Err(InternalErrorCode::kOverloaded, "write queue full: " + std::to_string(id));
            }
            {
                const bool exempt            = ctx->exempt.load(std::memory_order_acquire);
                const bool is_overload_reply = g_overload_target == static_cast<const void *>(ctx.get());
                if (!exempt && !is_overload_reply)
                {
                    if (!budget_.write.try_reserve(frame_total))
                    {
                        return Status::Err(InternalErrorCode::kOverloaded,
                                           "server write budget exhausted: " + std::to_string(id));
                    }
                    if (!ProcessBudget().try_reserve(frame_total))
                    {
                        budget_.write.release(frame_total);
                        return Status::Err(InternalErrorCode::kOverloaded,
                                           "process write budget exhausted: " + std::to_string(id));
                    }
                    ctx->reserved += frame_total;
                }
            }
            while (remaining > 0)
            {
                const size_t chunk_size = std::min(remaining, static_cast<size_t>(frame::kFragmentChunkSize));
                std::vector<uint8_t> fragment_payload;
                frame::FrameParser::EncodeLe32(static_cast<uint32_t>(data.size()), fragment_payload);
                frame::FrameParser::EncodeLe32(static_cast<uint32_t>(offset), fragment_payload);
                std::vector<uint8_t> chunk(data.begin() + offset, data.begin() + offset + chunk_size);
                fragment_payload.insert(fragment_payload.end(), chunk.begin(), chunk.end());
                auto frame = frame::FrameParser::BuildFrame(frame::kMsgDataFragment, fragment_payload);
                ctx->pending_writes.insert(ctx->pending_writes.end(), frame.begin(), frame.end());
                ctx->pending_write_bytes += frame.size();
                offset += chunk_size;
                remaining -= chunk_size;
            }
            if (!ctx->writing)
            {
                if (!StartWrite(ctx))
                    return Status::Err(InternalErrorCode::kWriteFailed, "SendToClient: StartWrite failed");
            }
            if (g_overload_target == static_cast<const void *>(ctx.get()))
            {
                ctx->closing.store(true, std::memory_order_release);
            }
            return Status::Ok();
        }

    private:
        /**
         * @brief epoll 工作线程
         *
         * 多个 worker 共享同一个 `epoll_fd_`，正确性靠 **`EPOLLONESHOT`**：
         * 无论是 listen fd 还是客户端 fd，事件一次只会交给一个 worker，
         * 处理完必须重新 arm（`Arm()` / 重新 `EPOLL_CTL_MOD`）。这从内核层面
         * 保证了"同一条连接在任意时刻只被一个线程处理"，因此
         * `ClientContext` 里的 `raw_recv_buf` / `frame_state` / `read_buf`
         * 都**不需要加锁**。
         *
         * ## 为什么不用 `EPOLLEXCLUSIVE`，也不改成"每 worker 一个 epoll"
         *
         * 1. 惊群本来就已被 `EPOLLONESHOT` 消除：事件交付后该 fd 处于 disarm
         *    状态，其它 worker 的 `epoll_wait` 根本不会被它唤醒。`EPOLLEXCLUSIVE`
         *    解决的是"多线程同时 wait 同一个 listener 且**不是** oneshot"的场景。
         * 2. 共享 epoll 的唯一代价是 `EPOLL_CTL_MOD`（重新 arm）会串行化在内核
         *    的 epoll 内部锁上。实测本机长连接往返 166K msg/s（≈6µs/条），其中
         *    每条消息本来就要 2 次 recv/send syscall + 2 次 re-arm，epoll 锁
         *    在这个量级完全不是瓶颈。
         * 3. 改成"每 worker 一个 epoll + 连接归属"要连带解决：listener 在每个
         *    epoll 上的注册（那时才需要 `EPOLLEXCLUSIVE`）、跨 worker 发送路由
         *    （`ClientId` → worker 映射）、每 worker 独立的时间轮与超时扫描。
         *    这层复杂度只在 **万级以上连接或每 worker 百万 events/s** 时才划算。
         *
         * 结论：本地 IPC（单进程 ≤1024 连接、十几万 QPS）保持现状；
         * 若将来要换，顺序是"先拆 epoll 并按 accept 归属连接，再让
         * `SendToClient` 按 `ClientId` 路由到对应 worker"。
         */
        void WorkerProc()
        {
            epoll_event events[kMaxEvents];
            // 有限超时作为延迟唤醒的兜底（线程池每完成一个任务也会直接调用
            // TransportWakeDeferredDispatch）；避免 worker 在 epoll_wait 里无限等待，
            // 也便于周期尝试重新投递被拒绝的排空任务。
            constexpr int kWorkerPollTimeoutMs = 50;
            while (running_.load(std::memory_order_acquire))
            {
                const int n = epoll_wait(epoll_fd_, events, kMaxEvents, kWorkerPollTimeoutMs);
                if (n == 0)
                {
                    TransportWakeDeferredDispatch();
                    continue;
                }
                if (n < 0)
                {
                    if (errno == EINTR)
                        continue;
                    // running_ 为 false 时 epoll fd 可能已被 Stop() 关闭，
                    // 此时 EBADF 属于正常退出路径。
                    if (!running_.load(std::memory_order_acquire))
                        break;
                    LOG_WARN("epoll_wait failed, errno={}", errno);
                    break;
                }
                for (int i = 0; i < n; ++i)
                {
                    const void *tag = events[i].data.ptr;
                    if (tag == kListenTag)
                    {
                        AcceptLoop();
                        continue;
                    }
                    if (tag == kWakeupTag)
                    {
                        // 读取 eventfd 也要检查返回值。eventfd 是
                        // 水平触发的，读成功会把计数清零；若不读（或读失败）
                        // 会立刻再次触发，形成忙循环把 CPU 打满。
                        uint64_t dummy        = 0;
                        const ssize_t drained = read(wakeup_fd_, &dummy, sizeof(dummy));
                        if (drained < 0 && errno != EAGAIN && errno != EINTR)
                        {
                            LOG_WARN("eventfd drain failed, errno={}", errno);
                        }
                        continue;
                    }

                    // 客户端事件：data.ptr 里是 ClientId，持锁做一次
                    // O(1) 查找拿到 shared_ptr 拷贝——整个处理期间 ctx 不会析构。
                    const auto cid = reinterpret_cast<uintptr_t>(tag);
                    std::shared_ptr<ClientContext> ctx;
                    {
                        std::shared_lock<std::shared_mutex> lock(mutex_);
                        const auto it = clients_.find(static_cast<ClientId>(cid));
                        if (it == clients_.end())
                            continue; // 已被关闭，忽略这个迟到的事件。
                        ctx = it->second;
                    }
                    HandleClientEvent(ctx, events[i].events);
                }
            }
        }

        /**
         * @brief 处理一个客户端事件
         *
         * 顺序是**先读、再写、最后判断连**，与 Windows IOCP 的完成包顺序
         * 一致（带数据的读完成先于 0 字节断连完成）。
         */
        void HandleClientEvent(const std::shared_ptr<ClientContext> &ctx, const uint32_t revents)
        {
            std::unique_lock<std::mutex> lock(ctx->write_mutex);

            // 已经被别的路径关掉了（例如 SendToClient 失败或 Stop()）。
            if (ctx->closed.load(std::memory_order_acquire))
                return;

            ctx->armed = false;

            bool close_now = false;
            if ((revents & EPOLLIN) && !ctx->closing.load(std::memory_order_acquire) &&
                !DrainReadable(ctx))
            {
                close_now = true;
            }

            // 读侧过载（队列/预算拒绝）：过载回调必须在锁外调用——回调内可能经
            // SendToClient 写回包，而 SendToClient 需要同一把 write_mutex。
            std::vector<uint8_t> overload_raw;
            bool has_overload = false;
            if (close_now && ctx->overload_pending)
            {
                overload_raw       = std::move(ctx->overload_raw);
                ctx->overload_raw  = {};
                ctx->overload_pending = false;
                has_overload       = true;
            }
            if (!close_now && (revents & EPOLLOUT) && !ctx->closed.load(std::memory_order_acquire))
            {
                ctx->writing = false;
                if (!ctx->pending_writes.empty() && !StartWrite(ctx))
                    close_now = true;
            }

            if (has_overload)
            {
                lock.unlock();
                ClientOverloadCallback overload;
                {
                    std::lock_guard<std::mutex> cb_lock(overload_callback_mutex_);
                    overload = overload_callback_;
                }
                if (overload)
                {
                    // 过载回包经 SendToClient 入队并置 closing；回调返回后若已
                    // 进入 closing 则改为等待写排空后关闭，否则仍直接关闭。
                    OverloadScope overload_scope(static_cast<const void *>(ctx.get()));
                    try
                    {
                        overload(ctx->cid, overload_raw);
                    }
                    catch (const std::exception &e)
                    {
                        LOG_ERROR("Overload callback threw: {}", e.what());
                    }
                    catch (...)
                    {
                        LOG_ERROR("Overload callback threw unknown exception");
                    }
                }
                lock.lock();
                if (ctx->closed.load(std::memory_order_acquire))
                    return;
                if (!ctx->closing.load(std::memory_order_acquire))
                {
                    lock.unlock();
                    CloseClient(ctx->cid);
                    return;
                }
                close_now = false;
            }

            // 最后才看断连：此时可读数据已被读空（recv 返回 0 或 EAGAIN）。
            if (close_now || (revents & (EPOLLERR | EPOLLHUP | EPOLLRDHUP)))
            {
                // CloseClient 走的是"先拿 mutex_ 再拿 write_mutex"的顺序，
                // 这里必须先放开自己持有的 write_mutex，否则锁序反转会死锁。
                lock.unlock();
                CloseClient(ctx->cid);
                return;
            }

            if (ctx->closing.load(std::memory_order_acquire))
            {
                // 过载回包已入队：不再读新数据；写完或写空后关闭连接。
                if (ctx->pending_writes.empty())
                {
                    lock.unlock();
                    CloseClient(ctx->cid);
                    return;
                }
                if (!Arm(ctx, true))
                {
                    lock.unlock();
                    CloseClient(ctx->cid);
                }
                return;
            }

            // EPOLLONESHOT 要求处理完必须重新 arm，否则这条连接
            // 再也不会收到任何事件（表现为"连接还在但再也不收数据"）。
            if (!Arm(ctx, ctx->need_write_arm || !ctx->pending_writes.empty()))
            {
                lock.unlock();
                CloseClient(ctx->cid);
            }
        }

        /// @brief 接受新连接直到 EAGAIN
        ///
        /// listen fd 是 `EPOLLIN | EPOLLONESHOT`：内核报告一次后自动解注册，
        /// 因此本函数**返回前必须重新注册**（除非决定退避）。
        void AcceptLoop()
        {
            bool fd_exhausted = false;
            while (running_.load(std::memory_order_acquire))
            {
                const int client = accept4(listen_fd_, nullptr, nullptr, SOCK_NONBLOCK);
                if (client < 0)
                {
                    if (errno == EINTR)
                        continue;
                    if (errno == EAGAIN || errno == EWOULDBLOCK)
                        break; // 正常：积压已排空。

                    if (errno == EMFILE || errno == ENFILE)
                    {
                        if (ReclaimOnePendingConnection())
                        {
                            continue;
                        }
                        fd_exhausted = true;
                        LOG_ERROR("accept4 failed: fd exhausted (errno={}); "
                                  "backing off listener. Raise `ulimit -n` or lower "
                                  "ServerOptions::max_connections.",
                                  errno);
                        break;
                    }

                    LOG_WARN("accept4 failed, errno={}", errno);
                    break;
                }
                // 连接数上限在 accept 处判定（而不是等首帧）。
                // 用**有效**上限（可能已按 fd 预算裁剪），而不是配置原值。
                const size_t limit = CurrentMaxConnections();
                if (limit != 0 && connected_count_.load(std::memory_order_acquire) >= limit)
                {
                    LOG_WARN("Connection limit {} reached, rejecting new connection", limit);
                    close(client);
                    continue;
                }
                // 分配单调递增的唯一 ClientId（与 Windows 对齐），
                // 避免以 fd 为标识在 close/fd 复用后的身份串扰。
                const auto cid = g_next_linux_client_id.fetch_add(1, std::memory_order_relaxed);
                const auto ctx = std::make_shared<ClientContext>(client, cid);
                // 读缓冲按需分配，不再用栈上/固定 1MB。
                ctx->read_buf.resize(CurrentReadChunkSize());
                ctx->frame_state = frames_->NewConnection();
                InitDispatch(ctx);
                {
                    std::unique_lock<std::shared_mutex> lock(mutex_);
                    clients_[cid] = ctx;
                }
                connected_count_.fetch_add(1, std::memory_order_acq_rel);
                // 这里**必须**持 write_mutex。ctx 在上面第 1166 行就已经
                // 进了 `clients_`，因此从那一刻起它就对所有 worker 可见：一个
                // 并发的 `SendToClient(cid)` 会找到它、持 write_mutex 调 Arm。
                // 而 `Arm()` 内部会写 `ctx->armed` / `ctx->need_write_arm`
                // （这两个是普通 bool，靠 write_mutex 保护），于是"持锁的 Arm"
                // 与"不持锁的 Arm"并发写同一字节。
                bool arm_ok = false;
                {
                    std::lock_guard<std::mutex> write_lock(ctx->write_mutex);
                    arm_ok = Arm(ctx, false);
                }
                if (!arm_ok)
                {
                    // 注册失败：这条连接永远不会收到事件，直接回收，
                    // 否则它会一直占着 max_connections 的名额。
                    LOG_ERROR("failed to register client_id={} into epoll, dropping", cid);
                    CloseClient(cid);
                    continue;
                }
                // 把内核给出的对端身份上抛（SO_PEERCRED 不可伪造）。
                NotifyCredentials(cid, QueryPeerCredentials(client));
                // 连接建立事件上抛（此时尚未收到任何业务数据）。
                NotifyConnected(cid);
                // 按需模式下按"当前已建立连接数"补建 I/O worker。
                // 放在 NotifyConnected 之后：此时连接已完全可用，扩容判断
                // 用的计数也是最终值。
                MaybeGrowWorkers();
            }

            if (!running_.load(std::memory_order_acquire))
                return;
            if (fd_exhausted)
            {
                ScheduleListenerRearm();
            }
            else
            {
                RearmListener();
            }
        }

        /// @brief 重新注册监听 fd只允许在 AcceptLoop 收尾调用。
        void RearmListener()
        {
            if (!running_.load(std::memory_order_acquire) || listen_fd_ < 0)
                return;
            epoll_event ev{};
            ev.events   = EPOLLIN | EPOLLONESHOT;
            ev.data.ptr = kListenTag;
            if (epoll_ctl(epoll_fd_, EPOLL_CTL_MOD, listen_fd_, &ev) != 0)
            {
                if (errno != ENOENT && errno != EBADF)
                {
                    LOG_WARN("epoll_ctl(MOD) on listen fd failed, errno={}", errno);
                }
            }
        }

        /// @brief fd 枯竭时的延迟重注册
        ///
        /// 用现有的全局线程池做退避，不引入额外线程。`listen_rearm_pending_`
        /// 保证同一时刻最多只有一个待执行的重试，避免堆积。
        void ScheduleListenerRearm()
        {
            if (listen_rearm_pending_.exchange(true, std::memory_order_acq_rel))
                return; // 已有待执行的重试。
            auto self = shared_from_this();
            auto task = [self, delay = kListenerRearmDelay]() {
                std::this_thread::sleep_for(delay);
                self->listen_rearm_pending_.store(false, std::memory_order_release);
                self->RearmListener();
            };
            if (const auto enqueued = GetGlobalThreadPool().Enqueue(std::move(task)); !enqueued)
            {
                // 线程池已停：直接把标志复位，靠 Stop() 收尾。
                listen_rearm_pending_.store(false, std::memory_order_release);
                LOG_WARN("thread pool rejected listener rearm task");
            }
        }

        /// @brief 打开预留 fd用 /dev/null，不占用任何有意义资源。
        void OpenReserveFd()
        {
            reserve_fd_ = open("/dev/null", O_RDONLY | O_CLOEXEC);
            if (reserve_fd_ < 0)
            {
                LOG_WARN("open reserve fd failed, errno={}; EMFILE backoff will fall "
                         "back to plain delay (pending connections cannot be drained)",
                         errno);
            }
        }

        void CloseReserveFd()
        {
            if (reserve_fd_ >= 0)
            {
                close(reserve_fd_);
                reserve_fd_ = -1;
            }
        }

        /// @brief EMFILE 时排掉一条积压连接
        ///
        /// 关掉预留 fd 腾出一个名额 → `accept4` → 立刻 `close` 掉这条超限连接
        /// → 重开预留 fd。返回值表示"是否成功消费掉了一条积压"。
        ///
        /// @note 这条被关掉的连接对客户端而言就是"连上即断"，与
        ///       `max_connections` 超限时的行为一致，属于预期内的拒绝。
        bool ReclaimOnePendingConnection()
        {
            if (reserve_fd_ < 0)
                return false;
            CloseReserveFd();
            const int overflow = accept4(listen_fd_, nullptr, nullptr, SOCK_NONBLOCK);
            if (overflow >= 0)
            {
                close(overflow);
                OpenReserveFd();
                LOG_WARN("fd exhausted: rejected one pending connection to drain backlog");
                return true;
            }
            const int saved = errno;
            OpenReserveFd();
            if (saved != EMFILE && saved != ENFILE && saved != EAGAIN && saved != EWOULDBLOCK)
            {
                LOG_WARN("accept4 while reclaiming failed, errno={}", saved);
            }
            return false;
        }

        /**
         * @brief 唯一允许修改某条连接 epoll 关注事件的地方
         *
         * EPOLLONESHOT 的纪律是"处理完必须重新 arm"。把 arm 收敛到这一个
         * 函数，才能保证不会漏——散落在多处是这类设计最常见的 bug 来源。
         *
         * @param ctx 目标连接。
         * @param want_write true 表示还有待写数据，需要关注 EPOLLOUT。
         * @return true 成功（或连接已关闭，无需 arm）；false 表示 epoll_ctl 失败。
         *
         * @note 调用方必须持有 `ctx->write_mutex`。
         */
        bool Arm(const std::shared_ptr<ClientContext> &ctx, const bool want_write) const
        {
            if (ctx->closed.load(std::memory_order_acquire))
                return true; // 已关闭，不再 arm。

            epoll_event ev{};
            ev.events = EPOLLIN | EPOLLRDHUP | EPOLLONESHOT;
            if (want_write)
                ev.events |= EPOLLOUT;
            // data.ptr 存 ClientId 而不是指针——避免事件在队列里等待
            // 期间连接被释放导致的 use-after-free。
            ev.data.ptr = reinterpret_cast<void *>(static_cast<uintptr_t>(ctx->cid));

            // 第一次必须 ADD，之后才是 MOD。用 bool 的 exchange 而不是先读
            // 后写：即便两个线程同时 arm（理论上不该发生，ONESHOT 保证同
            // 一时刻只有一个 worker 持有该连接），也只会有一个走 ADD。
            const bool first_time = !ctx->registered.exchange(true, std::memory_order_acq_rel);
            const int op          = first_time ? EPOLL_CTL_ADD : EPOLL_CTL_MOD;
            const int rc          = epoll_ctl(epoll_fd_, op, ctx->fd, &ev);
            if (rc != 0)
            {
                if (first_time)
                {
                    // ADD 失败是真正的错误：这条连接将永远收不到事件。
                    LOG_ERROR("epoll_ctl(ADD) failed, client_id={}, errno={}", ctx->cid, errno);
                    ctx->registered.store(false, std::memory_order_release);
                    return false;
                }
                // MOD 的 ENOENT/EBADF 表示关闭路径已经 DEL 掉了，属正常。
                if (errno != ENOENT && errno != EBADF)
                {
                    LOG_WARN("epoll_ctl(MOD) failed, client_id={}, errno={}", ctx->cid, errno);
                    return false;
                }
                if (errno == ENOENT || errno == EBADF)
                    return true;
            }
            ctx->armed          = true;
            ctx->need_write_arm = false;
            return true;
        }

        /// @brief 把一条连接的可读数据读空，并处理其中的帧。
        ///
        /// @return true  = 读成功（可能读到 EAGAIN，属于正常"暂时没数据"）；
        ///         false = 对端已关闭 / 读出错 / 帧处理失败，调用方应当关闭连接。
        bool DrainReadable(const std::shared_ptr<ClientContext> &ctx)
        {
            const int fd = ctx->fd;
            while (true)
            {
                // 每次 recv 前检查连接是否已被并发关闭（ThreadPool 回调
                // 可能已 CloseClient）。若已关闭则立即退出，避免对已 close /
                // 被 accept4 复用的 fd 继续 recv。
                if (ctx->closed.load(std::memory_order_acquire))
                    return false;
                if (ctx->closing.load(std::memory_order_acquire))
                {
                    // 过载回包已入队：停止读新数据，等写排空后关闭。
                    return true;
                }
                // 读缓冲挂在 ctx 上（默认 64KB），不再用 128KB 栈数组。
                if (ctx->read_buf.empty())
                    ctx->read_buf.resize(CurrentReadChunkSize());
                const ssize_t len =
                    recv(fd, ctx->read_buf.data(), ctx->read_buf.size(), MSG_NOSIGNAL);
                if (len > 0)
                {
                    ctx->raw_recv_buf.insert(ctx->raw_recv_buf.end(), ctx->read_buf.data(),
                                             ctx->read_buf.data() + len);
                    continue;
                }
                if (len == 0)
                {
                    // 对端关闭：缓冲区里的数据已在上面全部收下，先处理完帧再关。
                    return ProcessFrames(ctx);
                }
                if (errno == EAGAIN || errno == EWOULDBLOCK)
                {
                    // 读空了，正常返回。
                    return ProcessFrames(ctx);
                }
                if (errno == EINTR)
                    continue;
                LOG_WARN("recv failed, client_id={}, errno={}", ctx->cid, errno);
                return false;
            }
        }

        /// @brief 协议层投递出口 → 本后端的分派队列（含背压）。
        ///
        /// 传输层不再知道帧/分片/批量的任何细节：它把读缓冲交给 `IFrameConsumer`，
        /// 后者通过这个适配器把逻辑消息送进派发器。
        struct FrameDispatch final : IMessageDispatch
        {
            FrameDispatch(ServerImplLinux *owner, std::shared_ptr<ClientContext> client_ctx)
                : self(owner), ctx(std::move(client_ctx))
            {
            }

            ServerImplLinux *self = nullptr;
            std::shared_ptr<ClientContext> ctx;

            bool OnMessage(ClientId, std::vector<uint8_t> &&message) override
            {
                return self->DispatchMessage(ctx, std::move(message));
            }

            bool OnBatch(ClientId, std::vector<uint8_t> &&batch) override
            {
                return self->DispatchMessage(ctx, std::move(batch), true);
            }
        };

        bool ProcessFrames(const std::shared_ptr<ClientContext> &ctx)
        {
            if (frames_ == nullptr || ctx->frame_state == nullptr)
            {
                LOG_ERROR("server frame consumer not installed, closing client_id={}", ctx->cid);
                return false;
            }
            if (ctx->closing.load(std::memory_order_acquire))
            {
                // 过载回包已入队：不再处理后续帧，等写排空后关闭。
                return true;
            }
            FrameDispatch dispatch(this, ctx);
            // Linux 走 epoll 水平触发：读空后由事件循环再次投递可读事件，
            // 这里不需要（也没有）PostRead 重新挂起读。
            const bool ok = frames_->ConsumeServer(*ctx->frame_state, ctx->cid, ctx->raw_recv_buf, dispatch);
            if (!ok && ctx->closing.load(std::memory_order_acquire))
            {
                // 过载回调已把回包入队并进入 closing：调用方应按 closing 收尾而非立即关闭。
                return true;
            }
            return ok;
        }

        /// @brief 为一条连接构建派发 handler/scheduler
        ///
        /// handler 捕获 server 的 shared_ptr，保证排空任务执行期间服务端对象存活；
        /// scheduler 只依赖全局线程池，无捕获。
        void InitDispatch(const std::shared_ptr<ClientContext> &ctx)
        {
            const auto client_id = ctx->cid;
            auto callback        = callback_;
            auto self            = shared_from_this();
            ctx->dispatch_handler =
                [callback, client_id, self](const std::vector<uint8_t> &msg) -> ConsumeResult {
                if (!self->running_.load(std::memory_order_acquire))
                {
                    return ConsumeResult::Consumed(static_cast<uint32_t>(msg.size()));
                }
                if (!callback)
                {
                    return ConsumeResult::Consumed(static_cast<uint32_t>(msg.size()));
                }
                auto cb_send = [self](const ClientId id, const std::vector<uint8_t> &buf) -> bool {
                    const auto result = self->SendToClient(id, buf);
                    return result.has_value();
                };
                // 统一按 ServerRecvDataCallback 的文档语义返回值给派发器，
                // 不再把 nullopt（"数据不完整"）当成"关闭连接"。
                // 用户回调抛出不能掀翻 I/O 线程：记日志后按"已消费"丢弃这条消息，
                // 与 Go 的 recover() 语义一致。
                try
                {
                    return callback(client_id, msg, cb_send);
                }
                catch (const std::exception &e)
                {
                    LOG_ERROR("Server data callback threw: client_id={}, error={}", client_id, e.what());
                }
                catch (...)
                {
                    LOG_ERROR("Server data callback threw unknown exception: client_id={}", client_id);
                }
                return ConsumeResult::Consumed(static_cast<uint32_t>(msg.size()));
            };
            // Scheduler 必须回报投递结果。
            ctx->dispatch_scheduler = [](std::function<void()> task) -> bool {
                // 派发器丢弃 future，用 Submit 避免 packaged_task/future 分配。
                if (!GetGlobalThreadPool().Submit(std::move(task)))
                {
                    LOG_WARN("Thread pool rejected dispatch task");
                    return false;
                }
                return true;
            };
        }

        /// @brief 把一条已完整的逻辑消息交给每连接派发器
        ///
        /// @return false 表示队列超限/已关闭/投递被拒，调用方应关闭该连接
        ///         （除非过载回调已把回包入队使连接进入 closing）。
        bool DispatchMessage(const std::shared_ptr<ClientContext> &ctx, std::vector<uint8_t> data,
                             const bool batch = false)
        {
            const auto client_id = ctx->cid;

            if (!ctx->dispatch_handler || !ctx->dispatch_scheduler)
            {
                // 防御：理论上 accept 路径一定初始化过；缺失时就地补建一次。
                InitDispatch(ctx);
            }
            if (ctx->closing.load(std::memory_order_acquire))
            {
                // 过载回包已入队：后续帧不再派发。
                return false;
            }

            const ServerOptions options = CurrentOptions();
            // 同时按条数与字节做背压；跨连接预算在入队时原子占用。
            auto original = data;
            if (!ctx->dispatcher->PushBudgeted(std::move(data), ctx->dispatch_handler, ctx->dispatch_scheduler,
                                               options.max_pending_per_client, options.max_pending_bytes_per_client,
                                               batch, &budget_.dispatch, &ProcessBudget(),
                                               ctx->exempt.load(std::memory_order_acquire)))
            {
                LOG_WARN("Per-connection queue full/rejected (limits: {} msgs / {} bytes, pending: {} bytes), "
                         "client_id={}",
                         options.max_pending_per_client, options.max_pending_bytes_per_client,
                         ctx->dispatcher->PendingBytes(), client_id);
                if (batch)
                {
                    // 批量帧不回调，直接失败关闭（与 Rust 一致）。
                    return false;
                }
                // 记录供过载回调使用的原始消息：回调由 HandleClientEvent 在
                // 释放 write_mutex 后调用（回调内 SendToClient 会重入写锁）。
                ctx->overload_raw     = std::move(original);
                ctx->overload_pending = true;
                return false;
            }
            return true;
        }

        /// @brief 归还 `n` 字节写预算（不超过该连接已保留的额度）；调用方持有 ctx->write_mutex。
        void ReleaseWriteBudget(const std::shared_ptr<ClientContext> &ctx, const size_t n)
        {
            const size_t released = std::min(n, ctx->reserved);
            if (released == 0)
                return;
            ctx->reserved -= released;
            budget_.write.release(released);
            ProcessBudget().release(released);
        }

        bool StartWrite(const std::shared_ptr<ClientContext> &ctx)
        {
            if (ctx->pending_writes.empty())
            {
                ReleaseWriteBudget(ctx, ctx->reserved);
                ctx->writing = false;
                if (!ctx->armed)
                {
                    ctx->need_write_arm = false;
                    return true;
                }
                return Arm(ctx, false);
            }
            // 若连接已被并发关闭，不得再 send：fd 可能已被 close / 被 accept4 复用。
            if (ctx->closed.load(std::memory_order_acquire))
            {
                ctx->writing = false;
                return false;
            }
            ctx->writing = true;
            ssize_t sent = send(ctx->fd, ctx->pending_writes.data(), ctx->pending_writes.size(), MSG_NOSIGNAL);
            if (sent < 0)
            {
                if (errno != EAGAIN && errno != EWOULDBLOCK)
                {
                    ctx->writing = false;
                    return false;
                }
                sent = 0;
            }
            ctx->pending_writes.erase(ctx->pending_writes.begin(), ctx->pending_writes.begin() + sent);
            // 同步扣减字节计数，否则计数器只增不减，最终会让每条连接
            // 都被误判为"写队列满"。实际发出的字节同时归还跨连接/进程写预算。
            const size_t released = static_cast<size_t>(sent);
            ctx->pending_write_bytes =
                ctx->pending_write_bytes > released ? ctx->pending_write_bytes - released : 0;
            ReleaseWriteBudget(ctx, released);
            if (ctx->pending_writes.empty())
            {
                // 待写全部发完：归还该连接剩余的全部写预算（含分片/过载回包等）。
                ReleaseWriteBudget(ctx, ctx->reserved);
            }

            // `armed == false` 说明当前正在某个 worker 的事件处理途中（本函数
            // 就是从那里被调进来的），此时**不能** arm：一旦重新 arm，内核会
            // 把下一个事件交给另一个 worker，而本线程还在处理这条连接。
            // 那个 worker 会在 `HandleClientEvent` 入口的互斥上等待，等我们
            // 返回后它接着处理——最终 arm 由它完成，不会漏。
            ctx->writing = !ctx->pending_writes.empty();
            if (!ctx->armed)
            {
                // 处理途中：只更新 pending 状态，arm 交给事件处理收尾。
                ctx->need_write_arm = ctx->writing;
                return true;
            }
            return Arm(ctx, ctx->writing);
        }

        // CloseClientLocked 在**已持有 mutex_** 的前提下从 map 移除并执行幂等 teardown。
        //
        // 顺序也必须与 Windows 一致：先置 closed 再关 fd，这样任何在
        // write_mutex 内二次检查 closed 的路径（SendToClient / StartWrite）
        // 都会看到"已关闭"并拒绝写入，而不是对已关闭的 fd 写。
        void CloseClientLocked(const std::shared_ptr<ClientContext> &ctx)
        {
            {
                std::lock_guard<std::mutex> write_lock(ctx->write_mutex);
                if (!ctx->closed.exchange(true, std::memory_order_acq_rel))
                {
                    ctx->writing = false;
                    // 连接关闭：归还该连接尚保留的全部跨连接/进程写预算。
                    ReleaseWriteBudget(ctx, ctx->reserved);
                    ctx->pending_writes.clear();
                    ctx->pending_write_bytes = 0; // 计数同步清零
                    ctx->closing.store(false, std::memory_order_release);
                    const int fd             = ctx->fd;
                    // EPOLL_CTL_DEL 也放进临界区：保证"从 epoll 摘除"与
                    // "关闭 fd" 对外是一个原子动作，不会出现"fd 已关闭但
                    // 事件仍留在就绪队列里"的窗口。
                    epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, fd, nullptr);
                    ctx->registered.store(false, std::memory_order_release);
                    close(fd);
                    if (connected_count_.load(std::memory_order_acquire) > 0)
                    {
                        connected_count_.fetch_sub(1, std::memory_order_acq_rel);
                    }
                }
            }
            // 放在 write_mutex 之外：dispatcher 有自己的锁，嵌套进去没有
            // 收益反而扩大临界区。连接级关闭保留已完整收到的条目（由 drain
            // 交付并归还预算），只拒收新消息。
            ctx->dispatcher->Close(false);
        }

        // CloseClient 公开入口:按唯一 ClientId 查找,加锁后委托 CloseClientLocked。
        void CloseClient(const ClientId cid)
        {
            std::shared_ptr<ClientContext> ctx;
            {
                std::unique_lock<std::shared_mutex> lock(mutex_);
                const auto it = clients_.find(cid);
                if (it == clients_.end())
                    return;
                ctx = it->second;
                clients_.erase(it);
            }
            CloseClientLocked(ctx);
            NotifyDisconnected(cid);
        }

        /**
         * @brief 查询对端身份
         */
        PeerCredentials QueryPeerCredentials(const int fd) const
        {
            PeerCredentials creds;
    #if defined(SO_PEERCRED)
            struct ucred uc{};
            socklen_t len = sizeof(uc);
            if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &uc, &len) == 0 && len == sizeof(uc))
            {
                creds.valid = true;
                creds.pid   = static_cast<uint32_t>(uc.pid);
                creds.uid   = static_cast<uint32_t>(uc.uid);
                creds.gid   = static_cast<uint32_t>(uc.gid);
            }
            else
            {
                LOG_WARN("SO_PEERCRED failed, errno={}", errno);
            }
    #endif
            return creds;
        }

        /// @brief 触发对端身份回调回调在锁外调用。
        void NotifyCredentials(const ClientId cid, const PeerCredentials &creds)
        {
            ClientCredentialsCallback callback;
            {
                std::lock_guard<std::mutex> lock(credentials_callback_mutex_);
                callback = credentials_callback_;
            }
            if (!callback)
                return;
            try
            {
                callback(cid, creds);
            }
            catch (const std::exception &e)
            {
                LOG_ERROR("Credentials callback threw: client_id={}, error={}", cid, e.what());
            }
            catch (...)
            {
                LOG_ERROR("Credentials callback threw unknown exception: client_id={}", cid);
            }
        }

        /// @brief 触发连接建立回调回调在锁外调用。
        void NotifyConnected(const ClientId cid)
        {
            ClientConnectedCallback callback;
            {
                std::lock_guard<std::mutex> lock(connected_callback_mutex_);
                callback = connected_callback_;
            }
            if (!callback)
                return;
            try
            {
                callback(cid);
            }
            catch (const std::exception &e)
            {
                LOG_ERROR("Connected callback threw: client_id={}, error={}", cid, e.what());
            }
            catch (...)
            {
                LOG_ERROR("Connected callback threw unknown exception: client_id={}", cid);
            }
        }

        /// @brief 读取服务端参数快照
        ServerOptions CurrentOptions() const
        {
            std::lock_guard<std::mutex> lock(options_mutex_);
            return options_;
        }

        /// @brief 当前**有效**的连接上限
        ///
        /// `ServerOptions::max_connections` 是用户配置值；这里是它经过 fd 预算
        /// 裁剪后的结果。两者不同时，`CheckFdBudget()` 已经打过 WARN 说明差异。
        size_t CurrentMaxConnections() const
        {
            const size_t effective = effective_limit_.load(std::memory_order_acquire);
            return effective != 0 ? effective : CurrentOptions().max_connections;
        }

        /// @brief 用户配置的原始连接上限（未经 fd 预算裁剪）。
        size_t ConfiguredMaxConnections() const { return CurrentOptions().max_connections; }
        size_t CurrentReadChunkSize() const
        {
            const auto size = CurrentOptions().read_chunk_size;
            return size == 0 ? kIpcServerReadChunkSize : size;
        }

        /// @brief 触发断开回调回调在锁外调用，允许上层做清理与重新登记。
        void NotifyDisconnected(const ClientId cid)
        {
            ClientDisconnectedCallback callback;
            {
                std::lock_guard<std::mutex> lock(disconnect_callback_mutex_);
                callback = disconnected_callback_;
            }
            if (!callback)
                return;
            try
            {
                callback(cid);
            }
            catch (const std::exception &e)
            {
                LOG_ERROR("Disconnected callback threw: client_id={}, error={}", cid, e.what());
            }
            catch (...)
            {
                LOG_ERROR("Disconnected callback threw unknown exception: client_id={}", cid);
            }
        }

        std::string server_name_;
        std::atomic<bool> running_;
        int listen_fd_, epoll_fd_, wakeup_fd_;
        /// @brief epoll 工作线程按 `io_worker_*` 参数按需扩容，
        ///        运行期会在 accept 路径追加。
        /// @note 任何读写 `workers_` 的路径都必须持有 `workers_mutex_`：
        ///       accept 线程可能正在追加，Stop() 正在 join 并清空。
        std::vector<std::thread> workers_;
        /// @brief 保护 `workers_`锁序：`workers_mutex_` 只在自身
        ///        临界区内使用，不会在其内取 `mutex_` / `write_mutex`。
        mutable std::mutex workers_mutex_;
        /// @brief 按需扩容参数，Start 后只读。
        WorkerGrowthPlan growth_;
        /// @brief 连接表锁：读多写少（发送查表/完成包/Stop 快照），
        /// 写只发生在 accept 与 CloseClient。用 shared_mutex 让并发发送并行。
        std::shared_mutex mutex_;
        std::unordered_map<ClientId, std::shared_ptr<ClientContext>> clients_;
        /// @brief 已建立连接数
        std::atomic<size_t> connected_count_{0};
        /// @brief 按 fd 预算裁剪后的**有效**连接上限0 = 不限制。
        std::atomic<size_t> effective_limit_{0};
        /// @brief EMFILE 时用来"排积压"的预留 fd-1 表示未打开。
        int reserve_fd_ = -1;
        /// @brief 是否已有一个待执行的监听 fd 重注册任务
        std::atomic<bool> listen_rearm_pending_{false};
        ServerRecvDataCallback callback_;
        /// @brief 协议层帧消费器（由门面注入）：平台层只搬字节。
        IFrameConsumer *frames_ = nullptr;
        std::mutex disconnect_callback_mutex_;
        ClientDisconnectedCallback disconnected_callback_;
        std::mutex connected_callback_mutex_;
        ClientConnectedCallback connected_callback_;
        mutable std::mutex options_mutex_;
        ServerOptions options_;
        /// @brief 服务端级跨连接容量预算（待派发 / 待写分开计费）。
        ServerBudget budget_;
        std::mutex credentials_callback_mutex_;
        ClientCredentialsCallback credentials_callback_;
        /// @brief 背压回调：队列超限时把原始消息交给上层。
        std::mutex overload_callback_mutex_;
        ClientOverloadCallback overload_callback_;
    };

    /**
     * @brief Linux 上恒为 false。
     *
     * 该函数回答的是"Windows 的 AF_UNIX 后端是否可用"；Linux 走的是
     * 抽象命名空间实现，不属于这条代码路径（两者协议一致）。
     */
    bool AfUnixAvailable()
    {
        return false;
    }

    std::unique_ptr<IClientConnectionImpl> CreateClientConnectionImpl()
    {
        return std::unique_ptr<IClientConnectionImpl>(new ClientConnectionImplLinux());
    }

    std::shared_ptr<IServerImpl> CreateServerImpl()
    {
        return std::shared_ptr<ServerImplLinux>(new ServerImplLinux());
    }
} // namespace tyke
#endif
