/**
 * @file ipc_platform_win.cpp
 * @brief Windows 平台 IPC 实现。基于命名管道 (Named Pipe) + IOCP 完成端口模型的客户端和服务端。
 *
 *   I/O worker 按需扩容：Start 时先建 `io_worker_min_workers` 个，
 *   已建立连接数每跨过 `io_worker_threshold` 就追加 1 个，上限为
 *   `io_worker_max_workers`（默认 CPU 核数），只增不减。
 *
 * @author Nick
 * @date 2026/04/19
 */

#ifdef _WIN32
    #include "tyke/common/log_def.h"
    #include "tyke/common/tyke_utils.h"
    #include "tyke/component/thread_pool.h"
    #include <memory>

    #include "tyke/common/frame_consumer.h"
    #include "tyke/protocol/frame.h"
    #include "tyke/ipc/ipc_internal_platform.h"
    #include "tyke/protocol/frame_pipeline.h"
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #include <algorithm>
    #include <atomic>
    #include <deque>
    #include <mutex>
    #include <shared_mutex>
    #include <system_error>
    #include <thread>
    #include <unordered_map>
    #include <windows.h>

    #include "tyke/ipc/ipc_dispatch_queue.h"
    #include "tyke/ipc/ipc_budget.h"
    #include "tyke/common/transport_hook.h"

namespace tyke
{
    // 原子计数器，为每个客户端生成唯一 ID，避免将 HANDLE 强制转换为 ClientId 的未定义行为
    static std::atomic<ClientId> g_next_client_id{1};

    class ClientConnectionImplWin : public IClientConnectionImpl
    {
    public:
        ClientConnectionImplWin() = default;

        ~ClientConnectionImplWin() override
        {
            ClientConnectionImplWin::Close();
        }

