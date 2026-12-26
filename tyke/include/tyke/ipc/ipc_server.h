/**
 * @file ipc_server.h
 * @brief IPC服务端声明。跨平台IPC服务器：Windows（AF_UNIX，回退命名管道）与 Linux（Unix 域套接字）。
 * @author Nick
 * @date 2026/04/19
 *
 * @details
 * 本模块提供高性能的本地进程间通信(IPC)服务端实现，主要特性包括：
 * - 跨平台支持：Windows 优先 AF_UNIX（Windows 10 1803+），否则命名管道；
 *   Linux 使用 Unix 域抽象套接字
 * - 明文通信：数据以明文形式收发，无加密开销
 * - 高并发：Windows 使用 IOCP（两种传输都是），Linux 使用 epoll
 * - 大消息支持：应用层分片机制，支持最大1MB消息
 *
 * @example
 * @code
 * // 创建并启动服务端
 * tyke::IpcServer server;
 * auto result = server.Start("my_service", [](tyke::ClientId id,
 *     const std::vector<uint8_t>& data, auto send_cb) -> ConsumeResult {
 *     // 处理客户端请求
 *     send_cb(id, response_data);  // 发送响应
 *     return 0;  // 返回消费的字节数
 * });
 *
 * // 发送数据给特定客户端
 * server.SendToClient(client_id, data);
 *
 * // 停止服务
 * server.Stop();
 * @endcode
 */


#pragma once

#include "tyke/common/tyke_export.h"

#include <memory>
#include <string>
#include <string_view>

#include "tyke/common/tyke_def.h"
#include "tyke/ipc/ipc_def.h"

namespace tyke
{
    namespace protocol
    {
        /// @brief 协议层帧消费者（定义见 tyke/protocol/frame_consumer.h）。
        class ServerFrameConsumer;
    } // namespace protocol

    /**
     * @brief 当前进程能否使用 AF_UNIX（Unix 域套接字）传输。
     *
     * 仅 Windows 有意义：Windows 10 (1803) 起支持 AF_UNIX，本函数在进程内
     * 探测一次并缓存；旧系统返回 false，此时 IPC 层自动回退到命名管道。
     *
     * 宿主可用环境变量 `TYKE_DISABLE_AFUNIX=1` 强制回退到命名管道。
     *
     * @note Linux 恒为 false —— 它走的是抽象命名空间实现，不是这里的
     *       Windows AF_UNIX 路径（两者协议一致，但属于不同代码路径）。
     */
    [[nodiscard]] TYKE_API bool AfUnixAvailable();

    /**
     * @class IpcServer
     * @brief IPC服务端类，提供跨平台的本地进程间通信服务端功能。
     *
     * 该类封装了平台相关的IPC实现细节，提供统一的API接口。
     * 使用PIMPL模式隐藏实现细节，确保ABI稳定性。
     */
    class TYKE_API IpcServer
    {
    public:
        /**
         * @brief 构造函数，初始化服务端实例。
         */
        IpcServer();

        /**
         * @brief 析构函数，自动停止服务并释放资源。
         */
        ~IpcServer();

        /**
         * @brief 启动IPC服务端。
         *
         * @param server_name 服务名称，用于客户端连接标识。
         *                    Windows: AF_UNIX 套接字 <临时目录>/tyke_<server_name>.sock
         *                             （AF_UNIX 不可用时回退命名管道 \\.\pipe\<server_name>）
         *                    Linux: 创建Unix域套接字 @tyke_<server_name> (abstract namespace)
         * @param callback 数据接收回调函数，参数为：
         *                 - ClientId: 客户端标识
         *                 - const std::vector<uint8_t>&: 接收到的数据
         *                 - ServerSendDataCallback: 发送响应的回调函数
         *                 返回值：ConsumeResult（Incomplete / Discard / Consumed(n)）
         *
         * @return BoolResult 成功返回true，失败返回错误信息
         *
         * @note 回调函数会在工作线程中被调用，需要确保线程安全。
         * @note 服务端启动后会在后台监听连接，无需手动管理线程。
         */
        [[nodiscard]] BoolResult Start(std::string_view server_name, ServerRecvDataCallback callback);

        /**
         * @brief 注册连接断开回调
         *
         * 在 Start() 之前或之后任意时刻调用都可以；传入空函数可取消注册。
         * 回调在连接被销毁后触发，参数为断开的 ClientId。
         *
         * @param callback 断开回调，可为空。
         *
         * @note 这是上层清理"连接绑定状态"的唯一可靠时机：仅依赖发送失败做惰性
         *       清理时，对端异常退出留下的名字 / 未完成调用会一直残留。
         * @note 框架在 Shutdown() 关闭服务端时也会为每个存量连接触发该回调。
         */
        void SetDisconnectedCallback(ClientDisconnectedCallback callback);

        /**
         * @brief 注册连接建立回调
         *
         * 在 Start() 之前或之后任意时刻调用都可以；传入空函数可取消注册。
         * 回调在连接被接受后、收到任何数据**之前**触发，参数为新分配的 ClientId。
         *
         * @param callback 建立回调，可为空。
         *
         * @note 有了它，"服务端主动先说话"（欢迎帧、会话 id、认证挑战）才成立；
         *       连接数上限也才能在 accept 处而不是首帧处判定。
         */
        void SetConnectedCallback(ClientConnectedCallback callback);

        /**
         * @brief 设置服务端参数
         *
         * 必须在 `Start()` 之前调用；`Start()` 之后调用只影响后续行为里
         * 由上层读取的那部分，平台侧的读缓冲大小等不生效。
         *
         * @param options 参数集合（最大连接数、每连接队列上限、读块大小、是否串行派发）。
         */
        void SetOptions(const ServerOptions &options);

