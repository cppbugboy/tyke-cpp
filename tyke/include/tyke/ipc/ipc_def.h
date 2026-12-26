/**
 * @file ipc_def.h
 * @brief IPC模块类型定义。声明IPC通信所需的类型别名、常量和回调函数签名。
 * @author Nick
 * @date 2026/04/17
 *
 * @details
 * 本文件定义IPC模块使用的核心类型，包括：
 * - ClientId: 客户端连接的唯一标识符
 * - 超时与容量常量：连接超时、最大连接数、空闲超时
 * - 回调函数类型：客户端与服务端的数据收发回调签名
 */

#pragma once

#include "tyke/common/tyke_export.h"

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "tyke/common/conn_id.h"
#include "tyke/common/consume.h"
#include "tyke/common/transport_hook.h"

namespace tyke
{

    /// @brief IPC通信的默认超时时间（毫秒），适用于连接建立和读写操作。
    ///
    /// 单一来源是 common 的 `kDefaultTransportTimeoutMs`：core 的公开头
    /// 也引用同一个常量，避免两层默认值漂移。
    constexpr uint32_t kIpcDefaultTimeoutMs = kDefaultTransportTimeoutMs;

    /// @brief 连接池默认最大连接数，限制同时打开的IPC连接数量
    constexpr size_t kIpcDefaultMaxConnections = 4;

    /// @brief 连接池默认空闲超时时间（毫秒），空闲超过此时间的连接将被回收
    constexpr uint32_t kIpcDefaultIdleTimeoutMs = 30000;

    /// @brief 服务端默认最大并发连接数0 表示不限制。
    constexpr size_t kIpcDefaultMaxConnectionsPerServer = 1024;

    /// @brief 服务端每连接待处理消息队列的默认上限
    ///
    /// 单个客户端疯狂发送、而回调处理不过来时，队列会无限增长。超过该上限
    /// 直接关闭该连接（只影响慢消费者自己，不影响其它连接）。
    constexpr size_t kIpcDefaultMaxPendingPerClient = 4096;

    /// @brief 服务端每连接待处理消息的**总字节**默认上限
    ///
    /// `kIpcDefaultMaxPendingPerClient` 数的是"条数"，而单条逻辑消息上限是
    /// `kMaxMessageSize`（1MB）。只按条数限制时，4096 条 = 最坏 4GB/连接，
    /// 默认 `max_connections` 1024 时进程级最坏 4096GB，等于没有内存上限。
    ///
    /// 默认 64MB 的取法：够 64 条 1MB 的大消息，也够 65536 条 1KB 的小消息，
    /// 覆盖绝大多数突发；同时进程级上界变成 `max_connections × 64MB`，
    /// 用户至少可以按这个乘积去估算。
    constexpr size_t kIpcDefaultMaxPendingBytesPerClient = size_t{64} * 1024 * 1024;

    /// @brief 服务端每连接**待写**数据的字节上限
    ///
    /// `SendToClient` 把帧追加进每连接的写队列；对端不读时队列会无限增长。
    /// 超过本上限直接关闭该连接——"读不动"的客户端不该让服务端替它缓冲。
    ///
    /// 默认 4MB：足够容纳一次大的突发推送，同时把单个慢客户端的代价限死。
    constexpr size_t kIpcDefaultMaxPendingWriteBytesPerClient = size_t{4} * 1024 * 1024;

    /// @brief 服务端单次读的缓冲区大小
    constexpr size_t kIpcServerReadChunkSize = size_t{64} * 1024;

    /// @brief 预创建监听管道实例数的默认值
    ///
    /// 见 `ServerOptions::listen_backlog` 的推导。取 128 的理由：
    /// - 低于 32 时短连接 churn 会抽干实例池；
    /// - 高于 512 时每实例的句柄与 `ClientContext` 开销开始显眼；
    /// - 128 能吸收"瞬间上百条连接"的突发，且实例本身不预分配读缓冲。
    constexpr size_t kIpcDefaultListenBacklog = 128;

