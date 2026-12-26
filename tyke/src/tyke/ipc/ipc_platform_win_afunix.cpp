/**
 * @file ipc_platform_win_afunix.cpp
 * @brief Windows 上的 AF_UNIX（Unix 域套接字）传输实现 + 运行期探测与回退。
 *
 * ## 为什么需要这个文件
 *
 * Windows 10 (1803 / build 17134) 起正式支持 `AF_UNIX`，语义与 Linux 的
 * Unix 域套接字基本一致，但有两个必须处理的差异：
 *
 * 1. **只支持文件系统路径**，没有 Linux 的抽象命名空间。因此套接字地址是
 *    `<临时目录>/tyke_<name>.sock`，并且必须用正斜杠——`sun_path` 里出现
 *    反斜杠会让 `bind()` 返回 `WSAEINVAL`。
 * 2. **文件不会随之消失**：`closesocket()` 之后 `.sock` 文件仍在，若不清理，
 *    下一次 `bind()` 会撞 `WSAEADDRINUSE`。本文件在 `Start()` 前删残留、
 *    `Stop()` 后删自己创建的文件。
 *
 * ## 回退策略
 *
 * 旧系统（Windows 7/8、部分 Server 版本）没有 `AF_UNIX`。`AfUnixAvailable()`
 * 在进程内探测一次并缓存：可用则用 AF_UNIX，否则由
 * `CreateServerImpl()` / `CreateClientConnectionImpl()` 回退到命名管道
 * （`ipc_platform_win.cpp`）。进程环境变量 `TYKE_DISABLE_AFUNIX=1` 可强制回退。
 *
 * ## I/O 模型
 *
 * 与命名管道后端一致：**IOCP + 重叠 I/O**，不使用 `select()`，连接数也不受
 * `FD_SETSIZE` 限制。
 *
 * - 服务端：`AcceptEx` 维持 `listen_backlog` 个并发 accept；每条连接一个
 *   挂起的 `WSARecv` 与至多一个在途 `WSASend`；完成包由按需扩容的 IOCP
 *   worker 处理（worker 数 = `ceil(已建立连接数 / io_worker_threshold)`，
 *   夹到 `[io_worker_min_workers, io_worker_max_workers]`，只增不减）。
 * - 客户端：单连接，`OVERLAPPED` + 事件等待实现超时（与命名管道客户端
 *   相同的形态）：`ConnectEx` 负责带超时的建连，`WSARecv` / `WSASend`
 *   各带一个事件句柄。
 *
 * 客户端用匿名本地地址（`bind` 长度为 `offsetof(sun_path)`）后再 `ConnectEx`：
 * `ConnectEx` 要求套接字已绑定，匿名绑定不会在文件系统留下任何文件。
 *
 * @note 只编译在 Windows 上；Linux 有原生的 epoll 实现。
 */

#ifdef _WIN32

    #ifndef NOMINMAX
        #define NOMINMAX
    #endif
    #ifndef WIN32_LEAN_AND_MEAN
        #define WIN32_LEAN_AND_MEAN
    #endif
    #include <winsock2.h>
    #include <ws2tcpip.h>
    #include <afunix.h>
    #include <windows.h>
    #include <mswsock.h>

    #include <algorithm>
    #include <atomic>
    #include <cstddef>
    #include <cstdlib>
    #include <cstring>
    #include <filesystem>
    #include <memory>
    #include <chrono>
    #include <condition_variable>
    #include <mutex>
    #include <shared_mutex>
    #include <optional>
    #include <string>
    #include <system_error>
    #include <thread>
    #include <unordered_map>
    #include <utility>
    #include <vector>

    // 头文件顺序有硬性要求：
    //   1) ipc_internal_platform.h 定义 IFrameConsumer 等跨层契约的包含关系；
    //   2) ipc_dispatch_queue.h / protocol/frame_pipeline.h 依赖上面的类型；
    //   3) log_def.h 引入 spdlog（内部会 touch <windows.h>），放最后避免宏污染。
    #include "tyke/common/log_def.h"
    #include "tyke/ipc/ipc_internal_platform.h"

    #include "tyke/ipc/ipc_dispatch_queue.h"
    #include "tyke/ipc/ipc_budget.h"
    #include "tyke/common/transport_hook.h"
    #include "tyke/protocol/frame_pipeline.h"
    #include "tyke/common/tyke_utils.h"
    #include "tyke/component/thread_pool.h"
    #include "tyke/common/frame_consumer.h"
    #include "tyke/protocol/frame.h"

namespace tyke
{


    namespace
    {
        /// @brief 每个客户端的唯一 ID 分配器（跨 Stop/Start 单调递增）。
        std::atomic<ClientId> g_next_afunix_client_id{1};

        /// @brief 过载回包写完后保持连接排空的最长时间。
        ///
        /// 写完回包后只 `shutdown(SD_SEND)`：带未读数据直接 `closesocket` 会让
        /// 内核发 RST，把对端收包缓冲里已送达的回包一起丢掉。接收方向保持打开
        /// 并丢弃对端后续写入，直到对端关闭或超过本时限后兜底关闭。
        constexpr std::chrono::milliseconds kLingerCloseTimeout{1000};

        /// @brief 存在 linger 连接时 IOCP worker 的等待上限（毫秒）。
        ///
        /// 兜底关闭依赖 worker 周期性醒来检查 linger 起始时间。
        constexpr DWORD kLingerSweepIntervalMs = 50;

        /// @brief Winsock 的一次性初始化（进程级）。
        struct WinsockInit
        {
            WinsockInit()
            {
                WSADATA data{};
                const int rc = WSAStartup(MAKEWORD(2, 2), &data);
                ok           = (rc == 0);
                if (!ok)
                {
                    LOG_ERROR("WSAStartup failed, rc={}", rc);
                }
            }
            ~WinsockInit()
            {
                if (ok)
                {
                    WSACleanup();
                }
            }
            bool ok = false;
        };

        WinsockInit &EnsureWinsock()
        {
            // 故意泄漏：避免进程退出阶段 WSAStartup/WSACleanup 的析构顺序问题
            // （与 GetGlobalIpcServer 的处理一致）。
            static WinsockInit *init = new WinsockInit();
            return *init;
        }

        /// @brief 套接字文件路径
        ///
        /// `sun_path` 必须是正斜杠：反斜杠会让 bind 返回 WSAEINVAL。
        std::string AfUnixSocketPath(const std::string &server_name)
        {
            std::filesystem::path path = std::filesystem::path(utils::GetTempDir()) /
                                         ("tyke_" + server_name + ".sock");
            std::string text = path.string();
            std::replace(text.begin(), text.end(), '\\', '/');
            return text;
        }

        /// @brief 构造 `sockaddr_un`；路径放不下时返回 false。
        ///
        /// 长度必须用 `offsetof + strlen + 1`，不能直接 `sizeof(sockaddr_un)`：
        /// 后者把 108 字节的整个路径字段都算进去，部分系统会因此返回
        /// WSAEINVAL。
        bool BuildUnixAddr(const std::string &path, sockaddr_un &addr, int &addr_len)
        {
            if (path.size() >= sizeof(addr.sun_path))
            {
                return false;
            }
            addr            = sockaddr_un{};
            addr.sun_family = AF_UNIX;
            std::memcpy(addr.sun_path, path.data(), path.size());
            addr.sun_path[path.size()] = '\0';
            addr_len                   = static_cast<int>(offsetof(sockaddr_un, sun_path) + path.size() + 1);
            return true;
        }

        /// @brief 创建一条 AF_UNIX 流套接字（失败返回 INVALID_SOCKET）。
        SOCKET CreateUnixSocket()
        {
            SOCKET sock = WSASocketW(AF_UNIX, SOCK_STREAM, 0, nullptr, 0, WSA_FLAG_OVERLAPPED);
            if (sock == INVALID_SOCKET)
            {
                LOG_WARN("AF_UNIX socket creation failed, error={}", WSAGetLastError());
            }
            return sock;
        }

        /// @brief 把 AF_UNIX 套接字绑定到匿名本地地址。
        ///
        /// Windows 的 AF_UNIX 没有抽象命名空间，但 `bind` 一个只有
        /// `sun_family` 的地址（长度为 `offsetof(sun_path)`）是合法的匿名绑定：
        /// 不会创建文件，而 `ConnectEx` 要求套接字先绑定。
        bool BindAnonymous(const SOCKET sock)
        {
            sockaddr_un local{};
            local.sun_family = AF_UNIX;
            if (bind(sock, reinterpret_cast<sockaddr *>(&local),
                     static_cast<int>(offsetof(sockaddr_un, sun_path))) != 0)
            {
                LOG_WARN("AF_UNIX anonymous bind failed, error={}", WSAGetLastError());
                return false;
            }
            return true;
        }

        /// @brief 探测当前系统是否支持 AF_UNIX。
        ///
        /// 判定方式是**真的建一次监听**：只创建 socket 不足以说明支持
        /// （部分系统 socket 能建但 bind 失败）。探测文件立即删除。
        bool ProbeAfUnixSupport()
        {
            if (EnsureWinsock().ok == false)
            {
                return false;
            }
            const SOCKET sock = CreateUnixSocket();
            if (sock == INVALID_SOCKET)
            {
                return false;
            }

            const std::string path = AfUnixSocketPath("probe_" + std::to_string(GetCurrentProcessId()));
            std::error_code ec;
            std::filesystem::remove(path, ec);

            sockaddr_un addr{};
            int len = 0;
            bool ok = BuildUnixAddr(path, addr, len) &&
                      bind(sock, reinterpret_cast<sockaddr *>(&addr), len) == 0 &&
                      listen(sock, 1) == 0;

            closesocket(sock);
            std::filesystem::remove(path, ec);
            return ok;
        }

        /// @brief 对端身份：Windows 无 uid/gid，只取 pid。
        PeerCredentials QueryPeerCredentialsAfUnix(const SOCKET sock)
        {
            // SIO_AF_UNIX_GETPEERPID （ws2def.h）；x86/x64 上值固定。
            constexpr DWORD kGetPeerPid = 0x58000100;
            DWORD pid                   = 0;
            DWORD returned              = 0;
            const int rc                = WSAIoctl(sock, kGetPeerPid, nullptr, 0, &pid, sizeof(pid), &returned, nullptr, nullptr);
            if (rc != 0)
            {
                return PeerCredentials{};
            }
            PeerCredentials creds;
            creds.valid = true;
            creds.pid   = static_cast<uint32_t>(pid);
            return creds;
        }

        /// @brief 进程级缓存的 Winsock 扩展函数。
        ///
        /// `AcceptEx` / `ConnectEx` 不是导出符号，必须通过
        /// `WSAIoctl(SIO_GET_EXTENSION_FUNCTION_POINTER)` 按协议提供者取指针。
        /// AF_UNIX 走的是同一个提供者，因此取一次即可全进程复用。
        struct WinSockExtensions
        {
            LPFN_ACCEPTEX accept_ex   = nullptr;
            LPFN_CONNECTEX connect_ex = nullptr;
        };