        /** @brief 连接到命名管道服务端。打开 \\.\pipe\<name>，设置 OVERLAPPED 和字节读取模式。 */
        BoolResult Connect(std::string_view server_name, const uint32_t timeout_ms, uint32_t rw_timeout_ms) override
        {
            LOG_INFO("ipc client connecting to: {}", server_name);
            // 给出具体的非法原因，而不是笼统的 "invalid server name"。
            if (std::string detail; utils::ValidateServerName(server_name, &detail) !=
                                    utils::ServerNameError::kOk)
            {
                return Status::Err(Error{InternalErrorCode::kConnectFailed,
                                         "invalid server name '" + std::string(server_name) + "': " + detail});
            }
            const std::string name = std::string(R"(\\.\pipe\)") + std::string(server_name);
            const auto deadline    = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
            for (;;)
            {
                if (!WaitNamedPipeA(name.c_str(), timeout_ms))
                {
                    const DWORD wait_err = GetLastError();
                    if (wait_err == ERROR_PIPE_BUSY && std::chrono::steady_clock::now() < deadline)
                    {
                        std::this_thread::sleep_for(std::chrono::milliseconds(10));
                        continue;
                    }
                    return Status::Err(Error{InternalErrorCode::kConnectFailed,
                                             std::string("WaitNamedPipe failed for: ") +
                                                 std::string(server_name) + " (error " +
                                                 std::to_string(wait_err) + ")"});
                }
                {
                    std::lock_guard<std::mutex> handle_lock(handle_mutex_);
                    if (pipe_ != INVALID_HANDLE_VALUE)
                    {
                        CancelIoEx(pipe_, nullptr);
                        CloseHandle(pipe_);
                        pipe_ = INVALID_HANDLE_VALUE;
                    }
                }
                HANDLE new_pipe = CreateFileA(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                              OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
                if (new_pipe != INVALID_HANDLE_VALUE)
                {
                    {
                        std::lock_guard<std::mutex> handle_lock(handle_mutex_);
                        pipe_ = new_pipe;
                    }
                    // 复用实例重新连接时必须复位"本地已关闭"标记，
                    // 否则新连接上的读循环会立刻按 kClosedByLocal 退出
                    closed_.store(false, std::memory_order_release);
                    // 记录默认 I/O 超时：Write/ReadLoop 传入 0 时使用它。
                    rw_timeout_ms_.store(rw_timeout_ms, std::memory_order_release);
                    break;
                }
                const DWORD create_err = GetLastError();
                if (create_err == ERROR_PIPE_BUSY && std::chrono::steady_clock::now() < deadline)
                {
                    // 实例在 WaitNamedPipe 与 CreateFile 之间被抢走：退避后重试。
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                    continue;
                }
                return Status::Err(Error{InternalErrorCode::kConnectFailed,
                                         std::string("CreateFile failed for pipe: ") +
                                             std::string(server_name) + " (error " +
                                             std::to_string(create_err) + ")"});
            }
            // 与服务端保持一致：跳过同步 I/O 完成时的自动 IOCP 通知，
            // 避免因 Windows 默认行为导致同一操作产生多个完成包。
            // 注意：客户端使用 OVERLAPPED + WaitForSingleObject，不挂 IOCP，
            // 本设置对客户端是空操作，保留它以和服务端代码形态一致。
            HANDLE pipe_snapshot = INVALID_HANDLE_VALUE;
            {
                std::lock_guard<std::mutex> handle_lock(handle_mutex_);
                pipe_snapshot = pipe_;
            }
            if (pipe_snapshot != INVALID_HANDLE_VALUE)
            {
                SetFileCompletionNotificationModes(pipe_snapshot, FILE_SKIP_COMPLETION_PORT_ON_SUCCESS);
                DWORD mode = PIPE_READMODE_BYTE;
                SetNamedPipeHandleState(pipe_snapshot, &mode, nullptr, nullptr);
            }
            return Status::Ok();
        }

        BoolResult Write(const void *data, const size_t size, const uint32_t timeout_ms) override
        {
            if (size > static_cast<size_t>(kProtocolMaxMessageLen))
            {
                return Status::Err(InternalErrorCode::kMessageTooLarge,
                                   "message size " + std::to_string(size) + " exceeds limit " +
                                       std::to_string(kProtocolMaxMessageLen));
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
                return WriteExact(frame.data(), frame.size(), timeout_ms);
            }

            const auto *ptr  = static_cast<const uint8_t *>(data);
            size_t remaining = size;
            size_t offset    = 0;
            while (remaining > 0)
            {
                const size_t chunk_size = std::min(remaining, static_cast<size_t>(frame::kFragmentChunkSize));
                std::vector<uint8_t> fragment_payload;
                fragment_payload.reserve(frame::kFragmentHeaderSize + chunk_size);
                frame::FrameParser::EncodeLe32(static_cast<uint32_t>(size), fragment_payload);
                frame::FrameParser::EncodeLe32(static_cast<uint32_t>(offset), fragment_payload);
                fragment_payload.insert(fragment_payload.end(), ptr, ptr + chunk_size);
                auto frame        = frame::FrameParser::BuildFrame(frame::kMsgDataFragment, fragment_payload);
                auto write_result = WriteExact(frame.data(), frame.size(), timeout_ms);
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
            bool expected = false;
            if (!in_use_.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
                return Status::Err("connection busy: concurrent operation detected");
            struct ScopedRelease
            {
                std::atomic<bool> &flag;
                ~ScopedRelease() { flag.store(false, std::memory_order_release); }
            } guard{in_use_};
            return WriteExact(static_cast<const uint8_t *>(data), size, timeout_ms);
        }

        /** @brief 进入读循环。持续提取帧、处理分片重组，通过回调交付完整消息。
         * 线程模型：读与写使用**独立的守卫**（read_in_use_ / in_use_），
         * 因此一个线程可以长期阻塞在 ReadLoop 中接收服务端推送，同时另一个线程
         * 正常 Write——这是"长连接全双工"的必要条件。
         *
         * 接收状态（raw_buf / plain_buf / 分片重组）挂到成员上而非栈上，二次进入
         * ReadLoop（例如首次因超时返回后再调用）不会丢掉尚未拼完整的半帧。
         */
        ReadLoopResult ReadLoop(const ClientRecvDataCallback &callback, const uint32_t timeout_ms,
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
            uint8_t chunk[131072]; // 128KB stack 分配，避免大消息栈溢出
            // 读事件改为**每次 ReadLoop 调用**创建、退出时关闭：
            HANDLE read_event = CreateEvent(nullptr, TRUE, FALSE, nullptr);
            if (!read_event)
                return ReadLoopResult::Error("read loop: failed to create event handle");
            struct EventGuard
            {
                HANDLE handle;
                ~EventGuard()
                {
                    if (handle)
                        CloseHandle(handle);
                }
            } event_guard{read_event};
            const DWORD effective_timeout = EffectiveTimeout(timeout_ms);
            while (true)
            {
                if (closed_.load(std::memory_order_acquire))
                    return ReadLoopResult::ClosedByLocal();
                ResetEvent(read_event);
                // OVERLAPPED 必须活到"完成或被取消"为止，不能是栈对象。
                OVERLAPPED ov{};
                ov.hEvent        = read_event;
                DWORD bytes_read = 0;
                // 快照管道句柄；调用 ReadFile 时持 handle_mutex_，保证 Close()
                // 不会在 ReadFile 执行期间关闭这个句柄（避免句柄值被复用后
                // ReadFile 作用到另一个对象上）。等待阶段不持锁。
                HANDLE pipe = INVALID_HANDLE_VALUE;
                BOOL result = FALSE;
                {
                    std::lock_guard<std::mutex> handle_lock(handle_mutex_);
                    pipe = pipe_;
                    if (pipe == INVALID_HANDLE_VALUE)
                        result = FALSE;
                    else
                        result = ReadFile(pipe, chunk, sizeof(chunk), &bytes_read, &ov);
                }
                if (pipe == INVALID_HANDLE_VALUE)
                {
                    return closed_.load(std::memory_order_acquire)
                               ? ReadLoopResult::ClosedByLocal()
                               : ReadLoopResult::PeerClosed();
                }
                if (!result)
                {
                    if (const DWORD error = GetLastError(); error == ERROR_IO_PENDING || error == ERROR_MORE_DATA)
                    {
                        if (WaitForSingleObject(read_event, effective_timeout) != WAIT_OBJECT_0)
                        {
                            // 超时：必须先取消并收割这条挂起的读，内核才不会
                            // 继续引用这个栈上的 OVERLAPPED。
                            CancelIoEx(pipe, &ov);
                            DWORD discarded = 0;
                            (void) GetOverlappedResult(pipe, &ov, &discarded, TRUE);
                            if (closed_.load(std::memory_order_acquire))
                                return ReadLoopResult::ClosedByLocal();
                            return ReadLoopResult::Timeout(timeout_ms);
                        }
                        // Close() 关闭本地管道会取消挂起的读：先认本地关闭，
                        // 避免对已关闭的句柄调用 GetOverlappedResult。
                        if (closed_.load(std::memory_order_acquire))
                            return ReadLoopResult::ClosedByLocal();
                        if (!GetOverlappedResult(pipe, &ov, &bytes_read, FALSE))
                        {
                            const DWORD ov_err = GetLastError();
                            if (ov_err == ERROR_OPERATION_ABORTED &&
                                closed_.load(std::memory_order_acquire))
                            {
                                // 本端 Close() 取消了挂起的读 —— 是调用方自己的动作。
                                return ReadLoopResult::ClosedByLocal();
                            }
                            if (ov_err == ERROR_BROKEN_PIPE || ov_err == ERROR_PIPE_NOT_CONNECTED)
                            {
                                // 对端已关闭 —— 正常生命周期，不是 IO 错误。
                                return ReadLoopResult::PeerClosed();
                            }
                            if (ov_err != ERROR_MORE_DATA)
                            {
                                return ReadLoopResult::Error("read loop: GetOverlappedResult failed with error " +
                                                             std::to_string(ov_err));
                            }
                        }
                    }
                    else
                    {
                        // 命名管道的 ERROR_BROKEN_PIPE / ERROR_PIPE_NOT_CONNECTED
                        // 就是"对端关闭"，属于正常生命周期。
                        if (error == ERROR_OPERATION_ABORTED && closed_.load(std::memory_order_acquire))
                            return ReadLoopResult::ClosedByLocal();
                        if (error == ERROR_BROKEN_PIPE || error == ERROR_PIPE_NOT_CONNECTED)
                            return ReadLoopResult::PeerClosed();
                        if (error == ERROR_INVALID_HANDLE && closed_.load(std::memory_order_acquire))
                            return ReadLoopResult::ClosedByLocal();
                        return ReadLoopResult::Error("read loop: ReadFile failed with error " +
                                                     std::to_string(error));
                    }
                }
                if (bytes_read == 0)
                {
                    // 0 字节读完成 = 对端关闭（与 Linux 的 recv 返回 0 对称）。
                    return ReadLoopResult::PeerClosed();
                }
                raw_buf_.insert(raw_buf_.end(), chunk, chunk + bytes_read);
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
            // 正常不可达：0 字节读已在上面按 kPeerClosed 返回。
            return ReadLoopResult::PeerClosed();
        }

        /** @brief 关闭客户端连接：取消 pending I/O、关闭管道和事件句柄、清空重组缓冲区。 */
        void Close() override
        {
            LOG_INFO("ipc client closing connection");
            // 先置标记再取消 I/O。读线程被 CancelIoEx 唤醒后会看到
            // closed_=true，从而把结果报成 kClosedByLocal（而不是把它误判为
            // "对端关闭"）。
            closed_.store(true, std::memory_order_release);
            // 在 handle_mutex_ 内完成"取消 + 关闭 + 置无效"，与 ReadLoop
            // 中"取快照 + ReadFile"互斥，保证没有线程会在句柄被关闭后再使用它。
            {
                std::lock_guard<std::mutex> handle_lock(handle_mutex_);
                if (pipe_ != INVALID_HANDLE_VALUE)
                {
                    CancelIoEx(pipe_, nullptr);
                    CloseHandle(pipe_);
                    pipe_ = INVALID_HANDLE_VALUE;
                }
            }
            // 事件句柄不再属于本对象（见 ReadLoop：每个读循环自建自关）。
            frame_state_.reset();
            raw_buf_.clear();
            plain_buf_.clear();
        }

        bool IsValid() const override
        {
            std::lock_guard<std::mutex> handle_lock(handle_mutex_);
            return pipe_ != INVALID_HANDLE_VALUE;
        }

    private:
        /** @brief 计算本次 I/O 的有效超时：调用方传 0 时回落到 Connect 时登记的默认值。 */
        uint32_t EffectiveTimeout(uint32_t timeout_ms) const
        {
            if (timeout_ms != 0)
            {
                return timeout_ms;
            }
            return rw_timeout_ms_.load(std::memory_order_acquire);
        }

        /**
         * @brief 写出全部字节。
         */
        BoolResult WriteExact(const void *data, size_t size, uint32_t timeout_ms)
        {
            auto ptr                      = static_cast<const uint8_t *>(data);
            size_t remaining              = size;
            const DWORD effective_timeout = EffectiveTimeout(timeout_ms);
            // 写事件与写操作同寿命：Close() 不会碰它。
            HANDLE write_event = CreateEvent(nullptr, TRUE, FALSE, nullptr);
            if (!write_event)
                return Status::Err("write exact: failed to create event handle");
            struct EventGuard
            {
                HANDLE handle;
                ~EventGuard()
                {
                    if (handle)
                        CloseHandle(handle);
                }
            } event_guard{write_event};
            while (remaining > 0)
            {
                ResetEvent(write_event);
                OVERLAPPED ov{};
                ov.hEvent     = write_event;
                DWORD written = 0;
                HANDLE pipe   = INVALID_HANDLE_VALUE;
                BOOL result   = FALSE;
                {
                    std::lock_guard<std::mutex> handle_lock(handle_mutex_);
                    pipe = pipe_;
                    if (pipe != INVALID_HANDLE_VALUE)
                        result = WriteFile(pipe, ptr, static_cast<DWORD>(remaining), &written, &ov);
                }
                if (pipe == INVALID_HANDLE_VALUE)
                    return Status::Err("write exact: connection is not established");
                if (!result)
                {
                    if (GetLastError() == ERROR_IO_PENDING)
                    {
                        if (WaitForSingleObject(write_event, effective_timeout) != WAIT_OBJECT_0)
                        {
                            CancelIoEx(pipe, &ov);
                            DWORD discarded = 0;
                            (void) GetOverlappedResult(pipe, &ov, &discarded, TRUE);
                            return Status::Err("write exact: wait timeout");
                        }
                        if (!GetOverlappedResult(pipe, &ov, &written, FALSE))
                        {
                            return Status::Err("write exact: GetOverlappedResult failed with error " +
                                               std::to_string(GetLastError()));
                        }
                    }
                    else
                    {
                        return Status::Err("write exact: WriteFile failed with error " +
                                           std::to_string(GetLastError()));
                    }
                }
                if (written == 0)
                    return Status::Err("write exact: wrote zero bytes");
                ptr += written;
                remaining -= written;
            }
            return Status::Ok();
        }

        // 管道句柄与 read_buf_ 等接收状态由 handle_mutex_ 保护。
        // 读/写数据本身由 in_use_ / read_in_use_ 分守卫（互不冲突）。
        mutable std::mutex handle_mutex_;
        HANDLE pipe_ = INVALID_HANDLE_VALUE;
        /// @brief Connect 时登记的默认读/写超时（毫秒）。调用方传 0 时使用。
        std::atomic<uint32_t> rw_timeout_ms_{0};
        /// @brief 分片重组状态
        /// @brief 协议层私有的读循环状态（半帧/分片重组），随连接存活。
        std::unique_ptr<IFrameState> frame_state_;
        // 读/写各自独立的守卫：
        // - in_use_ 保护写路径（同一时刻只能有一条整消息在写）
        // - read_in_use_ 保护读路径，允许读与写并行（全双工长连接）
        std::atomic<bool> in_use_{false};
        std::atomic<bool> read_in_use_{false};
        /// @brief 本端是否已关闭
        std::atomic<bool> closed_{false};
        // 跨 ReadLoop 调用保留的接收缓冲：一次超时返回不得丢弃尚未拼完整的半帧。
        std::vector<uint8_t> raw_buf_;
        std::vector<uint8_t> plain_buf_;
    };

    class ServerImplWin : public IServerImpl, public std::enable_shared_from_this<ServerImplWin>
    {
        struct ClientContext
        {
            OVERLAPPED read_ov{};
            OVERLAPPED write_ov{};
            HANDLE pipe;
            ClientId client_id = 0;
            std::vector<uint8_t> raw_recv_buf;
            std::vector<uint8_t> pending_writes;
            /// @brief pending_writes 中尚未发出的前缀长度
            size_t pending_write_off = 0;
            /// @brief 未发出的待写字节数
            size_t pending_write_unsent = 0;

            /// @brief 用新帧拼接到待写区尾部
            ///
            /// 若已消费前缀过大，先压缩再追加，保证底层数组不无限增长。
            void AppendPending(const std::vector<uint8_t> &bytes)
            {
                // 只在没有在途写时压缩：OVERLAPPED WriteFile 期间内核仍引用
                // 底层数组，搬移它会违反缓冲区生命周期要求。
                if (!writing.load(std::memory_order_acquire) && pending_write_off > 0 &&
                    pending_write_off >= pending_writes.size() / 2)
                {
                    pending_writes.erase(pending_writes.begin(),
                                         pending_writes.begin() +
                                             static_cast<std::ptrdiff_t>(pending_write_off));
                    pending_write_off = 0;
                }
                pending_writes.insert(pending_writes.end(), bytes.begin(), bytes.end());
                pending_write_unsent += bytes.size();
            }

            /// @brief 丢弃全部待写字节。
            void ClearPending()
            {
                pending_writes.clear();
                pending_write_off    = 0;
                pending_write_unsent = 0;
            }
            /// @brief pending_writes 的字节数由 write_mutex 保护。
            size_t pending_write_bytes = 0;
            /// @brief 是否已完成 accept（被客户端连上）。
            std::atomic<bool> connected;
            std::atomic<bool> writing{false};
            std::mutex write_mutex;

            /// @brief 连接是否已进入关闭流程
            ///
            /// 与 Linux 侧对齐：`closed` 才是"能否继续写"的真凭证。
            /// 不能用 `pipe != INVALID_HANDLE_VALUE` 代替——HANDLE 值在
            /// CloseHandle 之后会被系统立刻复用，判断会假阳性。
            std::atomic<bool> closed{false};
            /// @brief 豁免逃生：该连接不占用跨连接/进程预算（由 SetConnectionExempt 设置）。
            std::atomic<bool> exempt{false};
            /// @brief 该连接已向跨连接/进程写预算保留的字节数（由 write_mutex 保护）。
            size_t reserved = 0;

            /// @brief 单次读缓冲
            std::vector<uint8_t> read_buf;

            /// @brief 分片重组状态
            /// @brief 协议层私有的每连接状态（分片重组等）：传输层只持有句柄。
            std::unique_ptr<IFrameState> frame_state;

            /// @brief 每连接串行派发器
            std::shared_ptr<PerConnectionDispatcher> dispatcher =
                std::make_shared<PerConnectionDispatcher>();

            /// @brief 每连接只构建一次的派发 handler/scheduler
            PerConnectionDispatcher::Handler dispatch_handler;
            PerConnectionDispatcher::Scheduler dispatch_scheduler;

            ClientContext()
                : pipe(INVALID_HANDLE_VALUE), client_id(0), connected(false), writing(false), closed(false)
            { // 服务端 I/O 全部走 IOCP 完成通知，OVERLAPPED.hEvent 不需要。
                memset(&read_ov, 0, sizeof(read_ov));
                memset(&write_ov, 0, sizeof(write_ov));
            }

            ~ClientContext() = default;
        };

        /// @brief 按需扩容的解析结果
        ///
        /// 字段在 `Start()` 内解析一次，之后只读，运行期扩容路径无需再加锁。
        struct WorkerGrowthPlan
        {
            uint32_t threshold = 0; ///< 每 N 条已建立连接追加 1 个 worker。
            uint32_t cap       = 0; ///< worker 上限（<= CPU 核数）。
            uint32_t initial   = 0; ///< 启动时创建的 worker 数。
        };

    public:
        ServerImplWin() : running_(false), iocp_(nullptr)
        {
        }

        /** @brief 启动 IOCP 服务端：创建完成端口、预创建命名管道实例、启动工作线程池。 */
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
            if (running_.load())
                return Status::Err(InternalErrorCode::kAlreadyStarted, "server already running");
            if (frames == nullptr)
            {
                return Status::Err("frame consumer is required");
            }
            frames_      = frames;
            callback_    = std::move(callback);
            server_name_ = std::string(R"(\\.\pipe\)") + std::string(server_name);
            {
                const ServerOptions options = CurrentOptions();
                budget_.dispatch.set_limit(options.max_pending_bytes);
                budget_.write.set_limit(options.max_pending_write_bytes);
            }
            iocp_        = CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 0);
            if (!iocp_)
                return Status::Err(InternalErrorCode::kConnectFailed, "CreateIoCompletionPort failed");
            running_                             = true;
            constexpr size_t kMaxListenInstances = 255;
            {
                std::lock_guard<std::mutex> lock(options_mutex_);
                const size_t requested = options_.listen_backlog == 0 ? kIpcDefaultListenBacklog : options_.listen_backlog;
                if (requested > kMaxListenInstances)
                {
                    LOG_WARN("listen_backlog={} exceeds Windows pipe instance limit {}, clamping",
                             requested, kMaxListenInstances);
                    options_.listen_backlog = static_cast<uint32_t>(kMaxListenInstances);
                }
            }
            // 启动只建 `io_worker_min_workers` 个，其余在 accept 时由
            // `MaybeGrowWorkers()` 按连接数补建。
            ResolveWorkerGrowthPlan();
            const uint32_t num_workers = ResolveStartupWorkerCount();
            {
                std::lock_guard<std::mutex> lock(workers_mutex_);
                for (uint32_t i = 0; i < num_workers; ++i)
                {
                    workers_.emplace_back(&ServerImplWin::WorkerProc, this);
                }
            }
            LOG_INFO("iocp server started with {} worker(s), mode=on-demand, cap={}, threshold={}",
                     num_workers, growth_.cap, growth_.threshold);
            // 预创建足够多的监听实例，并在此后维持"空闲实例数 >= listen_backlog"。
            EnsureListeningInstances();
            // 一个监听实例都没建起来 = 服务端不可连接：必须如实返回失败，
            // 否则调用方以为 Start 成功、客户端却永远 WaitNamedPipe 超时。
            if (idle_listen_count_.load(std::memory_order_acquire) == 0)
            {
                running_ = false;
                JoinAllWorkersAndWake(1);
                CloseHandle(iocp_);
                iocp_ = nullptr;
                return Status::Err(InternalErrorCode::kConnectFailed,
                                   "no listening pipe instance could be created for " +
                                       std::string(server_name));
            }
            return Status::Ok();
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

        /** @brief 豁免逃生：该连接不占用跨连接/进程预算。 */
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

        void Stop() override
        {
            if (!running_.exchange(false))
                return;
            // 唤醒包数量与 join 集合都取自锁内快照，`running_` 已置 false，
            // 正在 accept 的 `MaybeGrowWorkers()` 不会再追加线程。
            JoinAllWorkersAndWake(1);
            std::vector<ClientId> closed_ids;
            {
                // 关停清理：与 CloseClient 对齐，先取消未完成的读/写 I/O，再关闭句柄。
                // worker 线程已 join（无并发 I/O 完成回调），此处 CancelIoEx 属防御性，
                // 确保管道上残留的 OVERLAPPED 不再被 IOCP 引用，避免资源悬挂。
                std::unique_lock<std::shared_mutex> lock(mutex_);
                for (auto &[cid, ctx] : clients_)
                {
                    {
                        // closed 与关句柄都在 write_mutex 内完成，与 StartWrite 互斥。
                        std::lock_guard<std::mutex> write_lock(ctx->write_mutex);
                        ctx->closed.store(true, std::memory_order_release);
                        ctx->writing = false;
                        ReleaseWriteBudget(ctx, ctx->reserved);
                        ctx->ClearPending();
                        ctx->pending_write_bytes = 0; // 计数同步清零
                        if (ctx->pipe != INVALID_HANDLE_VALUE)
                        {
                            CancelIoEx(ctx->pipe, &ctx->read_ov);
                            CancelIoEx(ctx->pipe, &ctx->write_ov);
                            DisconnectNamedPipe(ctx->pipe);
                            CloseHandle(ctx->pipe);
                            ctx->pipe = INVALID_HANDLE_VALUE;
                        }
                    }
                    // 服务端自身停止：排空任务不可能再执行，队列整体丢弃。
                    // 注意与 CloseClient 的 DropPartial 区分。
                    ctx->dispatcher->Clear();
                    closed_ids.push_back(cid);
                }
                clients_.clear();
                connected_count_.store(0, std::memory_order_release);
                // 存量实例已全部清掉，空闲计数必须同步归零，
                // 否则下次 Start() 会以为还有一堆实例可用而不再预建。
                idle_listen_count_.store(0, std::memory_order_release);
            }
            CloseHandle(iocp_);
            // 在锁外触发断开回调：上层回调可能再次调用 SendToClient/登记名字，
            // 若持锁调用会与 mutex_ 形成自死锁。
            for (const auto cid : closed_ids)
            {
                NotifyDisconnected(cid);
            }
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

            // 锁外先做一次快速检查（只能挡住明显情况）。
            if (ctx->closed.load(std::memory_order_acquire))
                return Status::Err(InternalErrorCode::kPeerClosed, "client already closed: " + std::to_string(id));

            if (data.size() <= frame::kFragmentChunkSize)
            {
                auto frame = frame::FrameParser::BuildFrame(frame::kMsgData, data);
                // 改用 unique_lock，超限时先解锁再走统一的 CloseClient。
                std::unique_lock<std::mutex> lock(ctx->write_mutex);
                // 进入 write_mutex 后再查一次——这一次才是权威判定，
                // 因为 CloseClient 也是在 write_mutex 内把 closed 置真并关句柄。
                if (ctx->closed.load(std::memory_order_acquire))
                    return Status::Err(InternalErrorCode::kPeerClosed, "client already closed: " + std::to_string(id));
                // 写队列字节上限。超限直接关掉慢读者，而不是无限缓冲。
                const ServerOptions options = CurrentOptions();
                const size_t write_cap      = options.max_pending_write_bytes_per_client;
                if (write_cap != 0 && ctx->pending_write_bytes + frame.size() > write_cap)
                {
                    LOG_WARN("Write queue full, dropping slow client: client_id={}, "
                             "pending_write_bytes={}, incoming={}, limit={}",
                             id, ctx->pending_write_bytes, frame.size(), write_cap);
                    lock.unlock();
                    CloseClient(ctx);
                    return Status::Err(InternalErrorCode::kOverloaded, "write queue full: " + std::to_string(id));
                }
                const size_t total           = frame.size();
                const bool exempt            = ctx->exempt.load(std::memory_order_acquire);
                const bool is_overload_reply = g_overload_target == static_cast<const void *>(ctx.get());
                if (!exempt && !is_overload_reply)
                {
                    if (!budget_.write.try_reserve(total))
                    {
                        return Status::Err(InternalErrorCode::kOverloaded,
                                           "server write budget exhausted: " + std::to_string(id));
                    }
                    if (!ProcessBudget().try_reserve(total))
                    {
                        budget_.write.release(total);
                        return Status::Err(InternalErrorCode::kOverloaded,
                                           "process write budget exhausted: " + std::to_string(id));
                    }
                    ctx->reserved += total;
                }
                ctx->AppendPending(frame);
                ctx->pending_write_bytes += frame.size();
                if (!ctx->writing)
                {
                    if (!StartWrite(ctx))
                        return Status::Err(InternalErrorCode::kWriteFailed, "SendToClient: StartWrite failed");
                }
                return Status::Ok();
            }

            size_t offset    = 0;
            size_t remaining = data.size();
            // 同小消息路径，超限时必须先解锁再走统一拆除。
            std::unique_lock<std::mutex> lock(ctx->write_mutex);
            if (ctx->closed.load(std::memory_order_acquire))
                return Status::Err(InternalErrorCode::kPeerClosed, "client already closed: " + std::to_string(id));

            // 分片路径同样受限。先算总帧长，别塞半截进队列。
            const size_t frag_total = [&data]() -> size_t {
                size_t total = 0;
                size_t left  = data.size();
                while (left > 0)
                {
                    const size_t chunk = std::min(left, static_cast<size_t>(frame::kFragmentChunkSize));
                    total += frame::kFrameHeaderSize + frame::kFragmentHeaderSize + chunk;
                    left -= chunk;
                }
                return total;
            }();
            const size_t frag_cap = CurrentOptions().max_pending_write_bytes_per_client;
            if (frag_cap != 0 && ctx->pending_write_bytes + frag_total > frag_cap)
            {
                LOG_WARN("Write queue full (fragmented), dropping slow client: client_id={}, "
                         "pending_write_bytes={}, incoming={}, limit={}",
                         id, ctx->pending_write_bytes, frag_total, frag_cap);
                lock.unlock();
                CloseClient(ctx);
                return Status::Err(InternalErrorCode::kOverloaded, "write queue full: " + std::to_string(id));
            }
            {
                const bool exempt            = ctx->exempt.load(std::memory_order_acquire);
                const bool is_overload_reply = g_overload_target == static_cast<const void *>(ctx.get());
                if (!exempt && !is_overload_reply)
                {
                    if (!budget_.write.try_reserve(frag_total))
                    {
                        return Status::Err(InternalErrorCode::kOverloaded,
                                           "server write budget exhausted: " + std::to_string(id));
                    }
                    if (!ProcessBudget().try_reserve(frag_total))
                    {
                        budget_.write.release(frag_total);
                        return Status::Err(InternalErrorCode::kOverloaded,
                                           "process write budget exhausted: " + std::to_string(id));
                    }
                    ctx->reserved += frag_total;
                }
            }

            while (remaining > 0)
            {
                const size_t chunk_size = std::min(remaining, static_cast<size_t>(frame::kFragmentChunkSize));
                std::vector<uint8_t> fragment_payload;
                frame::FrameParser::EncodeLe32(static_cast<uint32_t>(data.size()), fragment_payload);
                frame::FrameParser::EncodeLe32(static_cast<uint32_t>(offset), fragment_payload);
                std::vector<uint8_t> chunk(data.begin() + static_cast<std::ptrdiff_t>(offset),
                                           data.begin() + static_cast<std::ptrdiff_t>(offset + chunk_size));
                fragment_payload.insert(fragment_payload.end(), chunk.begin(), chunk.end());
                auto frame = frame::FrameParser::BuildFrame(frame::kMsgDataFragment, fragment_payload);
                ctx->AppendPending(frame);
                ctx->pending_write_bytes += frame.size();
                offset += chunk_size;
                remaining -= chunk_size;
            }
            if (!ctx->writing)
            {
                if (!StartWrite(ctx))
                    return Status::Err(InternalErrorCode::kWriteFailed, "SendToClient: StartWrite failed");
            }
            return Status::Ok();
        }

    private:
        /// @brief 启动时的 I/O worker 数：按需扩容的初始值。
        /// @note 必须在 `ResolveWorkerGrowthPlan()` 之后调用（依赖 `growth_.initial`）。
        uint32_t ResolveStartupWorkerCount() const
        {
            return growth_.initial;
        }

        /**
         * @brief 解析按需扩容参数，只在 `Start()` 调用一次。
         *
         * 归一化规则与 Linux 完全相同（见 `ipc_platform_linux.cpp` 的同名函数）：
         * - `io_worker_threshold == 0` → 默认值（当前 16）；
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
                hw = 2;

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
         * @brief 连接建立后按负载补建 worker
         *
         * 目标数量 = `clamp(ceil(已建立连接数 / threshold), initial, cap)`，
         * 只增不减。例如阈值 16、上限 8：1…16 条连接 1 个，17…32 条 2 个，
         * ……，113 条起 8 个封顶。
         *
         * @note `threshold` 是**每个 worker 承载的连接数**，不是连接上限：
         *       这里只决定"需要几个 worker"，不拒绝任何连接。
         *
         * 与 Linux 的差异：IOCP worker 阻塞在 `GetQueuedCompletionStatus` 上。
         * 新建线程后这里会投递一个 key==0 的唤醒包（运行期被当作 spurious
         * wakeup 忽略），让新线程立即进入完成包分发，而不是空等到下一次连接。
         *
         * 并发安全：多个 worker 可能同时处理 accept 完成包，用
         * `workers_mutex_` 串行化判断与建线程，并在锁内复查 `running_`，
         * 保证与 `Stop()` 的 join 集合不产生竞态。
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
                    workers_.emplace_back(&ServerImplWin::WorkerProc, this);
                }
                catch (const std::system_error &e)
                {
                    LOG_ERROR("failed to create on-demand iocp worker: {}, connected={}, current={}",
                              e.what(), connected, workers_.size());
                    break;
                }
                // 与 Linux 同理。新线程启动后会立刻阻塞在
                // GetQueuedCompletionStatus，而正在 accept 的旧 worker 已经
                // 取走了这条连接的完成包；不投递唤醒包的话，新线程可能一直
                // 空等到下一次连接才有机会参与处理。"建线程"应当立即体现为
                // 可用并发度，所以这里投递一个 key==0 的唤醒包（运行期会被
                // WorkerProc 识别为 spurious wakeup 并忽略，不改变任何状态）。
                if (iocp_ != nullptr)
                {
                    PostQueuedCompletionStatus(iocp_, 0, 0, nullptr);
                }
                LOG_INFO("on-demand iocp worker created: count={}, connected={}, threshold={}",
                         workers_.size(), connected, growth_.threshold);
            }
        }

        /**
         * @brief 唤醒并 join 全部 worker
         *
         * 调用前调用方必须已经把 `running_` 置为 false。步骤：
         * 1. 锁内取 worker 数（此时不会再有新增）；
         * 2. 为每个 worker 投递 `extra_wakeups` 个唤醒包。每个 worker 至少
         *    消费一个后退出；多投的包留给那些"取包时仍在跑循环、随后才看到
         *    running_==false"的 worker，保证它们也有包可取、不会卡在等待上。
         *    多余的包在 iocp 关闭时一并丢弃。
         * 3. **不持锁 join**：与 Linux 同理，避免"Stop 持锁等 worker、
         *    worker 等锁"的死锁。
         */
        void JoinAllWorkersAndWake(const size_t extra_wakeups)
        {
            size_t worker_count = 0;
            {
                std::lock_guard<std::mutex> lock(workers_mutex_);
                worker_count = workers_.size();
            }
            if (iocp_ != nullptr)
            {
                for (size_t i = 0; i < worker_count + extra_wakeups; ++i)
                {
                    PostQueuedCompletionStatus(iocp_, 0, 0, nullptr);
                }
            }
            for (auto &w : workers_)
            {
                if (w.joinable())
                    w.join();
            }
            std::lock_guard<std::mutex> lock(workers_mutex_);
            workers_.clear();
        }

        void WorkerProc()
        {
            while (running_)
            {
                DWORD bytes    = 0;
                ULONG_PTR key  = 0;
                OVERLAPPED *ov = nullptr;
                // 有等待延迟唤醒的派发队列时用有限等待（让超时后能重投）；空闲时保持 INFINITE。
                const DWORD wait_ms  = TransportHasDeferredDispatch() ? 50 : INFINITE;
                const BOOL ok        = GetQueuedCompletionStatus(iocp_, &bytes, &key, &ov, wait_ms);
                const auto client_id = static_cast<ClientId>(key);
                if (!ok && ov == nullptr)
                {
                    // 等待超时（wait_ms 到期）：唤醒被线程池拒绝而推迟的 drain。
                    if (GetLastError() == WAIT_TIMEOUT)
                    {
                        TransportWakeDeferredDispatch();
                    }
                }
                if (client_id == 0)
                {
                    // 唤醒包（Stop() 投递，key==0 && ov==nullptr）。
                    // 只有"确实在停止"时才退出；运行期间的 spurious 唤醒直接忽略。
                    if (!running_.load(std::memory_order_acquire))
                        break;
                    continue;
                }
                // 真实完成包：即使已在停止流程中也照常处理完，不丢数据。

                std::shared_ptr<ClientContext> ctx;
                {
                    std::shared_lock<std::shared_mutex> lock(mutex_);
                    auto it = clients_.find(client_id);
                    if (it == clients_.end())
                        continue;
                    ctx = it->second;
                }

                if (!ok)
                {
                    if (ov == nullptr)
                        continue;
                    const DWORD iocp_err = GetLastError();
                    if (iocp_err == ERROR_OPERATION_ABORTED)
                        continue;
                    LOG_WARN("IOCP completion error: {}, closing client", iocp_err);
                    CloseClient(ctx);
                    continue;
                }

                if (bytes == 0 && ctx->connected.load(std::memory_order_acquire))
                {
                    CloseClient(ctx);
                    continue;
                }

                if (!ctx->connected.load(std::memory_order_acquire))
                {
                    // 连接数上限在"接受连接"处判定（而不是等首帧）。
                    // 超限直接关掉这一条，不影响其它连接。判定必须在 accept
                    // 处完成，否则上限只是近似值，无法真正挡住连接洪水。
                    const size_t limit = CurrentMaxConnections();
                    if (limit != 0)
                    {
                        size_t current = connected_count_.load(std::memory_order_acquire);
                        bool admitted  = false;
                        while (current < limit)
                        {
                            if (connected_count_.compare_exchange_weak(
                                    current, current + 1, std::memory_order_acq_rel,
                                    std::memory_order_acquire))
                            {
                                admitted = true;
                                break;
                            }
                        }
                        if (!admitted)
                        {
                            LOG_WARN("Connection limit {} reached, rejecting client_id={}", limit,
                                     ctx->client_id);
                            CloseClient(ctx);
                            continue;
                        }
                    }
                    else
                    {
                        connected_count_.fetch_add(1, std::memory_order_acq_rel);
                    }

                    ctx->connected.store(true, std::memory_order_release);
                    // 这条实例不再空闲。
                    idle_listen_count_.fetch_sub(1, std::memory_order_acq_rel);
                    LOG_INFO("Client connected, client_id={}", ctx->client_id);
                    // 读缓冲改为按需分配（默认 64KB），不再为每条预创建管道
                    // 常驻 1MB。
                    ctx->read_buf.resize(CurrentReadChunkSize());
                    EnsureListeningInstances();
                    // 把内核给出的对端进程 id 上抛给上层。
                    NotifyCredentials(ctx->client_id, QueryPeerCredentials(ctx->pipe));
                    // 连接建立事件上抛给上层（此处尚不可能有用户数据）。
                    NotifyConnected(ctx->client_id);
                    // 按需模式下按"当前已建立连接数"补建 IOCP worker。
                    MaybeGrowWorkers();
                    PostRead(ctx);
                }
                else if (ov == &ctx->read_ov)
                {
                    if (bytes > 0)
                    {
                        ctx->raw_recv_buf.insert(ctx->raw_recv_buf.end(), ctx->read_buf.data(),
                                                 ctx->read_buf.data() + bytes);
                        if (!ProcessFrames(ctx))
                        {
                            LOG_WARN("ProcessFrames failed, closing client, client_id={}",
                                     ctx->client_id);
                            CloseClient(ctx);
                            continue;
                        }
                    }
                    else
                    {
                        LOG_INFO("Read completion with 0 bytes (client disconnected), client_id={}",
                                 ctx->client_id);
                        CloseClient(ctx);
                    }
                }
                else if (ov == &ctx->write_ov)
                {
                    bool should_close = false;
                    {
                        std::lock_guard<std::mutex> lock(ctx->write_mutex);
                        if (bytes <= ctx->pending_write_off + ctx->pending_write_unsent)
                        {
                            ctx->pending_write_off += static_cast<size_t>(bytes);
                            ctx->pending_write_unsent =
                                ctx->pending_write_unsent > bytes ? ctx->pending_write_unsent - bytes : 0;
                            // 同步扣减字节计数。
                            const size_t released    = static_cast<size_t>(bytes);
                            ctx->pending_write_bytes = ctx->pending_write_bytes > released
                                                           ? ctx->pending_write_bytes - released
                                                           : 0;
                            // 全部发出：直接重置，避免下次追加时触发不必要的压缩。
                            if (ctx->pending_write_unsent == 0)
                            {
                                ReleaseWriteBudget(ctx, ctx->reserved);
                                ctx->ClearPending();
                                ctx->pending_write_bytes = 0;
                            }
                            else
                            {
                                ReleaseWriteBudget(ctx, static_cast<size_t>(bytes));
                            }
                        }
                        else
                        {
                            ReleaseWriteBudget(ctx, ctx->reserved);
                            ctx->ClearPending();
                            ctx->pending_write_bytes = 0; // 计数同步清零
                        }
                        ctx->writing = false;
                        if (ctx->pending_write_unsent > 0)
                        {
                            if (!StartWrite(ctx))
                                should_close = true;
                        }
                    }
                    if (should_close)
                    {
                        LOG_WARN("StartWrite failed after write completion, closing client");
                        CloseClient(ctx);
                    }
                }
            }
        }

        BoolResult CreateListeningPipe()
        {
            // 管道缓冲区：64KB 与 read_chunk_size 默认值一致即可。
            constexpr DWORD kPipeBufferSize = 64 * 1024;
            // PIPE_REJECT_REMOTE_CLIENTS：tyke 只服务本机进程，拒绝远程 SMB
            // 客户端。但部分 Windows SDK/运行时组合会以 ERROR_INVALID_PARAMETER
            // 拒绝这个 flag（部分 Windows SDK/运行时组合会返回
            // ERROR_INVALID_PARAMETER），而它并非功能必需。因此先尝试带 flag，87 时退化为普通创建——安全增强
            // 在支持的平台上生效，不支持的平台上不阻断服务启动。
            DWORD open_mode = PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | PIPE_REJECT_REMOTE_CLIENTS;
            HANDLE pipe     = CreateNamedPipeA(server_name_.c_str(), open_mode,
                                               PIPE_TYPE_BYTE | PIPE_WAIT, PIPE_UNLIMITED_INSTANCES,
                                               kPipeBufferSize, kPipeBufferSize, 0, nullptr);
            if (pipe == INVALID_HANDLE_VALUE && GetLastError() == ERROR_INVALID_PARAMETER)
            {
                LOG_DEBUG("PIPE_REJECT_REMOTE_CLIENTS not supported here, retrying without it");
                open_mode = PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED;
                pipe      = CreateNamedPipeA(server_name_.c_str(), open_mode,
                                             PIPE_TYPE_BYTE | PIPE_WAIT, PIPE_UNLIMITED_INSTANCES,
                                             kPipeBufferSize, kPipeBufferSize, 0, nullptr);
            }
            if (pipe == INVALID_HANDLE_VALUE)
                return Status::Err("CreateNamedPipe failed with error " +
                                   std::to_string(GetLastError()));
            const auto ctx   = std::make_shared<ClientContext>();
            ctx->pipe        = pipe;
            ctx->client_id   = g_next_client_id.fetch_add(1, std::memory_order_relaxed);
            ctx->frame_state = frames_->NewConnection();
            InitDispatch(ctx);
            if (!CreateIoCompletionPort(pipe, iocp_, static_cast<ULONG_PTR>(ctx->client_id), 0))
            {
                const DWORD err = GetLastError();
                CloseHandle(pipe);
                return Status::Err("CreateIoCompletionPort for pipe failed with error " +
                                   std::to_string(err));
            }
            idle_listen_count_.fetch_add(1, std::memory_order_acq_rel);
            // 禁止同步 ReadFile 成功时 Windows 自动投递 IOCP 完成包。
            // 所有完成通知均由代码中的 PostQueuedCompletionStatus 显式投递，
            // 避免同一操作产生双重/多重完成包导致 DataCallback 被重复调用。
            SetFileCompletionNotificationModes(pipe, FILE_SKIP_COMPLETION_PORT_ON_SUCCESS);
            {
                std::unique_lock<std::shared_mutex> lock(mutex_);
                clients_[ctx->client_id] = ctx;
            }
            if (const BOOL pending = ConnectNamedPipe(pipe, &ctx->read_ov); !pending)
            {
                if (const DWORD err = GetLastError(); err == ERROR_PIPE_CONNECTED)
                {
                    PostQueuedCompletionStatus(iocp_, 0, static_cast<ULONG_PTR>(ctx->client_id), &ctx->read_ov);
                }
                else if (err != ERROR_IO_PENDING)
                {
                    CloseClient(ctx);
                    return Status::Err("ConnectNamedPipe failed with error " + std::to_string(err));
                }
            }
            return Status::Ok();
        }

        /// @brief 空闲监听实例的目标数量
        ///
        /// 0 视为不限制的意义不大（管道实例总得有），这里把 0 归一化为默认值，
        /// 避免"设成 0 就一个实例都不建、服务端起不来"这种更糟的失败模式。
        size_t TargetListenBacklog() const
        {
            const auto value = CurrentOptions().listen_backlog;
            return value == 0 ? kIpcDefaultListenBacklog : value;
        }

        /// @brief 把空闲监听实例补到目标数量
        ///
        /// 调用时机：`Start()` 一次、每次 accept 之后一次。用"补差"而不是
        /// "1:1 补一个"——补建本身要走一次 CreateNamedPipe + ConnectNamedPipe，
        /// 在短连接 churn 下 1:1 的补建速度追不上消耗速度。
        ///
        /// @note 这里不持 `mutex_`：`CreateListeningPipe` 内部自己加锁登记
        ///       `clients_`，而 `idle_listen_count_` 是原子的。
        void EnsureListeningInstances()
        {
            const auto target = TargetListenBacklog();
            for (;;)
            {
                const auto idle = idle_listen_count_.load(std::memory_order_acquire);
                if (idle >= target)
                {
                    break;
                }
                if (auto result = CreateListeningPipe(); !result)
                {
                    // 创建失败（句柄耗尽等）不该无限重试，留一条 WARN 后退出，
                    // 下一个 accept 还会再试。
                    LOG_WARN("CreateListeningPipe failed while replenishing: {}", result.error());
                    break;
                }
            }
        }

        void PostRead(const std::shared_ptr<ClientContext> &ctx)
        {
            // 服务端走 IOCP 完成通知，OVERLAPPED.hEvent 不需要（保持 NULL）。
            memset(&ctx->read_ov, 0, sizeof(ctx->read_ov));
            if (ctx->read_buf.empty())
            {
                ctx->read_buf.resize(CurrentReadChunkSize());
            }
            DWORD bytes   = 0;
            const BOOL ok = ReadFile(ctx->pipe, ctx->read_buf.data(), static_cast<DWORD>(ctx->read_buf.size()), &bytes,
                                     &ctx->read_ov);
            if (ok)
            {
                // 同步完成：IOCP 默认不为同步完成投递完成包，必须手动投递。
                PostQueuedCompletionStatus(iocp_, bytes,
                                           static_cast<ULONG_PTR>(ctx->client_id), &ctx->read_ov);
                return;
            }
            const DWORD err = GetLastError();
            if (err == ERROR_IO_PENDING || err == ERROR_MORE_DATA)
                return;
            if (err == ERROR_OPERATION_ABORTED || err == ERROR_INVALID_HANDLE)
                return;
            LOG_WARN("PostRead ReadFile failed, client_id={}, err={}", ctx->client_id, err);
            CloseClient(ctx);
        }

        /// @brief 协议层投递出口 → 本后端的分派队列（含背压）。
        ///
        /// 传输层不再知道帧/分片/批量的任何细节：它把读缓冲交给 `IFrameConsumer`，
        /// 后者通过这个适配器把逻辑消息送进派发器。
        struct FrameDispatch final : IMessageDispatch
        {
            FrameDispatch(ServerImplWin *owner, std::shared_ptr<ClientContext> client_ctx)
                : self(owner), ctx(std::move(client_ctx))
            {
            }

            ServerImplWin *self = nullptr;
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
                LOG_ERROR("server frame consumer not installed, closing client_id={}", ctx->client_id);
                return false;
            }
            FrameDispatch dispatch(this, ctx);
            const bool ok = frames_->ConsumeServer(*ctx->frame_state, ctx->client_id, ctx->raw_recv_buf, dispatch);
            if (ok)
            {
                PostRead(ctx);
            }
            return ok;
        }

        /// @brief 为一条连接构建派发 handler/scheduler
        void InitDispatch(const std::shared_ptr<ClientContext> &ctx)
        {
            const auto client_id = ctx->client_id;
            auto callback        = callback_;
            auto self            = shared_from_this();
            ctx->dispatch_handler =
                [callback, client_id, self](const std::vector<uint8_t> &msg) -> ConsumeResult {
                if (!self->running_.load(std::memory_order_acquire))
                {
                    // 服务端已停止：报告"已消费"，避免派发器无限累积。
                    return ConsumeResult::Consumed(static_cast<uint32_t>(msg.size()));
                }
                if (!callback)
                {
                    return ConsumeResult::Consumed(static_cast<uint32_t>(msg.size()));
                }
                auto cb_send = [self](const ClientId id, const std::vector<uint8_t> &buf) -> bool {
                    const auto result = self->SendToClient(id, buf);
                    return result.ok();
                };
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
            // Scheduler 必须回报投递结果（见 ipc_dispatch_queue.h 说明）。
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
        /// @return false 表示队列超限或线程池已停止，调用方应关闭该连接。
        bool DispatchMessage(const std::shared_ptr<ClientContext> &ctx, std::vector<uint8_t> data,
                             const bool batch = false)
        {
            const auto client_id = ctx->client_id;

            if (!ctx->dispatch_handler || !ctx->dispatch_scheduler)
            {
                InitDispatch(ctx);
            }

            const ServerOptions options = CurrentOptions();
            // 同时按条数与字节做背压。
            // 失败时先交出原始消息：上层（core）可能据此回一条 kOverloaded
            // 响应，让对端知道是"过载可重试"而不是"服务端故障"。
            auto original = data;
            if (!ctx->dispatcher->PushBudgeted(std::move(data), ctx->dispatch_handler,
                                               ctx->dispatch_scheduler, options.max_pending_per_client,
                                               options.max_pending_bytes_per_client, batch, &budget_.dispatch,
                                               &ProcessBudget(), ctx->exempt.load(std::memory_order_acquire)))
            {
                LOG_WARN("Per-connection queue full/rejected (limits: {} msgs / {} bytes, pending: {} bytes), "
                         "closing client_id={}",
                         options.max_pending_per_client, options.max_pending_bytes_per_client,
                         ctx->dispatcher->PendingBytes(), client_id);
                if (batch)
                {
                    // 批量帧不回调，直接失败关闭（与 Rust 一致）。
                    return false;
                }
                ClientOverloadCallback overload;
                {
                    std::lock_guard<std::mutex> lock(overload_callback_mutex_);
                    overload = overload_callback_;
                }
                if (overload)
                {
                    OverloadScope overload_scope(static_cast<const void *>(ctx.get()));
                    try
                    {
                        overload(client_id, original);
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
            if (ctx->pending_write_unsent == 0)
                return true;
            // closed 才是"能否继续写"的真凭证；句柄值会被系统复用，
            // 单独判断 pipe != INVALID_HANDLE_VALUE 会有假阳性。
            if (ctx->closed.load(std::memory_order_acquire))
            {
                ctx->writing = false;
                return false;
            }
            if (ctx->pipe == INVALID_HANDLE_VALUE)
            {
                ctx->writing = false;
                return false;
            }
            // 把句柄取到局部变量：检查与 WriteFile 之间不再读 ctx->pipe，
            // 避免在两者之间被 CloseClient 改写。
            const HANDLE pipe = ctx->pipe;
            ctx->writing      = true;
            memset(&ctx->write_ov, 0, sizeof(ctx->write_ov));
            DWORD bytes   = 0;
            const BOOL ok = WriteFile(pipe, ctx->pending_writes.data() + ctx->pending_write_off,
                                      static_cast<DWORD>(ctx->pending_write_unsent),
                                      &bytes, &ctx->write_ov);
            if (ok)
            {
                // 同步完成：手动投递完成包，让 worker 走正常的写完成流程
                // （清空 pending_writes、置 writing=false、可能继续 StartWrite）。
                PostQueuedCompletionStatus(iocp_, bytes,
                                           static_cast<ULONG_PTR>(ctx->client_id), &ctx->write_ov);
                return true;
            }
            if (GetLastError() != ERROR_IO_PENDING)
            {
                ctx->writing = false;
                return false;
            }
            return true;
        }

        void CloseClient(const std::shared_ptr<ClientContext> &ctx)
        {
            LOG_INFO("CloseClient(shared_ptr), client_id={}, connected={}", ctx->client_id,
                     ctx->connected.load(std::memory_order_acquire));
            // 先锁 mutex_ 再锁 write_mutex，与 SendToClient 保持一致顺序，避免死锁。
            // 用 unique_lock 是为了在触发断开回调前显式解锁：回调可能回调进
            // SendToClient（再次加 mutex_），持锁调用会自死锁。
            std::unique_lock<std::shared_mutex> lock(mutex_);
            const auto it = clients_.find(ctx->client_id);
            if (it == clients_.end())
                return;
            const auto closed_id = ctx->client_id;
            clients_.erase(it);
            if (ctx->connected.load(std::memory_order_acquire))
            {
                ctx->connected.store(false, std::memory_order_release);
                connected_count_.fetch_sub(1, std::memory_order_acq_rel);
            }
            else
            {
                idle_listen_count_.fetch_sub(1, std::memory_order_acq_rel);
            }
            {
                // 置 closed 与关句柄都在 write_mutex 内完成，才能与 StartWrite 互斥。
                // 顺序：closed=true → 清空 pending_writes → CancelIoEx → CloseHandle。
                std::lock_guard<std::mutex> write_lock(ctx->write_mutex);
                ctx->closed.store(true, std::memory_order_release);
                ctx->writing = false;
                ReleaseWriteBudget(ctx, ctx->reserved);
                ctx->ClearPending();
                ctx->pending_write_bytes = 0; // 计数同步清零
                if (ctx->pipe != INVALID_HANDLE_VALUE)
                {
                    CancelIoEx(ctx->pipe, &ctx->read_ov);
                    CancelIoEx(ctx->pipe, &ctx->write_ov);
                    DisconnectNamedPipe(ctx->pipe);
                    CloseHandle(ctx->pipe);
                    ctx->pipe = INVALID_HANDLE_VALUE;
                }
            }
            ctx->dispatcher->Close(false);
            lock.unlock();
            idle_listen_count_ = CountIdleListenInstances();
            EnsureListeningInstances();
            NotifyDisconnected(closed_id);
        }

        void CloseClient(const ClientId client_id)
        {
            std::shared_ptr<ClientContext> ctx;
            {
                std::unique_lock<std::shared_mutex> lock(mutex_);
                const auto it = clients_.find(client_id);
                if (it == clients_.end())
                    return;
                ctx = it->second;
                clients_.erase(it);
            }
            if (ctx->connected.load(std::memory_order_acquire))
            {
                ctx->connected.store(false, std::memory_order_release);
                connected_count_.fetch_sub(1, std::memory_order_acq_rel);
            }
            else
            {
                // 同上，归还空闲监听配额。
                idle_listen_count_.fetch_sub(1, std::memory_order_acq_rel);
            }
            {
                std::lock_guard<std::mutex> write_lock(ctx->write_mutex);
                ctx->closed.store(true, std::memory_order_release);
                ctx->writing = false;
                ReleaseWriteBudget(ctx, ctx->reserved);
                ctx->ClearPending();
                ctx->pending_write_bytes = 0; // 计数同步清零
                if (ctx->pipe != INVALID_HANDLE_VALUE)
                {
                    CancelIoEx(ctx->pipe, &ctx->read_ov);
                    CancelIoEx(ctx->pipe, &ctx->write_ov);
                    DisconnectNamedPipe(ctx->pipe);
                    CloseHandle(ctx->pipe);
                    ctx->pipe = INVALID_HANDLE_VALUE;
                }
            }
            ctx->dispatcher->Close(false);
            // 任意一条连接被关闭都会消耗掉一个监听槽位（accept 时占用），
            // 必须立刻补位，否则长时间运行的连接会逐渐耗尽 listen_backlog，
            // 之后的短连接在补位之前会撞 ERROR_PIPE_BUSY。
            idle_listen_count_ = CountIdleListenInstances();
            EnsureListeningInstances();
            NotifyDisconnected(client_id);
        }

        /** @brief 重新统计当前"尚未被连接"的监听实例数（需保证不与 accept 并发统计）。
         * 用"重新计数"而不是"减 1"：CloseClient 与 accept 完成包可能在同一
         * 时刻把同一条实例的状态改来改去，减 1 容易重复扣减或漏扣；重新数一遍
         * 是幂等的。统计在 mutex_ 内完成，accept（WorkerProc）同样在 mutex_ 下
         * 读取 clients_，因此不会看到半更新的状态。
         */
        size_t CountIdleListenInstances() const
        {
            size_t idle = 0;
            std::unique_lock<std::shared_mutex> lock(mutex_);
            for (const auto &[cid, ctx] : clients_)
            {
                if (!ctx->connected.load(std::memory_order_acquire))
                    ++idle;
            }
            return idle;
        }

        /**
         * @brief 查询对端身份
         *
         * @note Windows 没有 uid/gid 概念，保持 0。
         */
        PeerCredentials QueryPeerCredentials(const HANDLE pipe) const
        {
            PeerCredentials creds;
            if (pipe == INVALID_HANDLE_VALUE)
                return creds;
            ULONG pid = 0;
            if (GetNamedPipeClientProcessId(pipe, &pid) != 0)
            {
                creds.valid = true;
                creds.pid   = static_cast<uint32_t>(pid);
            }
            else
            {
                LOG_WARN("GetNamedPipeClientProcessId failed, err={}", GetLastError());
            }
            return creds;
        }

        /// @brief 触发对端身份回调回调在锁外调用。
        void NotifyCredentials(const ClientId client_id, const PeerCredentials &creds)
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
                callback(client_id, creds);
            }
            catch (const std::exception &e)
            {
                LOG_ERROR("Credentials callback threw: client_id={}, error={}", client_id, e.what());
            }
            catch (...)
            {
                LOG_ERROR("Credentials callback threw unknown exception: client_id={}", client_id);
            }
        }

        /// @brief 触发连接建立回调回调在锁外调用。
        void NotifyConnected(const ClientId client_id)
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
                callback(client_id);
            }
            catch (const std::exception &e)
            {
                LOG_ERROR("Connected callback threw: client_id={}, error={}", client_id, e.what());
            }
            catch (...)
            {
                LOG_ERROR("Connected callback threw unknown exception: client_id={}", client_id);
            }
        }

        /// @brief 读取服务端参数快照
        ServerOptions CurrentOptions() const
        {
            std::lock_guard<std::mutex> lock(options_mutex_);
            return options_;
        }

        size_t CurrentMaxConnections() const { return CurrentOptions().max_connections; }
        size_t CurrentReadChunkSize() const
        {
            const auto size = CurrentOptions().read_chunk_size;
            return size == 0 ? kIpcServerReadChunkSize : size;
        }

        /// @brief 触发断开回调回调在锁外调用，允许上层做清理与重新登记。
        void NotifyDisconnected(const ClientId client_id)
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
                callback(client_id);
            }
            catch (const std::exception &e)
            {
                LOG_ERROR("Disconnected callback threw: client_id={}, error={}", client_id, e.what());
            }
            catch (...)
            {
                LOG_ERROR("Disconnected callback threw unknown exception: client_id={}", client_id);
            }
        }

        std::string server_name_;
        std::atomic<bool> running_;
        HANDLE iocp_;
        /// @brief IOCP 工作线程按需模式下会在
        ///        运行期追加；任何读写 `workers_` 的路径都必须持有
        ///        `workers_mutex_`。
        std::vector<std::thread> workers_;
        /// @brief 保护 `workers_`锁序：只在此锁内操作线程表，
        ///        不会在其内取 `mutex_` / `write_mutex` / `options_mutex_`。
        mutable std::mutex workers_mutex_;
        /// @brief 按需扩容参数，Start 后只读。
        WorkerGrowthPlan growth_;
        /// @brief 连接表锁：读多写少，用 shared_mutex。
        mutable std::shared_mutex mutex_;
        std::unordered_map<ClientId, std::shared_ptr<ClientContext>> clients_;
        /// @brief 已建立连接数与 `clients_.size()` 不同：预创建但尚未
        /// 被客户端连上的管道也在 `clients_` 里，不能被算作"已连接"。
        std::atomic<size_t> connected_count_{0};
        /// @brief 当前空闲（尚未被连接）的监听实例数
        ///
        /// 命名管道没有内核 backlog，`WaitNamedPipe` 只在存在空闲实例时成功。
        /// 本计数用来把空闲实例维持在 `listen_backlog` 之上，避免短连接 churn
        /// 把实例池抽干后客户端集体 connect 失败。
        std::atomic<size_t> idle_listen_count_{0};
        ServerRecvDataCallback callback_;
        /// @brief 协议层帧消费器（由门面注入）：平台层只搬字节。
        IFrameConsumer *frames_ = nullptr;
        std::mutex disconnect_callback_mutex_;
        ClientDisconnectedCallback disconnected_callback_;
        std::mutex connected_callback_mutex_;
        ClientConnectedCallback connected_callback_;
        mutable std::mutex options_mutex_;
        ServerOptions options_;
        ServerBudget budget_;
        std::mutex credentials_callback_mutex_;
        ClientCredentialsCallback credentials_callback_;
        /// @brief 背压回调：队列超限时把原始消息交给上层。
        std::mutex overload_callback_mutex_;
        ClientOverloadCallback overload_callback_;
    };

    // 对外工厂在 ipc_platform_win_afunix.cpp：Windows 上需要先探测 AF_UNIX
    // 是否可用，再决定用套接字还是命名管道。这里只导出命名管道实现本身，
    // 供那边的回退路径调用。
    std::unique_ptr<IClientConnectionImpl> CreateClientConnectionImplWin()
    {
        return std::unique_ptr<IClientConnectionImpl>(new ClientConnectionImplWin());
    }

    std::shared_ptr<IServerImpl> CreateServerImplWin()
    {
        return std::shared_ptr<ServerImplWin>(new ServerImplWin());
    }
} // namespace tyke
#endif