    /// @brief "无限等待"超时哨兵值（毫秒）。
    ///
    /// 传 0 在各平台含义并不一致（Windows 命名管道视为"不设置超时"，而 Linux
    /// poll()/SO_RCVTIMEO 视 0 为"立即超时"），因此不能把 0 当作无限等待。
    ///
    /// 本常量取 0xFFFFFFFF：Windows 下与 `INFINITE` 同值，Linux 下转型为 int 后
    /// 等于 -1，正是 poll() 的无限等待约定，因此两平台语义一致。
    ///
    /// @note 最典型的用途是长驻读线程（客户端持续 ReadLoop 接收服务端推送），
    ///       此时绝不允许读循环因超时返回——ReadLoop 的一次超时返回意味着它的
    ///       内部重组缓冲区被丢弃，尚未交付的半帧数据会永久丢失。
    constexpr uint32_t kIpcInfiniteTimeout = 0xFFFFFFFFu;

    /// @brief 客户端接收数据回调函数类型
    /// @param std::vector<uint8_t> 接收到的数据（分片消息已自动重组）
    /// @return true 停止接收；false 继续等待下一条消息
    ///
    /// 别名指向 common 的 `ByteRecvCallback`：业务层（core::transceiver）用
    /// 它描述"收字节"，无需再引用传输层头文件。
    using ClientRecvDataCallback = ByteRecvCallback;

    /**
     * @brief 读循环的结束原因
     *
     * ## 为什么需要它
     *
     * - 对端有序关闭（EOF）是**正常生命周期**——服务端重启、对端进程退出、
     *   一次性的推送连接用完即关，都走这条路。它不该被当成"连接异常"记 ERROR，
     *   也不该触发告警；而在"等一条响应"的语义下它又确实是失败（没拿到响应，
     *   可以重试）。
     * - 读超时意味着对端还活着但没说话，语义完全不同。
     * - 本端 `Close()` 打断读循环是调用方自己的动作，更不该报错。
     */
    enum class ReadLoopStatus
    {
        /// @brief 回调返回 true，主动停止（已交付数据，属于成功）。
        kStoppedByCallback = 0,
        /// @brief 对端有序关闭（EOF / 0 字节读 / ERROR_BROKEN_PIPE）。
        ///
        /// 这是**正常结束**，不是 IO 错误；调用方可以据此决定是重连、重试，
        /// 还是安静退出。
        kPeerClosed,
        /// @brief 单次读超时（对端仍在线，但没有在 timeout_ms 内发来数据）。
        kTimeout,
        /// @brief 本端 `Close()` 打断了读循环。
        kClosedByLocal,
        /// @brief 协议错误（坏帧 / 分片不连续 / 批量帧非法）或其它 IO 错误。
        kError,
    };

    /**
     * @brief `ReadLoop` 的结果
     *
     * 调用方用 `status()` / `IsPeerClosed()` / `IsClosedByLocal()` 做分支，
     * 用 `error()` 取失败描述。只有 `kStoppedByCallback` 表示"调用方主动
     * 结束且已拿到数据"；对端关闭、超时、本端关闭、协议错误都不算成功。
     */
    class TYKE_API ReadLoopResult
    {
    public:
        /// @brief 默认构造 = 协议/IO 错误（最保守的语义）。
        ReadLoopResult() = default;

        /// @brief 读循环因回调返回 true 而主动停止（成功结束）。
        static ReadLoopResult StoppedByCallback();
        /// @brief 读循环因对端有序关闭而结束（正常生命周期，不是异常）。
        static ReadLoopResult PeerClosed();
        /// @brief 读循环因单次读超时而结束，message 记录超时毫秒数。
        static ReadLoopResult Timeout(uint32_t timeout_ms);
        /// @brief 读循环因本端 Close() 打断而结束。
        static ReadLoopResult ClosedByLocal();
        /// @brief 读循环因协议错误或 IO 错误而结束，携带错误描述。
        static ReadLoopResult Error(std::string message);

        /// @brief 结束原因。
        [[nodiscard]] ReadLoopStatus status() const noexcept { return status_; }