        const WinSockExtensions &Extensions()
        {
            static const WinSockExtensions extensions = []() -> WinSockExtensions {
                WinSockExtensions ext;
                if (!EnsureWinsock().ok)
                {
                    return ext;
                }
                const SOCKET probe = CreateUnixSocket();
                if (probe == INVALID_SOCKET)
                {
                    return ext;
                }
                DWORD bytes       = 0;
                GUID accept_guid  = WSAID_ACCEPTEX;
                GUID connect_guid = WSAID_CONNECTEX;
                // WSAIoctl 的输出参数是 void*：显式转换为 void*，避免
                // LPFN_ACCEPTEX* -> void* 的多级指针隐式转换告警。
                (void) WSAIoctl(probe, SIO_GET_EXTENSION_FUNCTION_POINTER,
                                &accept_guid, sizeof(accept_guid), static_cast<void *>(&ext.accept_ex),
                                sizeof(ext.accept_ex), &bytes, nullptr, nullptr);
                (void) WSAIoctl(probe, SIO_GET_EXTENSION_FUNCTION_POINTER,
                                &connect_guid, sizeof(connect_guid), static_cast<void *>(&ext.connect_ex),
                                sizeof(ext.connect_ex), &bytes, nullptr, nullptr);
                closesocket(probe);
                if (ext.accept_ex == nullptr || ext.connect_ex == nullptr)
                {
                    LOG_ERROR("failed to load AcceptEx/ConnectEx function pointers");
                }
                return ext;
            }();
            return extensions;
        }

        /// @brief 把等待时长换算成 `WaitForSingleObject` 的超时值。
        DWORD WaitTimeout(const uint32_t timeout_ms)
        {
            return timeout_ms == kIpcInfiniteTimeout ? INFINITE : static_cast<DWORD>(timeout_ms);
        }

        /// @brief 一次重叠 I/O 的等待结果。
        struct OverlappedWait
        {
            /// @brief 操作是否成功完成；false 时看 timeout / error。
            bool completed = false;
            /// @brief 事件等待是否超时（调用方据此区分"对端没说话"与"出错"）。
            bool timed_out = false;
            /// @brief 失败原因（`GetLastError()`）；超时时为 0。
            DWORD error = 0;
        };

        /// @brief 等待一次重叠 I/O，并在返回前**收割**该操作。
        ///
        /// 无论成功、失败还是超时，返回时这条 OVERLAPPED 都必须已被内核释放；
        /// 否则调用方栈上的 OVERLAPPED 可能在返回后被内核写坏。超时路径先
        /// `CancelIoEx` 再 `GetOverlappedResult(..., TRUE)` 等收割。
        ///
        /// @note 关闭语义由调用方负责：`Close()` 会先取消在途 I/O，再等本函数
        ///       返回后才关闭套接字，因此这里可以对仍有效的句柄取结果。
        OverlappedWait WaitOverlapped(const SOCKET sock, OVERLAPPED &ov, const DWORD timeout,
                                      DWORD &bytes)
        {
            OverlappedWait result;
            const DWORD wait = WaitForSingleObject(ov.hEvent, timeout);
            if (wait != WAIT_OBJECT_0)
            {
                result.timed_out = (wait == WAIT_TIMEOUT);
                (void) CancelIoEx(reinterpret_cast<HANDLE>(sock), &ov);
                DWORD discarded = 0;
                (void) GetOverlappedResult(reinterpret_cast<HANDLE>(sock), &ov, &discarded, TRUE);
                if (!result.timed_out)
                {
                    result.error = GetLastError();
                }
                return result;
            }
            bytes = 0;
            if (!GetOverlappedResult(reinterpret_cast<HANDLE>(sock), &ov, &bytes, FALSE))
            {
                result.error = GetLastError();
                return result;
            }
            result.completed = true;
            return result;
        }
    } // namespace

    /**
     * @brief 当前进程能否使用 AF_UNIX 传输。
     *
     * 探测结果在进程内缓存；`TYKE_DISABLE_AFUNIX=1` 可强制回退命名管道
     * （用于规避特定系统上的 AF_UNIX 缺陷）。
     */
    bool AfUnixAvailable()
    {
        static const bool available = []() -> bool {
    #if defined(_MSC_VER)
            // MSVC 的 getenv 会报 C4996，用 _dupenv_s 规避。
            char *disable_raw      = nullptr;
            size_t disable_len     = 0;
            const bool has_disable = _dupenv_s(&disable_raw, &disable_len, "TYKE_DISABLE_AFUNIX") == 0 &&
                                     disable_raw != nullptr && *disable_raw != '\0';
            std::free(disable_raw);
    #else
            const char *disable    = std::getenv("TYKE_DISABLE_AFUNIX");
            const bool has_disable = disable != nullptr && *disable != '\0';
    #endif
            if (has_disable)
            {
                LOG_INFO("AF_UNIX disabled by TYKE_DISABLE_AFUNIX, using named pipes");
                return false;
            }
            const bool ok = ProbeAfUnixSupport();
            if (ok)
            {
                LOG_INFO("AF_UNIX transport available on this Windows build, using unix domain sockets");
            }
            else
            {
                LOG_INFO("AF_UNIX unavailable on this Windows build, falling back to named pipes");
            }
            return ok;
        }();
        return available;
    }

    /**
     * @brief AF_UNIX 客户端连接（OVERLAPPED + 事件等待）。
     *
     * 单连接、单读、单写：`ReadLoop` 与 `Write` 用各自独立的守卫，因此读线程
     * 可以长期阻塞在挂起的 `WSARecv` 上，同时另一个线程正常 `Write`
     * （全双工长连接）。所有 I/O 都是重叠 I/O，没有 `select()`。
     *
     * `Close()` 必须能打断另一线程里挂起的读：`shutdown()` 不会唤醒
     * 重叠 `WSARecv`（实测会一直等到超时），因此这里登记在途的
     * `OVERLAPPED` 指针，关闭时逐个 `CancelIoEx`。
     */
    class ClientConnectionImplWinAFUnix final : public IClientConnectionImpl
    {
    public:
        ClientConnectionImplWinAFUnix()
        {
            read_event_  = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            write_event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        }

        ~ClientConnectionImplWinAFUnix() override
        {
            ClientConnectionImplWinAFUnix::Close();
            if (read_event_ != nullptr)
            {
                CloseHandle(read_event_);
            }
            if (write_event_ != nullptr)
            {
                CloseHandle(write_event_);
            }
        }

        BoolResult Connect(std::string_view server_name, const uint32_t timeout_ms,
                           uint32_t rw_timeout_ms) override
        {
            LOG_INFO("ipc client connecting (AF_UNIX): {}", server_name);
            if (std::string detail; utils::ValidateServerName(server_name, &detail) != utils::ServerNameError::kOk)
            {
                return Status::Err(Error{
                    InternalErrorCode::kConnectFailed,
                    "invalid server name '" + std::string(server_name) + "': " + detail});
            }
            if (!EnsureWinsock().ok)
            {
                return Status::Err(Error{InternalErrorCode::kConnectFailed,
                                         "winsock not initialized"});
            }

            std::lock_guard<std::mutex> lock(sock_mutex_);
            CloseLocked();

            const std::string path = AfUnixSocketPath(std::string(server_name));
            sockaddr_un addr{};
            int addr_len = 0;
            if (!BuildUnixAddr(path, addr, addr_len))
            {
                return Status::Err(Error{InternalErrorCode::kConnectFailed,
                                         "socket path too long: " + path});
            }

            const WinSockExtensions &ext = Extensions();
            if (ext.connect_ex == nullptr)
            {
                return Status::Err(Error{InternalErrorCode::kConnectFailed,
                                         "ConnectEx is not available"});
            }

            const SOCKET sock = CreateUnixSocket();
            if (sock == INVALID_SOCKET)
            {
                return Status::Err(Error{InternalErrorCode::kConnectFailed,
                                         "socket creation failed"});
            }
            if (!BindAnonymous(sock))
            {
                closesocket(sock);
                return Status::Err(Error{InternalErrorCode::kConnectFailed,
                                         "anonymous bind failed"});
            }

            ResetEvent(read_event_);
            OVERLAPPED ov{};
            ov.hEvent   = read_event_;
            DWORD bytes = 0;
            int err     = 0;
            if (!ext.connect_ex(sock, reinterpret_cast<sockaddr *>(&addr), addr_len, nullptr, 0, nullptr, &ov))
            {
                err = WSAGetLastError();
                if (err != WSA_IO_PENDING)
                {
                    closesocket(sock);
                    return Status::Err(Error{
                        InternalErrorCode::kConnectFailed,
                        "connect failed for: " + std::string(server_name) + " (error " + std::to_string(err) + ")"});
                }
                const DWORD wait = WaitForSingleObject(read_event_, static_cast<DWORD>(timeout_ms));
                if (wait != WAIT_OBJECT_0)
                {
                    // 超时：取消并收割这条挂起的连接，再关套接字。
                    (void) CancelIoEx(reinterpret_cast<HANDLE>(sock), &ov);
                    DWORD discarded = 0;
                    (void) GetOverlappedResult(reinterpret_cast<HANDLE>(sock), &ov, &discarded, TRUE);
                    closesocket(sock);
                    return Status::Err(Error{
                        InternalErrorCode::kConnectFailed,
                        "connect timeout for: " + std::string(server_name)});
                }
                if (!GetOverlappedResult(reinterpret_cast<HANDLE>(sock), &ov, &bytes, FALSE))
                {
                    err = static_cast<int>(GetLastError());
                    closesocket(sock);
                    return Status::Err(Error{
                        InternalErrorCode::kConnectFailed,
                        "connect failed for: " + std::string(server_name) + " (error " + std::to_string(err) + ")"});
                }
            }
            // ConnectEx 成功后必须把连接上下文交给套接字，否则后续 send/recv 不可用。
            SOCKET self = sock;
            setsockopt(sock, SOL_SOCKET, SO_UPDATE_CONNECT_CONTEXT, reinterpret_cast<char *>(&self), sizeof(self));

            sock_ = sock;
            closed_.store(false, std::memory_order_release);
            rw_timeout_ms_.store(rw_timeout_ms, std::memory_order_release);
            raw_buf_.clear();
            plain_buf_.clear();
            frame_state_.reset();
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
            {
                return Status::Err("connection busy: concurrent operation detected");
            }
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
                frame.insert(frame.end(), static_cast<const uint8_t *>(data), static_cast<const uint8_t *>(data) + size);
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
                auto frame = frame::FrameParser::BuildFrame(frame::kMsgDataFragment, fragment_payload);
                if (auto result = WriteExact(frame.data(), frame.size(), timeout_ms); !result)
                {
                    return result;
                }
                ptr += chunk_size;
                offset += chunk_size;
                remaining -= chunk_size;
            }
            return Status::Ok();
        }