        /**
         * @brief 读取当前服务端参数。
         */
        [[nodiscard]] ServerOptions GetOptions() const;

        /**
         * @brief 读取当前已启动的 I/O worker 数量
         *
         * 启动时为 `io_worker_min_workers`，随连接数增长而递增，达到
         * `io_worker_max_workers` 后不再变化；`Stop()` 之后为 0。
         *
         * 典型用途：
         * - 压测/集成测试断言扩容确实发生（例如阈值 16、上限 8 时，
         *   112 条连接应看到 8 个 worker）；
         * - 运维进程内自检，确认"按需模式"没有因为阈值配置错误而停在 1 个。
         *
         * @note 该值在扩容过程中可能瞬时落后于目标值（worker 正在创建），
         *       轮询判断时应允许短暂稳定期，不要用单次采样做严格断言。
         */
        [[nodiscard]] uint32_t GetIoWorkerCount() const;

        /**
         * @brief 读取当前已建立（尚未断开）的连接数
         *
         * 计数口径是"已建立连接数"，不是"监听实例数"：Windows 下预创建但
         * 尚未被客户端连上的管道不计入。`Stop()` 之后为 0。
         *
         * 典型用途：健康检查 / 运维自检里暴露活跃连接数，配合
         * `Framework::Server()` 使用。
         *
         * @note 与 Go 侧 `IPCServer.ConnectedClientCount()` 同构。
         */
        [[nodiscard]] size_t GetConnectedClientCount() const;

        /**
         * @brief 服务端当前是否处于监听状态
         *
         * `Start()` 成功且尚未 `Stop()` 时为 true。停掉后立即变 false，
         * 可用于健康检查 / 就绪探针（配合 `Framework::Server()` 使用）。
         *
         * @note 只反映"监听是否活着"，不保证对端一定能连上（例如系统 fd
         *       耗尽、命名管道实例被短连接抽干）。需要端到端确认时，请从
         *       客户端真发一条请求。
         *
         * @note 与 Go 侧 `IPCServer.IsListening()` 同构。
         */
        [[nodiscard]] bool IsListening() const;

        /**
         * @brief 注册对端身份回调
         *
         * 服务端在连接建立时把内核给出的对端身份（pid / uid / gid）上抛给
         * 上层。tyke 本身**不做认证**——是否据此放行是上层的策略问题，
         * 但"拿不到身份"会让上层连做策略的机会都没有。
         *
         * @param callback 身份回调，可为空。为空时不查询（零开销）。
         *
         * @note Linux 走 `SO_PEERCRED`（内核保证，不可伪造）；Windows 走
         *       `GetNamedPipeClientProcessId`（同样由内核填写）。
         */
        void SetCredentialsCallback(ClientCredentialsCallback callback);

        /**
         * @brief 注册背压回调
         *
         * 服务端因每连接队列/待写队列超限而准备关闭连接时，先把原始逻辑消息
         * 交给该回调；上层可据此回一条 StatusCode::kOverloaded 响应，
         * 让对端知道是"过载"而不是"服务端故障"。
         *
         * 未注册时直接关闭连接。
         */
        void SetOverloadCallback(ClientOverloadCallback callback);

        /**
         * @brief 设置某条连接是否豁免跨连接预算（逃生路径）。
         *
         * 豁免连接跳过服务端级待派发/待写预算与进程级预算，但仍受每连接条数、
         * 字节与待写字节上限约束。可在任意时刻切换；已入队条目按入队时的决定
         * 归还，账本不会因切换而泄漏。
         *
         * @return true 找到该连接并已设置；false 连接不存在或后端不支持。
         *
         * @note 与 Rust `Server::set_connection_exempt`、Go `IPCServer.SetConnectionExempt` 同构。
         */
        bool SetConnectionExempt(ClientId id, bool exempt);

        /**
         * @brief 读取本服务端实例的跨连接预算快照（审计/诊断用）。
         *
         * 含待派发与待写两路计数器的上限、当前占用、高水位与拒绝次数。
         */
        [[nodiscard]] ServerBudgetSnapshot GetBudgetSnapshot() const;

        /**
         * @brief 停止IPC服务端。
         *
         * 关闭所有客户端连接，停止监听，释放资源。
         * 该方法可以安全地多次调用。
         */
        void Stop();

        /**
         * @brief 向指定客户端发送数据。
         *
         * @param id 目标客户端ID（由回调函数提供）
         * @param data 要发送的数据
         *
         * @return BoolResult 成功返回true，失败返回错误信息
         *
         * @note 数据以明文形式发送。
         * @note 大于64KB的数据会自动分片发送。
         */
        [[nodiscard]] BoolResult SendToClient(ClientId id, const std::vector<uint8_t> &data);

    private:
        std::shared_ptr<class IServerImpl> impl_;
        /// @brief 协议层帧消费者：把字节流变成逻辑消息（传输层不解析协议）。
        std::unique_ptr<protocol::ServerFrameConsumer> frame_consumer_;
        ServerOptions options_;
    };

    /**
     * @brief 获取全局IPC服务端单例。
     *
     * @return IpcServer& 全局服务端实例引用
     *
     * @note 适用于单服务场景，简化代码。
     */
    inline IpcServer &GetGlobalIpcServer()
    {
        // 这里必须"故意泄漏"——用 `new` 且永不 delete。
        //
        // 对库而言，进程退出时泄漏一个单例是标准做法（Google 风格习惯），
        // 换来的是"绝不因析构顺序而崩溃"。
        static IpcServer *instance = new IpcServer();
        return *instance;
    }
} // namespace tyke