        /// @brief 是否为"对端正常关闭"（正常生命周期，不是异常）。
        [[nodiscard]] bool IsPeerClosed() const noexcept { return status_ == ReadLoopStatus::kPeerClosed; }

        /// @brief 是否为"本端主动 Close 打断"。
        [[nodiscard]] bool IsClosedByLocal() const noexcept { return status_ == ReadLoopStatus::kClosedByLocal; }

        /// @brief 失败原因的可读描述（成功时为空串）。
        [[nodiscard]] const std::string &error() const noexcept { return message_; }

        /// @brief 结束原因的可读名称，便于日志。
        [[nodiscard]] const char *StatusName() const noexcept;

    private:
        ReadLoopStatus status_ = ReadLoopStatus::kError;
        std::string message_;
    };

    /// @brief 服务端向指定客户端发送数据的回调函数类型
    /// @param ClientId 目标客户端标识
    /// @param std::vector<uint8_t> 要发送的数据
    /// @return true 发送成功；false 发送失败
    using ServerSendDataCallback = std::function<bool(ClientId, const std::vector<uint8_t> &)>;

    // ConsumeState / ConsumeResult 已迁到 `tyke/common/consume.h`（跨层词汇），
    // 这里通过上面的 include 继续以 `tyke::ConsumeResult` 的名字对外可见。
    // 迁移原因：它们是"上层如何消费一条消息"的裁决，与传输机制无关，
    // 业务层（core）的公开头需要它们，而不该被迫 include 传输层头。

    /**
     * @brief 服务器接收数据回调函数类型
     * @param ClientId 客户端标识
     * @param std::vector<uint8_t> 接收到的原始数据
     * @param ServerSendDataCallback 发送数据的回调函数
     * @return ConsumeResult：Incomplete 保留字节等更多数据；Discard 整段丢弃；
     *         Consumed(n) 消费 n 字节（n < 长度时保留剩余）。
     */
    using ServerRecvDataCallback =
        std::function<ConsumeResult(ClientId, const std::vector<uint8_t> &, const ServerSendDataCallback &)>;

    /// @brief 客户端连接断开回调函数类型
    ///
    /// 服务端在**连接销毁之后**调用，具体时机：对端关闭、读写错误、协议错误、
    /// 服务端 Stop() 关闭存量连接。参数为被断开的 ClientId。
    ///
    /// 上层（例如总线服务端）据此清理与该连接绑定的会话状态——tid、已注册的
    /// 名字、未完成调用的待回响应等。若缺少此回调，上层只能依赖"发送失败"
    /// 做惰性清理，对端崩溃时其名字会残留至进程退出。
    ///
    /// @note 回调在服务端 I/O 线程或线程池线程中执行，实现必须线程安全且不得
    ///       在回调内阻塞（尤其不得同步调用会引起 Teardown 的操作）。
    /// @note 该回调对所有连接生效；服务端 Stop() 时也会为每个存量连接触发一次，
    ///       保证上层不需要额外区分"主动停止"与"对端断开"。
    using ClientDisconnectedCallback = std::function<void(ClientId)>;

    /// @brief 客户端连接建立回调函数类型
    ///
    /// 服务端在**连接被接受之后、收到任何数据之前**调用，参数为重连分配的 ClientId。
    ///
    /// @note 回调在服务端 I/O 线程中执行，实现必须线程安全且不得阻塞。
    /// @note Linux 侧在 accept4 之后、Windows 侧在 ConnectNamedPipe 完成之后触发。
    using ClientConnectedCallback = std::function<void(ClientId)>;

    /// @brief 服务端默认 I/O 线程数
    ///
    /// 0 表示"自动"，由平台实现解析为 `max(kIpcMinIoThreads, hardware_concurrency)`。
    /// 上限用于防止在 256 核机器上开出 256 个 epoll worker（多于此数没有收益，
    /// 反而增加调度开销与锁竞争）。
    constexpr uint32_t kIpcMinIoThreads = 2;
    constexpr uint32_t kIpcMaxIoThreads = 64;