        BoolResult WriteFrame(const void *data, const size_t size, const uint32_t timeout_ms) override
        {
            bool expected = false;
            if (!in_use_.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
            {
                return Status::Err("connection busy: concurrent operation detected");
            }
            struct ScopedRelease
            {
                std::atomic<bool> &flag;
                ~ScopedRelease() { flag.store(false, std::memory_order_release); }
            } guard{in_use_};
            return WriteExact(static_cast<const uint8_t *>(data), size, timeout_ms);
        }

        ReadLoopResult ReadLoop(const ClientRecvDataCallback &callback, const uint32_t timeout_ms,
                                IFrameConsumer *frames) override
        {
            bool expected = false;
            if (!read_in_use_.compare_exchange_strong(expected, true, std::memory_order_acq_rel))
            {
                return ReadLoopResult::Error("read loop: connection busy (concurrent read detected)");
            }
            struct ScopedRelease
            {
                std::atomic<bool> &flag;
                ~ScopedRelease() { flag.store(false, std::memory_order_release); }
            } guard{read_in_use_};
            const uint32_t effective_timeout = timeout_ms == 0
                                                   ? rw_timeout_ms_.load(std::memory_order_acquire)
                                                   : timeout_ms;
            std::vector<uint8_t> chunk(static_cast<size_t>(kReadChunkSize));
            OVERLAPPED ov{};

            while (true)
            {
                if (closed_.load(std::memory_order_acquire))
                {
                    return ReadLoopResult::ClosedByLocal();
                }

                SOCKET sock = INVALID_SOCKET;
                {
                    std::lock_guard<std::mutex> lock(sock_mutex_);
                    sock = sock_;
                    if (sock == INVALID_SOCKET)
                    {
                        return closed_.load(std::memory_order_acquire)
                                   ? ReadLoopResult::ClosedByLocal()
                                   : ReadLoopResult::PeerClosed();
                    }
                    ResetEvent(read_event_);
                    std::memset(&ov, 0, sizeof(ov));
                    ov.hEvent        = read_event_;
                    pending_read_ov_ = &ov;
                    inflight_io_.fetch_add(1, std::memory_order_acq_rel);
                    WSABUF buf{static_cast<ULONG>(chunk.size()), reinterpret_cast<char *>(chunk.data())};
                    DWORD flags = 0;
                    DWORD bytes = 0;
                    if (WSARecv(sock, &buf, 1, &bytes, &flags, &ov, nullptr) != 0)
                    {
                        const int err = WSAGetLastError();
                        if (err != WSA_IO_PENDING)
                        {
                            pending_read_ov_ = nullptr;
                            inflight_io_.fetch_sub(1, std::memory_order_acq_rel);
                            inflight_cv_.notify_all();
                            if (closed_.load(std::memory_order_acquire))
                            {
                                return ReadLoopResult::ClosedByLocal();
                            }
                            if (err == WSAECONNRESET || err == WSAECONNABORTED)
                            {
                                return ReadLoopResult::PeerClosed();
                            }
                            return ReadLoopResult::Error("recv failed with error " + std::to_string(err));
                        }
                    }
                }

                DWORD bytes               = 0;
                const OverlappedWait wait = WaitOverlapped(sock, ov, WaitTimeout(effective_timeout), bytes);
                {
                    std::lock_guard<std::mutex> lock(sock_mutex_);
                    if (pending_read_ov_ == &ov)
                    {
                        pending_read_ov_ = nullptr;
                    }
                    inflight_io_.fetch_sub(1, std::memory_order_acq_rel);
                    inflight_cv_.notify_all();
                }
                if (!wait.completed)
                {
                    if (closed_.load(std::memory_order_acquire))
                    {
                        return ReadLoopResult::ClosedByLocal();
                    }
                    if (wait.timed_out)
                    {
                        return ReadLoopResult::Timeout(effective_timeout);
                    }
                    if (wait.error == ERROR_OPERATION_ABORTED)
                    {
                        return ReadLoopResult::ClosedByLocal();
                    }
                    if (wait.error == WSAECONNRESET || wait.error == WSAECONNABORTED)
                    {
                        return ReadLoopResult::PeerClosed();
                    }
                    return ReadLoopResult::Error("read failed with error " + std::to_string(wait.error));
                }

                if (closed_.load(std::memory_order_acquire))
                {
                    return ReadLoopResult::ClosedByLocal();
                }
                if (bytes == 0)
                {
                    return ReadLoopResult::PeerClosed();
                }

                raw_buf_.insert(raw_buf_.end(), chunk.begin(), chunk.begin() + bytes);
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
        }

        void Close() override
        {
            LOG_INFO("ipc client closing connection (AF_UNIX)");
            std::unique_lock<std::mutex> lock(sock_mutex_);
            closed_.store(true, std::memory_order_release);
            if (sock_ == INVALID_SOCKET)
            {
                return;
            }
            // 取消在途 I/O，但**不在这里关句柄**：被取消的操作还要由发起它的
            // 读/写线程收割（GetOverlappedResult），句柄必须仍然有效。
            if (pending_read_ov_ != nullptr)
            {
                (void) CancelIoEx(reinterpret_cast<HANDLE>(sock_), pending_read_ov_);
            }
            if (pending_write_ov_ != nullptr)
            {
                (void) CancelIoEx(reinterpret_cast<HANDLE>(sock_), pending_write_ov_);
            }
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            while (inflight_io_.load(std::memory_order_acquire) > 0 &&
                   std::chrono::steady_clock::now() < deadline)
            {
                inflight_cv_.wait_for(lock, std::chrono::milliseconds(5));
            }
            CloseLocked();
        }

        [[nodiscard]] bool IsValid() const override
        {
            std::lock_guard<std::mutex> lock(sock_mutex_);
            return sock_ != INVALID_SOCKET;
        }

    private:
        /// @brief 单次读块大小：与命名管道实现同量级。
        static constexpr int kReadChunkSize = 128 * 1024;

        /// @brief 关闭套接字；调用方必须持有 sock_mutex_。
        ///
        /// 步骤固定：先把 closed_ 置真（读线程据此把取消/失败报成
        /// kClosedByLocal），再取消在途 I/O，最后 shutdown(SD_SEND) + close。
        ///
        /// 只 `shutdown(SD_SEND)`：`SD_BOTH` 会丢弃发送缓冲里尚未送达的字节，
        /// 短连接（连接→写→立即关闭）会把刚写入的消息直接丢掉。
        void CloseLocked()
        {
            closed_.store(true, std::memory_order_release);
            if (sock_ == INVALID_SOCKET)
            {
                return;
            }
            if (pending_read_ov_ != nullptr)
            {
                (void) CancelIoEx(reinterpret_cast<HANDLE>(sock_), pending_read_ov_);
            }
            if (pending_write_ov_ != nullptr)
            {
                (void) CancelIoEx(reinterpret_cast<HANDLE>(sock_), pending_write_ov_);
            }
            shutdown(sock_, SD_SEND);
            // 显式 SO_LINGER：让 closesocket 等待发送缓冲排空（最多 1 秒）。
            // 默认 SO_DONTLINGER 下关闭是异步的，"连接→写→立即 Close"的
            // 短连接会丢掉刚写入的数据。
            linger ln{};
            ln.l_onoff  = 1;
            ln.l_linger = 1;
            (void) setsockopt(sock_, SOL_SOCKET, SO_LINGER, reinterpret_cast<const char *>(&ln), sizeof(ln));
            closesocket(sock_);
            sock_             = INVALID_SOCKET;
            pending_read_ov_  = nullptr;
            pending_write_ov_ = nullptr;
        }

        /// @brief 精确写满 size 字节；用重叠 WSASend + 事件等待实现超时。
        BoolResult WriteExact(const void *data, const size_t size, const uint32_t timeout_ms)
        {
            const auto *ptr                  = static_cast<const uint8_t *>(data);
            size_t remaining                 = size;
            const uint32_t effective_timeout = timeout_ms == 0
                                                   ? rw_timeout_ms_.load(std::memory_order_acquire)
                                                   : timeout_ms;
            while (remaining > 0)
            {
                SOCKET sock = INVALID_SOCKET;
                OVERLAPPED ov{};
                {
                    std::lock_guard<std::mutex> lock(sock_mutex_);
                    sock = sock_;
                    if (sock == INVALID_SOCKET || closed_.load(std::memory_order_acquire))
                    {
                        return Status::Err(Error{InternalErrorCode::kNotConnected,
                                                 "write failed: connection closed"});
                    }
                    ResetEvent(write_event_);
                    ov.hEvent         = write_event_;
                    pending_write_ov_ = &ov;
                    inflight_io_.fetch_add(1, std::memory_order_acq_rel);
                    WSABUF buf{static_cast<ULONG>(std::min<size_t>(remaining, 0x7FFFFFFF)),
                               const_cast<char *>(reinterpret_cast<const char *>(ptr))};
                    DWORD sent = 0;
                    if (WSASend(sock, &buf, 1, &sent, 0, &ov, nullptr) != 0)
                    {
                        const int err = WSAGetLastError();
                        if (err != WSA_IO_PENDING)
                        {
                            pending_write_ov_ = nullptr;
                            inflight_io_.fetch_sub(1, std::memory_order_acq_rel);
                            inflight_cv_.notify_all();
                            return Status::Err(Error{
                                InternalErrorCode::kWriteFailed,
                                "send failed with error " + std::to_string(err)});
                        }
                    }
                }

                DWORD sent                = 0;
                const OverlappedWait wait = WaitOverlapped(sock, ov, WaitTimeout(effective_timeout), sent);
                {
                    std::lock_guard<std::mutex> lock(sock_mutex_);
                    if (pending_write_ov_ == &ov)
                    {
                        pending_write_ov_ = nullptr;
                    }
                    inflight_io_.fetch_sub(1, std::memory_order_acq_rel);
                    inflight_cv_.notify_all();
                }
                if (!wait.completed)
                {
                    if (closed_.load(std::memory_order_acquire))
                    {
                        return Status::Err(Error{InternalErrorCode::kNotConnected,
                                                 "write failed: connection closed"});
                    }
                    if (wait.timed_out)
                    {
                        return Status::Err(Error{InternalErrorCode::kWriteFailed,
                                                 "write timeout"});
                    }
                    return Status::Err(Error{
                        InternalErrorCode::kWriteFailed,
                        "send failed with error " + std::to_string(wait.error)});
                }
                if (sent == 0)
                {
                    return Status::Err(Error{InternalErrorCode::kWriteFailed,
                                             "send wrote zero bytes"});
                }
                ptr += sent;
                remaining -= sent;
            }
            return Status::Ok();
        }

        mutable std::mutex sock_mutex_;
        SOCKET sock_        = INVALID_SOCKET;
        HANDLE read_event_  = nullptr;
        HANDLE write_event_ = nullptr;
        /// @brief 在途的 OVERLAPPED（Close 用来逐条 CancelIoEx），由 sock_mutex_ 保护。
        OVERLAPPED *pending_read_ov_  = nullptr;
        OVERLAPPED *pending_write_ov_ = nullptr;
        /// @brief 已提交、尚未收割的重叠 I/O 数；Close 等它归零后才关句柄。
        std::atomic<int64_t> inflight_io_{0};
        std::condition_variable inflight_cv_;
        std::atomic<uint32_t> rw_timeout_ms_{0};
        std::atomic<bool> closed_{true};
        std::atomic<bool> in_use_{false};
        std::atomic<bool> read_in_use_{false};
        std::vector<uint8_t> raw_buf_;
        std::vector<uint8_t> plain_buf_;
        /// @brief 协议层私有的读循环状态（半帧/分片重组），随连接存活。
        std::unique_ptr<IFrameState> frame_state_;
    };

    /**
     * @brief AF_UNIX 服务端（IOCP + 重叠 I/O）。
     *
     * 结构：
     * - 一个监听套接字，维持 `listen_backlog` 个并发 `AcceptEx`；
     * - 每条连接一个 `ClientContext`：一个挂起的 `WSARecv` 与至多一个在途
     *   `WSASend`；
     * - IOCP worker 按需扩容，语义与命名管道后端完全一致
     *   （`ceil(已建立连接数 / io_worker_threshold)`，只增不减）。
     *
     * 同步完成的说明：AF_UNIX 走 Winsock 重叠 I/O，**立即完成的操作同样会
     * 排队一个完成包**（与文件句柄不同）。因此这里不手动补投完成包，只按
     * `WSA_IO_PENDING` 与"已排队"两种情况统一处理；真实错误（既非 0 也非
     * `WSA_IO_PENDING`）则不会再有完成包，当场处理并回滚计数。
     */
    class ServerImplWinAFUnix final : public IServerImpl,
                                      public std::enable_shared_from_this<ServerImplWinAFUnix>
    {
        /// @brief 一条在途的 accept。
        struct AcceptContext
        {
            OVERLAPPED ov{};
            SOCKET sock = INVALID_SOCKET;
            std::vector<char> addr_buf;
        };

        struct ClientContext
        {
            SOCKET sock  = INVALID_SOCKET;
            ClientId cid = 0;
            OVERLAPPED read_ov{};
            OVERLAPPED write_ov{};
            std::vector<uint8_t> raw_recv_buf;
            std::vector<uint8_t> read_buf;
            std::vector<uint8_t> pending_writes;
            /// @brief pending_writes 中尚未发出的前缀长度
            size_t pending_write_off = 0;
            /// @brief 未发出的待写字节数
            size_t pending_write_unsent = 0;
            std::atomic<bool> writing{false};
            std::atomic<bool> connected{false};
            std::atomic<bool> closed{false};
            /// @brief 过载回包已入队：不再处理后续帧，待写排空后半关闭进入 linger。
            std::atomic<bool> closing{false};
            /// @brief 豁免逃生：该连接不占用跨连接/进程预算（由 SetConnectionExempt 设置）。
            std::atomic<bool> exempt{false};
            /// @brief 该连接已向跨连接/进程写预算保留的字节数（由 write_mutex 保护）。
            size_t reserved = 0;
            /// @brief 已 shutdown(SD_SEND)，正在排空对端写入等待其关闭（由 write_mutex 保护）。
            std::atomic<bool> lingering{false};
            /// @brief linger 起始时刻；由 write_mutex 保护。
            std::chrono::steady_clock::time_point linger_since{};
            std::mutex write_mutex;
            /// @brief 协议层私有的每连接状态（分片重组等）：传输层只持有句柄。
            std::unique_ptr<IFrameState> frame_state;
            std::shared_ptr<PerConnectionDispatcher> dispatcher = std::make_shared<PerConnectionDispatcher>();
            PerConnectionDispatcher::Handler dispatch_handler;
            PerConnectionDispatcher::Scheduler dispatch_scheduler;

            /// @brief 追加待写字节；在途写期间不压缩底层数组。
            void AppendPending(const std::vector<uint8_t> &bytes)
            {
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

            void ClearPending()
            {
                pending_writes.clear();
                pending_write_off    = 0;
                pending_write_unsent = 0;
            }
        };

        /// @brief 按需扩容的解析结果（字段在 Start 内解析一次，之后只读）。
        struct WorkerGrowthPlan
        {
            uint32_t threshold = 0;
            uint32_t cap       = 0;
            uint32_t initial   = 0;
        };

    public:
        ServerImplWinAFUnix() = default;

        ~ServerImplWinAFUnix() override
        {
            // 析构函数隐式 noexcept：Stop() 内部一旦抛出就是 std::terminate，
            // 所以在这里拦住并记日志。
            try
            {
                ServerImplWinAFUnix::Stop();
            }
            catch (const std::exception &e)
            {
                LOG_ERROR("AF_UNIX server stop threw during destruction: {}", e.what());
            }
            catch (...)
            {
                LOG_ERROR("AF_UNIX server stop threw unknown exception during destruction");
            }
        }

        BoolResult Start(std::string_view server_name, ServerRecvDataCallback callback,
                         IFrameConsumer *frames) override
        {
            LOG_INFO("ipc server starting (AF_UNIX) on: {}", server_name);
            if (std::string detail; utils::ValidateServerName(server_name, &detail) != utils::ServerNameError::kOk)
            {
                return Status::Err(InternalErrorCode::kInvalidArgument,
                                   "invalid server name '" + std::string(server_name) + "': " + detail);
            }
            if (running_.load())
            {
                return Status::Err(InternalErrorCode::kAlreadyStarted, "server already running");
            }
            if (!EnsureWinsock().ok)
            {
                return Status::Err("winsock not initialized");
            }
            const WinSockExtensions &ext = Extensions();
            if (ext.accept_ex == nullptr)
            {
                return Status::Err("AcceptEx is not available");
            }

            if (frames == nullptr)
            {
                return Status::Err("frame consumer is required");
            }
            frames_      = frames;
            callback_    = std::move(callback);
            server_name_ = std::string(server_name);
            sock_path_   = AfUnixSocketPath(server_name_);
            // 新的一轮生命周期从干净的计数开始（上一轮若有未收割的操作，
            // 其上下文已在 orphaned_ 里保活）。
            const ServerOptions options = CurrentOptions();
            budget_.dispatch.set_limit(options.max_pending_bytes);
            budget_.write.set_limit(options.max_pending_write_bytes);
            outstanding_io_.store(0, std::memory_order_release);
            lingering_count_.store(0, std::memory_order_release);

            // Windows 的 AF_UNIX 落盘且**不会**随进程退出或 closesocket 自动
            // 删除：残留文件会让 bind 撞 WSAEADDRINUSE。启动前先清掉。
            {
                std::error_code ec;
                std::filesystem::remove(sock_path_, ec);
            }

            const SOCKET listener = CreateUnixSocket();
            if (listener == INVALID_SOCKET)
            {
                return Status::Err(InternalErrorCode::kConnectFailed, "socket creation failed");
            }
            sockaddr_un addr{};
            int addr_len = 0;
            if (!BuildUnixAddr(sock_path_, addr, addr_len) ||
                bind(listener, reinterpret_cast<sockaddr *>(&addr), addr_len) != 0)
            {
                const int err = WSAGetLastError();
                closesocket(listener);
                std::error_code ec;
                std::filesystem::remove(sock_path_, ec);
                return Status::Err(InternalErrorCode::kConnectFailed,
                                   "bind failed for '" + sock_path_ + "' (error " + std::to_string(err) + ")");
            }
            if (listen(listener, static_cast<int>(std::min<size_t>(TargetListenBacklog(), SOMAXCONN))) != 0)
            {
                const int err = WSAGetLastError();
                closesocket(listener);
                std::error_code ec;
                std::filesystem::remove(sock_path_, ec);
                return Status::Err(InternalErrorCode::kConnectFailed,
                                   "listen failed (error " + std::to_string(err) + ")");
            }
            {
                std::lock_guard<std::mutex> lock(listener_mutex_);
                listen_sock_ = listener;
            }

            iocp_ = CreateIoCompletionPort(INVALID_HANDLE_VALUE, nullptr, 0, 0);
            if (iocp_ == nullptr)
            {
                closesocket(listener);
                {
                    std::lock_guard<std::mutex> lock(listener_mutex_);
                    listen_sock_ = INVALID_SOCKET;
                }
                std::error_code ec;
                std::filesystem::remove(sock_path_, ec);
                return Status::Err(InternalErrorCode::kConnectFailed, "CreateIoCompletionPort failed");
            }
            if (CreateIoCompletionPort(reinterpret_cast<HANDLE>(listener), iocp_, 0, 0) == nullptr)
            {
                const DWORD err = GetLastError();
                CloseHandle(iocp_);
                iocp_ = nullptr;
                closesocket(listener);
                {
                    std::lock_guard<std::mutex> lock(listener_mutex_);
                    listen_sock_ = INVALID_SOCKET;
                }
                std::error_code ec;
                std::filesystem::remove(sock_path_, ec);
                return Status::Err("failed to associate listener with IOCP (error " +
                                   std::to_string(err) + ")");
            }

            running_.store(true, std::memory_order_release);
            ResolveWorkerGrowthPlan();
            const uint32_t num_workers = growth_.initial;
            {
                std::lock_guard<std::mutex> lock(workers_mutex_);
                for (uint32_t i = 0; i < num_workers; ++i)
                {
                    workers_.emplace_back(&ServerImplWinAFUnix::WorkerProc, this);
                }
            }
            // 至少投递一个 accept；一个都没有 = 服务端不可连接，必须如实失败，
            // 否则调用方以为 Start 成功、客户端却永远连不上。
            if (!EnsureListenInstances())
            {
                running_.store(false, std::memory_order_release);
                JoinAllWorkersAndWake(1);
                ReapOutstandingCompletions();
                CloseHandle(iocp_);
                iocp_ = nullptr;
                {
                    std::lock_guard<std::mutex> lock(listener_mutex_);
                    if (listen_sock_ != INVALID_SOCKET)
                    {
                        closesocket(listen_sock_);
                        listen_sock_ = INVALID_SOCKET;
                    }
                }
                std::error_code ec;
                std::filesystem::remove(sock_path_, ec);
                return Status::Err("failed to post AcceptEx on '" + sock_path_ + "'");
            }
            LOG_INFO("AF_UNIX server started with {} worker(s), mode=on-demand, cap={}, threshold={}",
                     num_workers, growth_.cap, growth_.threshold);
            return Status::Ok();
        }

        void Stop() override
        {
            if (!running_.exchange(false))
            {
                return;
            }
            LOG_INFO("ipc server stopping (AF_UNIX)");

            // 1. 撤销在途 accept 并关闭监听套接字。
            //    先在 listener_mutex_ 内取下监听句柄，再在 accept_mutex_ 内取消
            //    各自的 OVERLAPPED；锁序固定为 listener_mutex_ → accept_mutex_。
            {
                SOCKET listener = INVALID_SOCKET;
                {
                    std::lock_guard<std::mutex> lock(listener_mutex_);
                    listener = listen_sock_;
                }
                std::lock_guard<std::mutex> accept_lock(accept_mutex_);
                if (listener != INVALID_SOCKET)
                {
                    for (auto &[ov, ctx] : accepts_)
                    {
                        (void) CancelIoEx(reinterpret_cast<HANDLE>(listener), ov);
                    }
                }
            }
            {
                std::lock_guard<std::mutex> lock(listener_mutex_);
                if (listen_sock_ != INVALID_SOCKET)
                {
                    closesocket(listen_sock_);
                    listen_sock_ = INVALID_SOCKET;
                }
            }

            // 2. 取消并关闭全部客户端连接（服务端停止：排队任务整体丢弃）。
            std::vector<ClientId> closed_ids;
            {
                std::lock_guard<std::shared_mutex> lock(mutex_);
                for (auto &[cid, ctx] : clients_)
                {
                    closed_ids.push_back(cid);
                    TeardownLocked(ctx, true);
                }
                clients_.clear();
            }
            connected_count_.store(0, std::memory_order_release);

            // 3. 唤醒并 join worker（此后不会再有线程消费完成包）。
            JoinAllWorkersAndWake(1);

            // 4. 收割被取消操作的完成包。OVERLAPPED 必须活到内核不再引用它
            //    为止；worker 已退出，这里自己排空，而不是把内存直接释放。
            ReapOutstandingCompletions();
            // 排空在预算内完成才释放这些上下文；超时未完成说明内核仍可能
            // 引用其中的 OVERLAPPED，此时把上下文移入 orphaned_ 而非释放，
            // 避免内核写到已释放内存。孤儿上下文随服务端对象一起消亡。
            if (outstanding_io_.load(std::memory_order_acquire) == 0)
            {
                {
                    std::lock_guard<std::mutex> lock(io_map_mutex_);
                    pending_io_.clear();
                }
                {
                    std::lock_guard<std::mutex> accept_lock(accept_mutex_);
                    for (auto &[ov, ctx] : accepts_)
                    {
                        if (ctx->sock != INVALID_SOCKET)
                        {
                            closesocket(ctx->sock);
                        }
                    }
                    accepts_.clear();
                }
            }
            else
            {
                LOG_WARN("AF_UNIX server stop: {} I/O operation(s) still pending after reap budget; "
                         "keeping their contexts alive so the kernel never writes into freed memory",
                         outstanding_io_.load(std::memory_order_acquire));
                {
                    std::lock_guard<std::mutex> lock(io_map_mutex_);
                    for (auto &[ov, ctx] : pending_io_)
                    {
                        orphaned_.push_back(std::move(ctx));
                    }
                    pending_io_.clear();
                }
                {
                    std::lock_guard<std::mutex> accept_lock(accept_mutex_);
                    for (auto &[ov, ctx] : accepts_)
                    {
                        if (ctx->sock != INVALID_SOCKET)
                        {
                            closesocket(ctx->sock);
                        }
                        orphaned_accepts_.push_back(std::move(ctx));
                    }
                    accepts_.clear();
                }
                outstanding_io_.store(0, std::memory_order_release);
            }

            // 5. 关闭监听后删掉自己创建的 .sock 文件，否则下一次 Start 会撞
            //    WSAEADDRINUSE（Windows 不会自动清理）。
            {
                std::error_code ec;
                std::filesystem::remove(sock_path_, ec);
            }

            if (iocp_ != nullptr)
            {
                CloseHandle(iocp_);
                iocp_ = nullptr;
            }

            // 锁外触发断开回调：上层可能回调进 SendToClient，持锁会自死锁。
            for (const auto cid : closed_ids)
            {
                NotifyDisconnected(cid);
            }
        }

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
                {
                    return false;
                }
                ctx = it->second;
            }
            ctx->exempt.store(exempt, std::memory_order_release);
            return true;
        }

        [[nodiscard]] ServerBudgetSnapshot GetBudgetSnapshot() const override
        {
            return budget_.snapshot();
        }

        void SetDisconnectedCallback(ClientDisconnectedCallback callback) override
        {
            std::lock_guard<std::mutex> lock(disconnected_mutex_);
            disconnected_callback_ = std::move(callback);
        }

        void SetConnectedCallback(ClientConnectedCallback callback) override
        {
            std::lock_guard<std::mutex> lock(connected_mutex_);
            connected_callback_ = std::move(callback);
        }

        void SetCredentialsCallback(ClientCredentialsCallback callback) override
        {
            std::lock_guard<std::mutex> lock(credentials_mutex_);
            credentials_callback_ = std::move(callback);
        }

        void SetOverloadCallback(ClientOverloadCallback callback) override
        {
            std::lock_guard<std::mutex> lock(overload_mutex_);
            overload_callback_ = std::move(callback);
        }

        [[nodiscard]] uint32_t GetIoWorkerCount() const override
        {
            std::lock_guard<std::mutex> lock(workers_mutex_);
            return static_cast<uint32_t>(workers_.size());
        }

        [[nodiscard]] size_t GetConnectedClientCount() const override
        {
            return connected_count_.load(std::memory_order_acquire);
        }

        [[nodiscard]] bool IsRunning() const override
        {
            return running_.load(std::memory_order_acquire);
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
                {
                    return Status::Err(Error{InternalErrorCode::kNotFound,
                                             "client not found: " + std::to_string(id)});
                }
                ctx = it->second;
            }

            // 组帧（大消息自动分片），整段在 write_mutex 临界区内入队，
            // 保证同一连接的帧不会与其他线程交错。
            std::vector<uint8_t> frames;
            if (data.size() <= frame::kFragmentChunkSize)
            {
                frames = frame::FrameParser::BuildFrame(frame::kMsgData, data);
            }
            else
            {
                size_t offset    = 0;
                size_t remaining = data.size();
                while (remaining > 0)
                {
                    const size_t chunk_size = std::min(remaining, static_cast<size_t>(frame::kFragmentChunkSize));
                    std::vector<uint8_t> fragment_payload;
                    frame::FrameParser::EncodeLe32(static_cast<uint32_t>(data.size()), fragment_payload);
                    frame::FrameParser::EncodeLe32(static_cast<uint32_t>(offset), fragment_payload);
                    fragment_payload.insert(fragment_payload.end(),
                                            data.begin() + static_cast<std::ptrdiff_t>(offset),
                                            data.begin() + static_cast<std::ptrdiff_t>(offset + chunk_size));
                    auto frame = frame::FrameParser::BuildFrame(frame::kMsgDataFragment, fragment_payload);
                    frames.insert(frames.end(), frame.begin(), frame.end());
                    offset += chunk_size;
                    remaining -= chunk_size;
                }
            }

            const ServerOptions options = CurrentOptions();
            bool close_slow_client      = false;
            bool start_write_failed     = false;
            BoolResult budget_error;
            {
                std::lock_guard<std::mutex> write_lock(ctx->write_mutex);
                if (ctx->closed.load(std::memory_order_acquire) ||
                    ctx->closing.load(std::memory_order_acquire))
                {
                    return Status::Err(Error{InternalErrorCode::kPeerClosed,
                                             "client already closed: " + std::to_string(id)});
                }
                const size_t cap     = options.max_pending_write_bytes_per_client;
                const size_t pending = ctx->pending_write_unsent;
                if (cap != 0 && pending + frames.size() > cap)
                {
                    LOG_WARN("Write queue full, dropping slow client: client_id={}, pending={}, incoming={}, limit={}",
                             id, pending, frames.size(), cap);
                    close_slow_client = true;
                }
                else
                {
                    const bool exempt     = ctx->exempt.load(std::memory_order_acquire);
                    const bool is_overload_reply = g_overload_target == static_cast<const void *>(ctx.get());
                    if (!exempt && !is_overload_reply)
                    {
                        const size_t total = frames.size();
                        if (!budget_.write.try_reserve(total))
                        {
                            budget_error = Status::Err(Error{InternalErrorCode::kOverloaded,
                                                             "server write budget exhausted: " + std::to_string(id)});
                        }
                        else if (!ProcessBudget().try_reserve(total))
                        {
                            budget_.write.release(total);
                            budget_error = Status::Err(Error{InternalErrorCode::kOverloaded,
                                                             "process write budget exhausted: " + std::to_string(id)});
                        }
                        else
                        {
                            ctx->reserved += total;
                        }
                    }
                    if (budget_error.ok())
                    {
                        ctx->AppendPending(frames);
                        if (!ctx->writing.load(std::memory_order_acquire))
                        {
                            if (!StartWrite(ctx))
                            {
                                start_write_failed = true;
                            }
                        }
                        // 过载回调里发出的回包：入队后进入 closing，不再读后续帧，
                        // 写完由 HandleWriteCompletion 半关闭进入 linger。
                        if (!start_write_failed && is_overload_reply)
                        {
                            ctx->closing.store(true, std::memory_order_release);
                        }
                    }
                }
            }

            if (!budget_error.ok())
            {
                // 跨连接/进程写预算拒绝：只回过载错误，不关连接。
                return budget_error;
            }
            if (close_slow_client)
            {
                // 关连接需要取 mutex_，必须在 write_mutex 之外做
                // （锁序：mutex_ → write_mutex）。
                CloseClient(id);
                return Status::Err(Error{InternalErrorCode::kOverloaded,
                                         "write queue full: " + std::to_string(id)});
            }
            if (start_write_failed)
            {
                CloseClient(id);
                return Status::Err(Error{InternalErrorCode::kWriteFailed,
                                         "SendToClient: StartWrite failed"});
            }
            return Status::Ok();
        }