    /// @brief 按需扩容模式下"每个 worker 承载多少条已建立连接"的默认阈值
    ///
    /// 注意：这是**每个 worker 的连接数阈值**，不是连接数上限。计算方式是
    /// `worker 数 = ceil(已建立连接数 / 本值)`，再夹到配置的上下限；连接
    /// 是否被接受只由 `max_connections` 决定。
    ///
    /// 取 16 的理由：I/O 线程只做 framing、背压判断与派发，真正重的活在线程池；
    /// 但一条连接突发时可能连续来多个帧，单线程处理时其余连接的事件要排队。
    /// 16 条连接时 2 个 worker 已能吃掉常见的突发；到 112 条（8 核）或 240 条
    /// （16 核）连接时已触及常见机器的 CPU 核数上限。若默认取 64，8 核 /
    /// 256 连接的部署只会扩到 5 个（上限 8），扩容明显滞后。
    ///
    /// 按负载特征可调：事件密集网关用 8～16，大量空闲长连接用 64。
    ///
    /// 0 不是合法阈值（除数为 0），平台实现统一归一化为本值。
    constexpr uint32_t kIpcDefaultIoWorkerThreshold = 16;

    /// @brief 计算 fd 预算时为非连接用途保留的 fd 数
    ///
    /// 覆盖：监听 fd、epoll fd、eventfd、应急 fd、stdin/stdout/stderr、
    /// 日志文件及其轮转文件、动态库/配置文件等偶发打开。取 16 是留足裕量的
    /// 经验值——少算会让"预算内"的最后一个连接仍然撞 EMFILE。
    constexpr size_t kIpcReservedFds = 16;

    /// @brief 两平台共有的服务端参数（可移植子集）。
    ///
    /// 这些字段在 C++ 与 Go 两个实现里语义与默认值一致，跨语言迁移配置时
    /// 可以直接照搬。平台/实现专属项见 `PlatformOptions`。
    struct CoreOptions
    {
        /// @brief 最大并发连接数，0 表示不限制。
        size_t max_connections = kIpcDefaultMaxConnectionsPerServer;

        /// @brief 每连接待处理消息队列上限，超限关闭该连接。
        ///
        /// 仅 Linux/Windows 的平台实现在回调派发前用它做背压判断；
        /// 取 0 表示不限制（不推荐）。
        size_t max_pending_per_client = kIpcDefaultMaxPendingPerClient;

        /// @brief 每连接待处理消息的**总字节**上限，超限关闭该连接
        ///
        /// 与 `max_pending_per_client` 是**两个独立**的阀门，任一超限都触发
        /// 背压。前者数条数、后者数字节，原因是单条逻辑消息最大可达 1MB：
        /// 只数条数时 4096 条 = 最坏 4GB/连接。
        ///
        /// 取 0 表示不限制（**强烈不推荐**）。
        ///
        /// @note 进程级内存上界 ≈ `max_connections × max_pending_bytes_per_client`。
        ///       这个乘积会在 `IpcServer::Start()` 时打进 INFO 日志，请按它
        ///       估算你的部署能否承受。
        size_t max_pending_bytes_per_client = kIpcDefaultMaxPendingBytesPerClient;

        /// @brief 单次读缓冲大小（字节）。改小可降低每连接常驻内存。
        size_t read_chunk_size = kIpcServerReadChunkSize;

        /// @brief 单连接待写数据的总字节上限
        ///
        /// 超过本上限的处理方式是**关闭该连接**，而不是阻塞发送方——语义上
        /// "写队列满" 等价于 "这个客户端读不动了"，继续为它缓冲只会把服务端
        /// 拖垮。这是所有生产级服务器的标准做法。
        ///
        /// 取 0 表示不限制（**强烈不推荐**）。
        size_t max_pending_write_bytes_per_client = kIpcDefaultMaxPendingWriteBytesPerClient;

        /// @brief 服务端级待派发字节上限（本实例内所有连接的完整逻辑消息合计）
        ///
        /// 计费点是完整逻辑消息入每连接派发队列时的**逻辑消息字节数**（批量帧
        /// 按整条批量帧载荷计一次）；条目被排空交付、关闭丢弃或投递被拒绝时归还。
        /// 取 0 表示不限制（默认，保持既有部署行为）。
        ///
        /// 超限时与每连接队列超限走**同一条** Overloaded 反馈路径：非批量帧先交给
        /// `SetOverloadCallback` 回包再优雅关闭该连接；批量帧不回调直接关闭。
        /// 标了预算豁免的连接（`IpcServer::SetConnectionExempt`）跳过本预算与
        /// 进程级预算，但仍受每连接限额约束。
        size_t max_pending_bytes = 0;

        /// @brief 服务端级待写字节上限（本实例内所有连接的待写帧合计）
        ///
        /// 计费点是 `SendToClient` 把整条逻辑消息帧（含分片帧头）入队时的字节数；
        /// 按实际发送出去的字节归还，连接关闭时归还剩余额度。取 0 表示不限制
        /// （默认）。超限时只向调用方返回 `InternalErrorCode::kOverloaded`
        /// （`"server write budget exhausted: <id>"`），**不关闭**连接；过载回包
        /// 本身不占本预算（仅受每连接上限约束）。
        size_t max_pending_write_bytes = 0;
    };

    /// @brief 平台/实现专属的服务端参数。
    ///
    /// 这些字段只对某一平台或某一语言的实现有意义；在另一个实现里没有等价项，
    /// 配置时不要假设它们可跨语言通用。
    struct PlatformOptions
    {
        /// @brief **每个 I/O worker 承载的连接数阈值**
        ///
        /// 它只用于计算"需要几个 worker"：
        /// `需要数 = ceil(已建立连接数 / io_worker_threshold)`，
        /// 再夹到 `[io_worker_min_workers, io_worker_max_workers]`。
        ///
        /// **它不是连接数上限**：本字段不会拒绝、限制或关闭任何连接。
        /// 连接上限只由 `max_connections` 负责（0 = 不限制）。
        ///
        /// 取 0 时归一化为 `kIpcDefaultIoWorkerThreshold`（当前 16）：0 会让
        /// 除数无效，必须归一化。
        ///
        /// @note 计数口径是**当前已建立连接数**（`connected_count_`），而不是
        ///       累计 accept 次数、也不是"正在收发数据的活跃连接数"：前者会让
        ///       高 churn 的短连接场景瞬间打满上限，后者需要额外维护活跃度统计。
        uint32_t io_worker_threshold = kIpcDefaultIoWorkerThreshold;

        /// @brief 按需扩容：worker 数量的硬上限0 表示 `hardware_concurrency()`
        ///        （至少 1）。
        ///
        /// 显式值会被夹到 `[io_worker_min_workers, kIpcMaxIoThreads(64)]`：
        /// - **手动配置优先**：显式值不会被 CPU 核数悄悄改小（例如 8 核机器上
        ///   可以显式配 16 个 worker）；
        /// - 硬上限 64 只防"配错成几千"导致线程爆炸；I/O worker 超过 CPU 核数
        ///   通常不会提升吞吐（循环体是 framing/copy/派发），需要更高吞吐时应
        ///   先加宽业务线程池。
        uint32_t io_worker_max_workers = 0;

        /// @brief 按需扩容：启动时先创建的 worker 数0 视为 1。
        ///
        /// 允许 1 是刻意的：单 worker + `EPOLLONESHOT` 是完全正确的串行语义，
        /// 正是"按需扩容"想省的初始成本。该值会被夹到不超过
        /// `io_worker_max_workers`。
        uint32_t io_worker_min_workers = 1;