    private:
        ServerOptions CurrentOptions() const
        {
            std::lock_guard<std::mutex> lock(options_mutex_);
            return options_;
        }

        size_t CurrentReadChunkSize() const
        {
            const auto size = CurrentOptions().read_chunk_size;
            return size == 0 ? kIpcServerReadChunkSize : size;
        }

        size_t TargetListenBacklog() const
        {
            const auto value = CurrentOptions().listen_backlog;
            return value == 0 ? kIpcDefaultListenBacklog : value;
        }

        /// @brief 解析按需扩容参数（归一化规则与命名管道/Linux 后端一致）。
        void ResolveWorkerGrowthPlan()
        {
            growth_                     = WorkerGrowthPlan{};
            const ServerOptions options = CurrentOptions();

            unsigned hw = std::thread::hardware_concurrency();
            if (hw == 0)
            {
                hw = 2;
            }

            uint32_t cap = std::min<unsigned>(hw, kIpcMaxIoThreads);
            if (options.io_worker_max_workers != 0)
            {
                cap = options.io_worker_max_workers;
            }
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
         * @brief 按已建立连接数补建 worker
         *
         * 目标数量 = `clamp(ceil(已建立连接数 / threshold), initial, cap)`，
         * 只增不减。与命名管道后端同一套规则：`threshold` 决定"需要几个
         * worker"，不是连接上限。
         */
        void MaybeGrowWorkers()
        {
            const size_t connected = connected_count_.load(std::memory_order_acquire);
            if (connected == 0)
            {
                return;
            }
            const uint64_t need = (static_cast<uint64_t>(connected) + growth_.threshold - 1) /
                                  growth_.threshold;
            const uint32_t target = std::min<uint32_t>(
                growth_.cap,
                static_cast<uint32_t>(std::min<uint64_t>(need, growth_.cap)));
            if (target <= growth_.initial)
            {
                return;
            }

            std::lock_guard<std::mutex> lock(workers_mutex_);
            if (!running_.load(std::memory_order_acquire))
            {
                return;
            }
            while (workers_.size() < target)
            {
                try
                {
                    workers_.emplace_back(&ServerImplWinAFUnix::WorkerProc, this);
                }
                catch (const std::system_error &e)
                {
                    LOG_ERROR("failed to create on-demand iocp worker: {}, connected={}, current={}",
                              e.what(), connected, workers_.size());
                    break;
                }
                // 新线程启动后会阻塞在 GetQueuedCompletionStatus。
                // 旧 worker 可能已经取走了唯一一条待处理完成包，投递一个
                // key==0 的唤醒包让新线程立即进入分发（运行期被忽略）。
                if (iocp_ != nullptr)
                {
                    (void) PostQueuedCompletionStatus(iocp_, 0, 0, nullptr);
                }
                LOG_INFO("on-demand iocp worker created: count={}, connected={}, threshold={}",
                         workers_.size(), connected, growth_.threshold);
            }
        }

        /// @brief 唤醒并 join 全部 worker（调用前必须已把 running_ 置为 false）。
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
                    (void) PostQueuedCompletionStatus(iocp_, 0, 0, nullptr);
                }
            }
            for (auto &w : workers_)
            {
                if (w.joinable())
                {
                    w.join();
                }
            }
            std::lock_guard<std::mutex> lock(workers_mutex_);
            workers_.clear();
        }

        /// @brief 排空剩余完成包，直到计数归零或超时。
        ///
        /// 只做计数，不再处理数据：此时连接表已清空、服务端已停止。
        void ReapOutstandingCompletions()
        {
            if (iocp_ == nullptr)
            {
                return;
            }
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
            while (outstanding_io_.load(std::memory_order_acquire) > 0 &&
                   std::chrono::steady_clock::now() < deadline)
            {
                DWORD bytes    = 0;
                ULONG_PTR key  = 0;
                OVERLAPPED *ov = nullptr;
                const BOOL ok  = GetQueuedCompletionStatus(iocp_, &bytes, &key, &ov, 100);
                if (!ok && ov == nullptr)
                {
                    continue;
                }
                if (ov != nullptr)
                {
                    outstanding_io_.fetch_sub(1, std::memory_order_acq_rel);
                }
            }
        }

        /// @brief IOCP worker 主循环。
        void WorkerProc()
        {
            while (running_.load(std::memory_order_acquire))
            {
                DWORD bytes    = 0;
                ULONG_PTR key  = 0;
                OVERLAPPED *ov = nullptr;
                // 有 linger 连接或待唤醒的派发队列时用有限等待驱动超时兜底；空闲时保持 INFINITE。
                const DWORD wait_ms = (lingering_count_.load(std::memory_order_acquire) > 0 ||
                                       TransportHasDeferredDispatch())
                                          ? kLingerSweepIntervalMs
                                          : INFINITE;
                const BOOL ok       = GetQueuedCompletionStatus(iocp_, &bytes, &key, &ov, wait_ms);
                if (ov == nullptr)
                {
                    if (!running_.load(std::memory_order_acquire))
                    {
                        break;
                    }
                    if (!ok && GetLastError() == WAIT_TIMEOUT)
                    {
                        SweepLingering();
                        TransportWakeDeferredDispatch();
                    }
                    // key == 0 且 ov == nullptr 的运行期 spurious / 超时唤醒
                    continue;
                }
                outstanding_io_.fetch_sub(1, std::memory_order_acq_rel);
                if (key == 0)
                {
                    HandleAcceptCompletion(ok, bytes, ov);
                    continue;
                }

                const auto client_id = static_cast<ClientId>(key);
                std::shared_ptr<ClientContext> ctx;
                {
                    // 先从在途表摘下这条操作：它持有 ctx 的 shared_ptr，保证
                    // 完成包被处理之前 ctx 不会被释放（内核在完成包入队前仍
                    // 引用 ctx 内的 OVERLAPPED）。连接拆除后这里可能已经查不到
                    // ctx（表已清空），但 OVERLAPPED 仍必须被收割。
                    std::lock_guard<std::mutex> lock(io_map_mutex_);
                    const auto pending = pending_io_.find(ov);
                    if (pending != pending_io_.end())
                    {
                        ctx = std::move(pending->second);
                        pending_io_.erase(pending);
                    }
                }
                if (!ctx)
                {
                    std::shared_lock<std::shared_mutex> lock(mutex_);
                    const auto it = clients_.find(client_id);
                    if (it == clients_.end())
                    {
                        continue;
                    }
                    ctx = it->second;
                }

                if (!ok)
                {
                    const DWORD err = GetLastError();
                    if (err == ERROR_OPERATION_ABORTED)
                    {
                        continue; // Stop / 拆除取消的 I/O
                    }
                    LOG_WARN("AF_UNIX completion error: client_id={}, err={}", client_id, err);
                    CloseClient(ctx);
                    continue;
                }

                if (ctx->closed.load(std::memory_order_acquire))
                {
                    // 连接已拆除：完成包只用于收割，不再处理数据。
                    continue;
                }

                if (ov == &ctx->read_ov)
                {
                    HandleReadCompletion(ctx, bytes);
                }
                else if (ov == &ctx->write_ov)
                {
                    HandleWriteCompletion(ctx, bytes);
                }
            }
        }

        /// @brief accept 完成：接管套接字、判定连接上限、登记并开始读。
        void HandleAcceptCompletion(const BOOL ok, const DWORD /*bytes*/, OVERLAPPED *ov)
        {
            std::shared_ptr<AcceptContext> accept;
            SOCKET listener = INVALID_SOCKET;
            {
                std::lock_guard<std::mutex> lock(accept_mutex_);
                const auto it = accepts_.find(ov);
                if (it == accepts_.end())
                {
                    return;
                }
                accept = it->second;
                accepts_.erase(it);
            }
            {
                std::lock_guard<std::mutex> lock(listener_mutex_);
                listener = listen_sock_;
            }

            if (!ok || !running_.load(std::memory_order_acquire))
            {
                if (!ok && running_.load(std::memory_order_acquire))
                {
                    LOG_WARN("AcceptEx completion failed, err={}", GetLastError());
                }
                if (accept->sock != INVALID_SOCKET)
                {
                    closesocket(accept->sock);
                }
                // 无论成败，这次 accept 已结束：补齐并发 accept 的数量，
                // 否则连续失败会让空闲 accept 逐渐减少到零。
                EnsureListenInstances();
                return;
            }

            // 把监听上下文交给新套接字，后续 send/recv 才能正常工作。
            if (listener != INVALID_SOCKET)
            {
                (void) setsockopt(accept->sock, SOL_SOCKET, SO_UPDATE_ACCEPT_CONTEXT,
                                  reinterpret_cast<char *>(&listener), sizeof(listener));
            }

            const size_t limit = CurrentOptions().max_connections;
            if (limit != 0 && connected_count_.load(std::memory_order_acquire) >= limit)
            {
                LOG_WARN("Connection limit {} reached, rejecting new connection", limit);
                closesocket(accept->sock);
                EnsureListenInstances();
                return;
            }

            auto ctx  = std::make_shared<ClientContext>();
            ctx->sock = accept->sock;
            ctx->cid  = g_next_afunix_client_id.fetch_add(1, std::memory_order_relaxed);
            ctx->read_buf.resize(CurrentReadChunkSize());
            ctx->frame_state = frames_->NewConnection();
            InitDispatch(ctx);

            const auto cid = ctx->cid;
            if (CreateIoCompletionPort(reinterpret_cast<HANDLE>(ctx->sock), iocp_,
                                       static_cast<ULONG_PTR>(cid), 0) == nullptr)
            {
                LOG_WARN("failed to associate accepted socket with IOCP, err={}", GetLastError());
                closesocket(ctx->sock);
                EnsureListenInstances();
                return;
            }

            {
                std::lock_guard<std::shared_mutex> lock(mutex_);
                clients_[cid] = ctx;
            }
            ctx->connected.store(true, std::memory_order_release);
            connected_count_.fetch_add(1, std::memory_order_acq_rel);
            LOG_INFO("Client connected, client_id={}", cid);

            // 先补一个 accept，再处理连接：短连接 churn 下不能让 accept
            // 供给落后于消耗。
            EnsureListenInstances();

            NotifyCredentials(cid, QueryPeerCredentialsAfUnix(ctx->sock));
            NotifyConnected(cid);
            MaybeGrowWorkers();
            PostRead(ctx);
        }

        /// @brief 读完成：处理完整帧并重新挂起下一次读。
        void HandleReadCompletion(const std::shared_ptr<ClientContext> &ctx, const DWORD bytes)
        {
            if (ctx->lingering.load(std::memory_order_acquire))
            {
                // 已半关闭（回包与 FIN 已送达）：对端后续写入直接丢弃，等对端关闭。
                if (bytes == 0)
                {
                    LOG_INFO("Lingering client closed by peer, client_id={}", ctx->cid);
                    CloseClient(ctx);
                    return;
                }
                ctx->raw_recv_buf.clear();
                PostRead(ctx);
                return;
            }
            if (bytes == 0)
            {
                LOG_INFO("Read completion with 0 bytes (client disconnected), client_id={}", ctx->cid);
                CloseClient(ctx);
                return;
            }
            if (ctx->closing.load(std::memory_order_acquire))
            {
                // 过载回包已入队、等待写排空：丢弃后续字节，不读新帧。
                ctx->raw_recv_buf.clear();
                return;
            }
            ctx->raw_recv_buf.insert(ctx->raw_recv_buf.end(), ctx->read_buf.begin(),
                                     ctx->read_buf.begin() + bytes);
            if (!ProcessFrames(ctx))
            {
                if (ctx->closing.load(std::memory_order_acquire))
                {
                    // 过载回包已入队（不再挂读）：等待写完成进入半关闭。
                    return;
                }
                LOG_WARN("ProcessFrames failed, closing client, client_id={}", ctx->cid);
                CloseClient(ctx);
            }
        }

        /// @brief 归还 `n` 字节写预算（不超过该连接已保留的额度）；调用方持有 ctx->write_mutex。
        void ReleaseWriteBudget(const std::shared_ptr<ClientContext> &ctx, const size_t n)
        {
            const size_t released = std::min(n, ctx->reserved);
            if (released == 0)
            {
                return;
            }
            ctx->reserved -= released;
            budget_.write.release(released);
            ProcessBudget().release(released);
        }

        /// @brief 写完成：推进游标，有待写字节就继续发。
        void HandleWriteCompletion(const std::shared_ptr<ClientContext> &ctx, const DWORD bytes)
        {
            bool should_close  = false;
            bool should_linger = false;
            {
                std::lock_guard<std::mutex> lock(ctx->write_mutex);
                if (bytes <= ctx->pending_write_off + ctx->pending_write_unsent)
                {
                    ctx->pending_write_off += bytes;
                    ctx->pending_write_unsent = ctx->pending_write_unsent > bytes
                                                    ? ctx->pending_write_unsent - bytes
                                                    : 0;
                    ReleaseWriteBudget(ctx, static_cast<size_t>(bytes));
                    if (ctx->pending_write_unsent == 0)
                    {
                        ReleaseWriteBudget(ctx, ctx->reserved);
                        ctx->ClearPending();
                    }
                }
                else
                {
                    ReleaseWriteBudget(ctx, ctx->reserved);
                    ctx->ClearPending();
                }
                ctx->writing.store(false, std::memory_order_release);
                if (ctx->pending_write_unsent > 0 && !ctx->closed.load(std::memory_order_acquire))
                {
                    if (!StartWrite(ctx))
                    {
                        should_close = true;
                    }
                }
                else if (ctx->pending_write_unsent == 0 && !ctx->closed.load(std::memory_order_acquire) &&
                         ctx->closing.load(std::memory_order_acquire))
                {
                    should_linger = true;
                }
            }
            if (should_close)
            {
                LOG_WARN("StartWrite failed after write completion, closing client, client_id={}", ctx->cid);
                CloseClient(ctx);
                return;
            }
            if (should_linger && !BeginLinger(ctx))
            {
                CloseClient(ctx);
            }
        }

        /// @brief 过载回包已全部写完：半关闭发送方向并排空对端写入。
        ///
        /// 只 `shutdown(SD_SEND)`，发送缓冲里已排队的回包会先送达并带出 FIN；
        /// 接收方向保持打开并丢弃对端后续写入，直到对端关闭或超时兜底。
        /// 返回 false 表示调用方应直接关闭连接。
        bool BeginLinger(const std::shared_ptr<ClientContext> &ctx)
        {
            if (!running_.load(std::memory_order_acquire))
            {
                return false;
            }
            {
                std::lock_guard<std::mutex> lock(ctx->write_mutex);
                if (ctx->closed.load(std::memory_order_acquire))
                {
                    return false;
                }
                if (ctx->lingering.load(std::memory_order_acquire))
                {
                    return true;
                }
                ctx->linger_since = std::chrono::steady_clock::now();
                ctx->lingering.store(true, std::memory_order_release);
                lingering_count_.fetch_add(1, std::memory_order_acq_rel);
                if (ctx->sock != INVALID_SOCKET)
                {
                    shutdown(ctx->sock, SD_SEND);
                }
            }
            PostRead(ctx);
            return true;
        }

        /// @brief 关闭超过 linger 时限仍未对端关闭的连接（兜底）。
        void SweepLingering()
        {
            if (lingering_count_.load(std::memory_order_acquire) == 0)
            {
                return;
            }
            std::vector<std::shared_ptr<ClientContext>> candidates;
            {
                std::shared_lock<std::shared_mutex> lock(mutex_);
                for (const auto &[cid, ctx] : clients_)
                {
                    if (ctx->lingering.load(std::memory_order_acquire))
                    {
                        candidates.push_back(ctx);
                    }
                }
            }
            const auto now = std::chrono::steady_clock::now();
            for (auto &ctx : candidates)
            {
                bool expired = false;
                {
                    std::lock_guard<std::mutex> lock(ctx->write_mutex);
                    expired = ctx->lingering.load(std::memory_order_acquire) &&
                              now - ctx->linger_since > kLingerCloseTimeout;
                }
                if (expired)
                {
                    LOG_INFO("Lingering client timed out, closing, client_id={}", ctx->cid);
                    CloseClient(ctx);
                }
            }
        }

        /// @brief 登记一条在途读写操作（必须在投递 I/O **之前**调用）。
        void RegisterPendingIo(OVERLAPPED *ov, const std::shared_ptr<ClientContext> &ctx)
        {
            std::lock_guard<std::mutex> lock(io_map_mutex_);
            pending_io_[ov] = ctx;
            outstanding_io_.fetch_add(1, std::memory_order_acq_rel);
        }

        /// @brief 投递立即失败时撤销登记。
        void UnregisterPendingIo(OVERLAPPED *ov)
        {
            std::lock_guard<std::mutex> lock(io_map_mutex_);
            if (pending_io_.erase(ov) > 0)
            {
                outstanding_io_.fetch_sub(1, std::memory_order_acq_rel);
            }
        }

        /// @brief 重新挂起一次读。调用方持有 ctx 的 shared_ptr。
        ///
        /// 套接字与 `closed` 都在 `write_mutex` 内读取：`TeardownLocked` 在同一
        /// 把锁内把 `closed` 置真并关闭套接字，因此这里要么看到"仍有效"并
        /// 成功挂起，要么在锁后看到已关闭并直接返回，不会对已关闭的句柄
        /// 发起 I/O。
        void PostRead(const std::shared_ptr<ClientContext> &ctx)
        {
            if (!running_.load(std::memory_order_acquire))
            {
                return;
            }
            {
                std::lock_guard<std::mutex> write_lock(ctx->write_mutex);
                if (ctx->closed.load(std::memory_order_acquire) || ctx->sock == INVALID_SOCKET)
                {
                    return;
                }
                std::memset(&ctx->read_ov, 0, sizeof(ctx->read_ov));
                if (ctx->read_buf.empty())
                {
                    ctx->read_buf.resize(CurrentReadChunkSize());
                }
                WSABUF buf{static_cast<ULONG>(ctx->read_buf.size()),
                           reinterpret_cast<char *>(ctx->read_buf.data())};
                DWORD flags = 0;
                DWORD bytes = 0;
                RegisterPendingIo(&ctx->read_ov, ctx);
                const int rc = WSARecv(ctx->sock, &buf, 1, &bytes, &flags, &ctx->read_ov, nullptr);
                if (rc == 0)
                {
                    // 已完成，但 Winsock 仍会为该操作排队一个完成包，
                    // 由 worker 统一处理（不重复投递）。
                    return;
                }
                const int err = WSAGetLastError();
                if (err == WSA_IO_PENDING)
                {
                    return;
                }
                UnregisterPendingIo(&ctx->read_ov);
                if (err != WSAECONNRESET && err != WSAECONNABORTED)
                {
                    LOG_WARN("WSARecv failed, client_id={}, err={}", ctx->cid, err);
                }
                // 对端已消失，但缓冲区里已完整收到的帧必须交付
                // （短连接：客户端写完就断，服务端常拿到 WSAECONNRESET）。
                // repost=false：这里不能再挂起读——失败会再次进入本分支，
                // 形成 ProcessFrames → PostRead → 失败 → ProcessFrames 的
                // 无限递归（栈溢出）。这段处理也必须在 write_mutex 之外：
                // 派发器会同步调用用户回调，回调里的 send 可能重入
                // SendToClient，而 CloseClient 也需要取 write_mutex。
            }
            {
                std::lock_guard<std::mutex> write_lock(ctx->write_mutex);
                if (ctx->lingering.load(std::memory_order_acquire) ||
                    ctx->closing.load(std::memory_order_acquire))
                {
                    // 半关闭/等待写排空期间读失败：直接收尾，不再派发。
                    CloseClient(ctx);
                    return;
                }
            }
            (void) ProcessFrames(ctx, false);
            CloseClient(ctx);
        }

        /// @brief 开始一次写；调用方持有 ctx->write_mutex。
        bool StartWrite(const std::shared_ptr<ClientContext> &ctx)
        {
            if (ctx->pending_write_unsent == 0)
            {
                return true;
            }
            if (ctx->closed.load(std::memory_order_acquire) || ctx->sock == INVALID_SOCKET)
            {
                ctx->writing.store(false, std::memory_order_release);
                return false;
            }
            std::memset(&ctx->write_ov, 0, sizeof(ctx->write_ov));
            WSABUF buf{static_cast<ULONG>(std::min<size_t>(ctx->pending_write_unsent, 0x7FFFFFFF)),
                       reinterpret_cast<char *>(ctx->pending_writes.data() + ctx->pending_write_off)};
            DWORD bytes = 0;
            ctx->writing.store(true, std::memory_order_release);
            RegisterPendingIo(&ctx->write_ov, ctx);
            const int rc = WSASend(ctx->sock, &buf, 1, &bytes, 0, &ctx->write_ov, nullptr);
            if (rc == 0)
            {
                return true; // 完成包仍会排队
            }
            const int err = WSAGetLastError();
            if (err == WSA_IO_PENDING)
            {
                return true;
            }
            UnregisterPendingIo(&ctx->write_ov);
            ctx->writing.store(false, std::memory_order_release);
            LOG_WARN("WSASend failed, client_id={}, err={}", ctx->cid, err);
            return false;
        }

        /// @brief 把空闲 accept 补到 `listen_backlog` 个。
        ///
        /// 用"补差"而不是"补一个"：短连接 churn 下 1:1 补建追不上消耗。
        /// 容量判定与登记在同一把锁内完成，多个 worker 同时补建也不会超投。
        bool EnsureListenInstances()
        {
            const size_t target = TargetListenBacklog();
            bool any            = false;
            for (;;)
            {
                if (!running_.load(std::memory_order_acquire))
                {
                    break;
                }
                if (!PostAccept(target))
                {
                    break;
                }
                any = true;
            }
            return any;
        }

        /// @brief 投递一个 AcceptEx；已有 `capacity` 个在途时直接返回 false。
        bool PostAccept(const size_t capacity)
        {
            auto ctx  = std::make_shared<AcceptContext>();
            ctx->sock = CreateUnixSocket();
            if (ctx->sock == INVALID_SOCKET)
            {
                return false;
            }
            ctx->addr_buf.resize((sizeof(sockaddr_un) + 16) * 2);

            SOCKET listener = INVALID_SOCKET;
            {
                std::lock_guard<std::mutex> lock(listener_mutex_);
                listener = listen_sock_;
            }
            if (listener == INVALID_SOCKET)
            {
                closesocket(ctx->sock);
                return false;
            }

            // 先登记再投递：连接可能在 AcceptEx 返回前就完成，完成包由
            // worker 处理时必须在表里找得到这条上下文；容量判定也在同一把
            // 锁内完成，避免并发补建超投。
            OVERLAPPED *key = &ctx->ov;
            {
                std::lock_guard<std::mutex> lock(accept_mutex_);
                if (accepts_.size() >= capacity)
                {
                    closesocket(ctx->sock);
                    return false;
                }
                accepts_[key] = ctx;
            }
            outstanding_io_.fetch_add(1, std::memory_order_acq_rel);
            DWORD bytes   = 0;
            const BOOL ok = Extensions().accept_ex(
                listener, ctx->sock, ctx->addr_buf.data(), 0,
                sizeof(sockaddr_un) + 16, sizeof(sockaddr_un) + 16, &bytes, &ctx->ov);
            if (!ok)
            {
                const int err = WSAGetLastError();
                if (err != WSA_IO_PENDING)
                {
                    LOG_WARN("AcceptEx failed, err={}", err);
                    outstanding_io_.fetch_sub(1, std::memory_order_acq_rel);
                    {
                        std::lock_guard<std::mutex> lock(accept_mutex_);
                        accepts_.erase(key);
                    }
                    closesocket(ctx->sock);
                    return false;
                }
            }
            return true;
        }

        /// @param repost true = 处理完后重新挂起读（正常的读完成路径）。
        ///        false = 只处理缓冲区里的完整帧、不再挂起读（连接即将关闭）。
        /// @brief 协议层投递出口 → 本后端的分派队列（含背压）。
        ///
        /// 传输层不再知道帧/分片/批量的任何细节：它把读缓冲交给 `IFrameConsumer`，
        /// 后者通过这个适配器把逻辑消息送进派发器。
        struct FrameDispatch final : IMessageDispatch
        {
            FrameDispatch(ServerImplWinAFUnix *owner, std::shared_ptr<ClientContext> client_ctx)
                : self(owner), ctx(std::move(client_ctx))
            {
            }

            ServerImplWinAFUnix *self = nullptr;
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

        bool ProcessFrames(const std::shared_ptr<ClientContext> &ctx, const bool repost = true)
        {
            if (frames_ == nullptr || ctx->frame_state == nullptr)
            {
                LOG_ERROR("server frame consumer not installed, closing client_id={}", ctx->cid);
                return false;
            }
            FrameDispatch dispatch(this, ctx);
            const bool ok = frames_->ConsumeServer(*ctx->frame_state, ctx->cid, ctx->raw_recv_buf, dispatch);
            if (ok && repost && !ctx->closing.load(std::memory_order_acquire))
            {
                PostRead(ctx);
            }
            return ok;
        }

        /// @brief 为一条连接构建派发 handler/scheduler。
        void InitDispatch(const std::shared_ptr<ClientContext> &ctx)
        {
            const auto client_id  = ctx->cid;
            auto callback         = callback_;
            auto self             = shared_from_this();
            ctx->dispatch_handler = [callback, client_id, self](const std::vector<uint8_t> &msg)
                -> ConsumeResult {
                if (!self->running_.load(std::memory_order_acquire) || !callback)
                {
                    return ConsumeResult::Consumed(static_cast<uint32_t>(msg.size()));
                }
                auto cb_send = [self](const ClientId id, const std::vector<uint8_t> &buf) -> bool {
                    return self->SendToClient(id, buf).ok();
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
            ctx->dispatch_scheduler = [](std::function<void()> task) -> bool {
                if (!GetGlobalThreadPool().Submit(std::move(task)))
                {
                    LOG_WARN("Thread pool rejected dispatch task");
                    return false;
                }
                return true;
            };
        }

        /// @brief 把一条已完整的逻辑消息交给每连接派发器。
        bool DispatchMessage(const std::shared_ptr<ClientContext> &ctx, std::vector<uint8_t> data,
                             const bool batch = false)
        {
            if (!ctx->dispatch_handler || !ctx->dispatch_scheduler)
            {
                InitDispatch(ctx);
            }
            const ServerOptions options = CurrentOptions();
            auto original               = data;
            if (ctx->closing.load(std::memory_order_acquire))
            {
                // 过载回包已入队：后续帧不再派发，等写完成后半关闭。
                return false;
            }
            if (!ctx->dispatcher->PushBudgeted(std::move(data), ctx->dispatch_handler,
                                               ctx->dispatch_scheduler, options.max_pending_per_client,
                                               options.max_pending_bytes_per_client, batch, &budget_.dispatch,
                                               &ProcessBudget(), ctx->exempt.load(std::memory_order_acquire)))
            {
                LOG_WARN("Per-connection queue full/rejected ({} msgs / {} bytes), client_id={}",
                         options.max_pending_per_client, options.max_pending_bytes_per_client, ctx->cid);
                if (batch)
                {
                    // 批量帧不回调，直接失败关闭（与 Rust 一致）。
                    return false;
                }
                ClientOverloadCallback overload;
                {
                    std::lock_guard<std::mutex> lock(overload_mutex_);
                    overload = overload_callback_;
                }
                if (overload)
                {
                    // 过载回调同步经 SendToClient 发出的回包会被标记为 closing：
                    // 队列超限时不再直接关连接，而是写完后半关闭进入 linger。
                    OverloadScope overload_scope(static_cast<const void *>(ctx.get()));
                    try
                    {
                        overload(ctx->cid, original);
                    }
                    catch (const std::exception &e)
                    {
                        LOG_ERROR("Overload callback threw: {}", e.what());
                    }
                    catch (...)
                    {
                        LOG_ERROR("Overload callback threw unknown exception");
                    }
                    // 回包已入队（closing）时由 HandleReadCompletion 等待半关闭；
                    // 没有回包则返回 false，走原有的直接关闭路径。
                    return false;
                }
                return false;
            }
            return true;
        }

        /// @brief 关闭一条连接并触发断开回调（幂等）。
        void CloseClient(const ClientId cid)
        {
            std::shared_ptr<ClientContext> ctx;
            {
                std::lock_guard<std::shared_mutex> lock(mutex_);
                const auto it = clients_.find(cid);
                if (it == clients_.end())
                {
                    return;
                }
                ctx = it->second;
                clients_.erase(it);
                TeardownLocked(ctx, false);
            }
            connected_count_.fetch_sub(1, std::memory_order_acq_rel);
            NotifyDisconnected(cid);
        }

        void CloseClient(const std::shared_ptr<ClientContext> &ctx)
        {
            CloseClient(ctx->cid);
        }

        /// @brief 拆除一条连接；调用方必须持有 mutex_。
        ///
        /// @param drop_queued true = 连队列一起丢弃（服务端 Stop：线程池即将
        ///        停摆）；false = 保留已收到的完整消息（连接级关闭：对端写完
        ///        就断，但它发来的消息必须交付）。
        void TeardownLocked(const std::shared_ptr<ClientContext> &ctx, const bool drop_queued)
        {
            {
                // closed 与关套接字都在 write_mutex 内完成，与 StartWrite 互斥。
                std::lock_guard<std::mutex> write_lock(ctx->write_mutex);
                ctx->closed.store(true, std::memory_order_release);
                if (ctx->lingering.exchange(false, std::memory_order_acq_rel))
                {
                    lingering_count_.fetch_sub(1, std::memory_order_acq_rel);
                }
                // 有在途写时**不能**清空待写缓冲：内核仍引用 pending_writes
                // 的底层数组，提前释放会造成 use-after-free。写入的完成包
                // 被收割后 ctx 才会析构，缓冲随之释放。
                // 连接关闭：归还该连接尚保留的全部跨连接/进程写预算。
                ReleaseWriteBudget(ctx, ctx->reserved);
                if (!ctx->writing.load(std::memory_order_acquire))
                {
                    ctx->ClearPending();
                }
                if (ctx->sock != INVALID_SOCKET)
                {
                    (void) CancelIoEx(reinterpret_cast<HANDLE>(ctx->sock), &ctx->read_ov);
                    (void) CancelIoEx(reinterpret_cast<HANDLE>(ctx->sock), &ctx->write_ov);
                    // 只 shutdown 发送方向：数据仍会送达；同时唤醒对端。
                    shutdown(ctx->sock, SD_SEND);
                    closesocket(ctx->sock);
                    ctx->sock = INVALID_SOCKET;
                }
            }
            if (drop_queued)
            {
                ctx->dispatcher->Clear();
            }
            else
            {
                // 连接级关闭：拒收新消息，已完整收到的消息继续派发（与 Linux 一致）。
                ctx->dispatcher->Close(false);
            }
        }

        void NotifyDisconnected(const ClientId cid)
        {
            ClientDisconnectedCallback cb;
            {
                std::lock_guard<std::mutex> lock(disconnected_mutex_);
                cb = disconnected_callback_;
            }
            if (cb)
            {
                try
                {
                    cb(cid);
                }
                catch (const std::exception &e)
                {
                    LOG_ERROR("Disconnected callback threw: {}", e.what());
                }
                catch (...)
                {
                    LOG_ERROR("Disconnected callback threw unknown exception");
                }
            }
        }

        void NotifyConnected(const ClientId cid)
        {
            ClientConnectedCallback cb;
            {
                std::lock_guard<std::mutex> lock(connected_mutex_);
                cb = connected_callback_;
            }
            if (cb)
            {
                try
                {
                    cb(cid);
                }
                catch (const std::exception &e)
                {
                    LOG_ERROR("Connected callback threw: {}", e.what());
                }
                catch (...)
                {
                    LOG_ERROR("Connected callback threw unknown exception");
                }
            }
        }

        void NotifyCredentials(const ClientId cid, const PeerCredentials &creds)
        {
            ClientCredentialsCallback cb;
            {
                std::lock_guard<std::mutex> lock(credentials_mutex_);
                cb = credentials_callback_;
            }
            if (cb)
            {
                try
                {
                    cb(cid, creds);
                }
                catch (const std::exception &e)
                {
                    LOG_ERROR("Credentials callback threw: {}", e.what());
                }
                catch (...)
                {
                    LOG_ERROR("Credentials callback threw unknown exception");
                }
            }
        }

        std::string server_name_;
        std::string sock_path_;
        std::atomic<bool> running_{false};
        HANDLE iocp_ = nullptr;

        std::mutex listener_mutex_;
        SOCKET listen_sock_ = INVALID_SOCKET;

        std::mutex accept_mutex_;
        std::unordered_map<OVERLAPPED *, std::shared_ptr<AcceptContext>> accepts_;

        mutable std::mutex workers_mutex_;
        std::vector<std::thread> workers_;
        WorkerGrowthPlan growth_;

        mutable std::shared_mutex mutex_;
        std::unordered_map<ClientId, std::shared_ptr<ClientContext>> clients_;
        std::atomic<size_t> connected_count_{0};
        /// @brief 处于 linger（半关闭排空）状态的连接数。
        /// 非零时 IOCP worker 使用有限等待并周期调用 SweepLingering。
        std::atomic<size_t> lingering_count_{0};
        /// @brief 已投递、尚未收割的 I/O 操作数（含 accept）。
        /// Stop 用它判断"还有没有 OVERLAPPED 被内核引用"。
        std::atomic<int64_t> outstanding_io_{0};
        /// @brief 在途读写操作 → 所属连接上下文。
        ///
        /// 完成包到达前，内核始终引用 `ClientContext` 里的 OVERLAPPED，因此
        /// 这里必须用 shared_ptr **延长 ctx 寿命**：连接被拆除（从 clients_
        /// 摘除）之后，完成包才到达时 ctx 仍然有效，内核写完成信息不会落到
        /// 已释放的内存上。worker 取出即删除。
        std::mutex io_map_mutex_;
        std::unordered_map<OVERLAPPED *, std::shared_ptr<ClientContext>> pending_io_;
        /// @brief 停止时仍未收割的上下文（内核可能仍在引用），只保活不释放。
        std::vector<std::shared_ptr<ClientContext>> orphaned_;
        std::vector<std::shared_ptr<AcceptContext>> orphaned_accepts_;

        mutable std::mutex options_mutex_;
        ServerOptions options_{};
        ServerBudget budget_;

        std::mutex disconnected_mutex_;
        ClientDisconnectedCallback disconnected_callback_;
        std::mutex connected_mutex_;
        ClientConnectedCallback connected_callback_;
        std::mutex credentials_mutex_;
        ClientCredentialsCallback credentials_callback_;
        std::mutex overload_mutex_;
        ClientOverloadCallback overload_callback_;

        ServerRecvDataCallback callback_;
        /// @brief 协议层帧消费器（由门面注入）：平台层只搬字节。
        IFrameConsumer *frames_ = nullptr;
    };

    // -----------------------------------------------------------------------
    // 工厂：按运行期能力选择实现
    // -----------------------------------------------------------------------
    //
    // 这两个函数是 ipc 层唯一知道的"平台入口"。Windows 上它们先探测 AF_UNIX，
    // 可用就用套接字，不可用回退命名管道——宿主代码完全无感。

    // 命名管道实现位于另一个翻译单元：这里只声明工厂，不暴露其类型。
    std::unique_ptr<IClientConnectionImpl> CreateClientConnectionImplWin();
    std::shared_ptr<IServerImpl> CreateServerImplWin();

    std::unique_ptr<IClientConnectionImpl> CreateClientConnectionImpl()
    {
        if (AfUnixAvailable())
        {
            return std::unique_ptr<IClientConnectionImpl>(new ClientConnectionImplWinAFUnix());
        }
        return CreateClientConnectionImplWin();
    }

    std::shared_ptr<IServerImpl> CreateServerImpl()
    {
        if (AfUnixAvailable())
        {
            return std::shared_ptr<IServerImpl>(new ServerImplWinAFUnix());
        }
        return CreateServerImplWin();
    }
} // namespace tyke
#endif // _WIN32