        /// @brief 启动时是否把 `RLIMIT_NOFILE` 的 soft 上限提升到 hard 上限
        ///
        /// 背景：Linux 每条连接占 1 个 fd，另有监听 fd、epoll fd、eventfd、
        /// 日志文件等固定开销。若 `ulimit -n`（soft）与 `max_connections`
        /// 都取 1024，两者撞车后第 ~1008 条连接起 `accept4` 返回 `EMFILE`。
        ///
        /// 按 POSIX，非特权进程本来就可以把自己的 soft 提升到 hard 以内，
        /// 不需要 root、不需要改 `/etc/security/limits.conf`、不影响其它进程。
        ///
        /// - true（默认）：`Start()` 时尝试 soft → hard，成功则打一条 INFO；
        /// - false：完全不碰进程的 rlimit。
        ///
        /// @note 这是**进程级**副作用，所以它是可关的。默认开的理由是：
        ///       它只放宽资源上限，不夺取任何已有资源，也不改变任何现有行为；
        ///       而关掉它的后果是"默认配置在这类机器上只能跑 1008 条连接"。
        ///       若宿主对自己的 fd 用量有严格预算（故意把 soft 设得比 hard 低），
        ///       把它设为 false 即可。
        bool raise_fd_limit = true;

        /// @brief `max_connections` 是否按 fd 预算自动裁剪
        ///
        /// 无论 `raise_fd_limit` 成功与否，`max_connections` 都可能大于环境
        /// 实际能提供的 fd 数。开启本项时，`Start()` 会把**有效**连接上限
        /// 夹到 `soft_limit - kIpcReservedFds`，并打一条 WARN 说明实际值，
        /// 而不是等到第 1008 条连接才在 accept 里撞 `EMFILE`。
        ///
        /// - true（默认）：自动裁剪 + WARN；
        /// - false：不裁剪，交由 `validate_fd_budget` 决定是告警还是拒绝启动。
        ///
        /// @note 这里的"有效上限"只影响**本服务端**自己的准入判断；
        ///       `GetOptions().max_connections` 始终原样返回用户设置的值。
        bool clamp_max_connections_to_fd_budget = true;

        /// @brief 启动时检查文件描述符预算
        ///
        /// - false（默认）：预算不足时打 WARN，并按
        ///   `clamp_max_connections_to_fd_budget` 决定是否裁剪，**不阻止启动**；
        /// - true：预算不足直接让 `Start()` 返回错误（适合"连不上就是故障"的场景）。
        ///
        /// 默认选"告警 + 裁剪"而不是"硬报错"：硬报错会让"默认配置在受限环境里
        /// 起不来"，而绝大多数使用方并不需要 1000+ 连接；但静默失败更糟，
        /// 所以至少要留下明确日志、并且真的能在剩余预算内稳定工作。
        bool validate_fd_budget = false;

        /// @brief 预创建的监听实例数（Windows 两种传输都使用）
        ///
        /// ## 为什么需要这个旋钮
        ///
        /// 短连接 churn（连上-写-断开）时，监听资源会在补建追上之前被抽干：
        /// 命名管道后端表现为后续客户端的 `WaitNamedPipe` 全部超时（错误是
        /// `WaitNamedPipe failed`，而不是 `CreateFile failed`），AF_UNIX 后端
        /// 表现为内核 backlog 被占满。两者都与日志级别、写失败无关。
        ///
        /// ## 取值
        ///
        /// 默认 128：足够吸收"瞬时上百条连接"的突发，同时每条只占一个句柄和
        /// 一个 `ClientContext`（读缓冲在连接建立后才分配，所以空闲实例的
        /// 常驻内存很小）。每条实际连接另有 `max_connections` 把关。
        ///
        /// @note 仅在 Windows 生效：命名管道后端把它当作"预创建的空闲管道
        ///       实例数"，AF_UNIX 后端把它当作"并发 `AcceptEx` 的上限"。
        ///       Linux 侧由 `listen()` 的内核 backlog 承担，该字段存在但不使用
        ///       （保持两平台字段集合一致）。
        size_t listen_backlog = kIpcDefaultListenBacklog;
    };

    /// @brief 服务端可调参数 = 共有参数 + 平台专属参数。
    ///
    /// 用继承把两类参数分开表达，同时保持 `options.max_connections` 这类既有
    /// 访问方式不变。只关心可移植子集的代码可以只接收 `CoreOptions`。
    struct ServerOptions : CoreOptions, PlatformOptions
    {
    };

    /**
     * @brief 对端进程身份
     *
     * @note 这里只提供**内核给出的事实**，不做任何信任决策——是否放行由上层
     *       决定。Unix 侧若 `SO_PEERCRED` 不可用（非 Linux 或对端已消失），
     *       `valid` 为 false。
     */
    struct PeerCredentials
    {
        /// @brief 是否成功取到身份信息。
        bool valid = false;

        /// @brief 对端进程 ID（Linux: SO_PEERCRED.pid / Windows: GetNamedPipeClientProcessId）。
        uint32_t pid = 0;

        /// @brief 对端用户 ID（仅 Linux/POSIX，Windows 恒为 0）。
        uint32_t uid = 0;

        /// @brief 对端组 ID（仅 Linux/POSIX，Windows 恒为 0）。
        uint32_t gid = 0;

        /// @brief 便于日志输出的字符串形式。
        [[nodiscard]] std::string ToString() const
        {
            if (!valid)
            {
                return "peer(<unknown>)";
            }
            // Windows 没有 uid/gid，只打印 pid。
            if (uid == 0 && gid == 0)
            {
                return "peer(pid=" + std::to_string(pid) + ")";
            }
            return "peer(pid=" + std::to_string(pid) + ",uid=" + std::to_string(uid) +
                   ",gid=" + std::to_string(gid) + ")";
        }
    };

    /// @brief 查询连接对端身份的回调
    ///
    /// 服务端在连接建立时用它把身份信息交给上层。返回 false 表示该连接的身份
    /// 不可得（上层可据此决定"未知身份一律拒绝"）。
    using ClientCredentialsCallback = std::function<void(ClientId, const PeerCredentials &)>;

    /**
     * @brief 背压回调：一条消息因队列超限无法派发时调用
     *
     * 参数：
     * - ClientId：被压的连接
     * - const std::vector<uint8_t>&：**原始逻辑消息字节**（28B 头 + 元数据 + 内容）
     *
     * 为什么把原始字节交出去：ipc 层不能依赖 core，无法自己构造带 msg_uuid
     * 配对的 kOverloaded 响应。上层（core）注册回调后可解析元数据并回一条
     * 状态码为 StatusCode::kOverloaded 的响应，让对端知道"稍后重试"，
     * 而不是只看到一次断开。
     *
     * 未注册回调时直接关闭该连接。
     */
    using ClientOverloadCallback = std::function<void(ClientId, const std::vector<uint8_t> &)>;

    /**
     * @brief 单个预算计数器的只读快照（审计/诊断用）
     *
     * 与 Rust `CounterSnapshot`、Go `CounterSnapshot` 字段一一对应：
     * `limit` 是当前上限（0 表示不限制）、`used` 是当前已占用量、`high_water`
     * 是历史峰值、`rejected` 是因本计数器拒绝的累计次数。
     */
    struct CounterSnapshot
    {
        size_t limit = 0;
        size_t used = 0;
        size_t high_water = 0;
        uint64_t rejected = 0;
    };

    /// @brief 服务端级预算快照：待派发与待写分开计费。
    struct ServerBudgetSnapshot
    {
        CounterSnapshot dispatch;
        CounterSnapshot write;
    };

    /**
     * @brief 设置进程级待派发 + 待写字节上限（0 = 不限制；默认 0）
     *
     * 进程内所有服务端实例的已入队待派发逻辑消息字节与已入队待写帧字节合计
     * 共用这一账本。可在任意时刻调用，只影响后续占用（已占用额度不受影响）。
     * 与 Rust `budget::set_process_budget`、Go `SetProcessBudgetLimit` 同构。
     */
    TYKE_API void SetProcessBudgetLimit(size_t limit);

    /// @brief 读取进程级预算快照（审计/诊断用）。
    [[nodiscard]] TYKE_API CounterSnapshot GetProcessBudgetSnapshot();
} // namespace tyke
