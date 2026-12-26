/**
 * @file ipc_server.cpp
 * @brief IPC 服务端实现。跨平台 IPC 服务器外观，委托平台实现处理 Windows 命名管道/Linux 域套接字。
 * @author Nick
 * @date 2026/04/19
 */

#include "tyke/ipc/ipc_server.h"

#include "tyke/common/log_def.h"
#include "tyke/component/thread_pool.h"
#include "tyke/ipc/ipc_internal_platform.h"
#include "tyke/protocol/frame_consumer.h"

namespace tyke
{
    IpcServer::IpcServer() : impl_(CreateServerImpl())
    {
        LOG_DEBUG("IpcServer constructed");
    }

    IpcServer::~IpcServer()
    {
        Stop();
        LOG_DEBUG("IpcServer destructed");
    }

    /**
     * @brief 启动 IPC 服务端，在指定名称上监听客户端连接。
     *
     * @param server_name 服务名称（Windows 对应管道名，Linux 对应抽象域套接字名）
     * @param callback 接收数据回调，签名为 (ClientId, data_vec, send_handler) -> ConsumeResult
     * @return 成功返回 true，失败返回错误信息。
     */
    BoolResult IpcServer::Start(std::string_view server_name, ServerRecvDataCallback callback)
    {
        LOG_INFO("IpcServer starting, server_name={}", server_name);

        auto &pool = GetGlobalThreadPool();
        if (pool.WorkerCount() == 0)
        {
            const auto hw      = std::thread::hardware_concurrency();
            const auto workers = hw > 0 ? hw : kDefaultThreadPoolSize;
            LOG_WARN("Global thread pool not running, lazily initializing with {} workers", workers);
            pool.Init(workers);
        }

        // 协议层帧消费者：传输后端只搬字节，帧/分片/批量全部由它处理。
        // 每次 Start 重建，避免上一轮残留的分片状态串到下一条连接。
        // 注意：先建在局部，等 impl_->Start 成功后再发布到成员；若 Start 失败
        // （典型是同一实例重复 Start 返回 AlreadyStarted），旧消费者必须保持
        // 存活——运行中的服务端仍持有它的指针（新连接会调用 NewConnection）。
        auto new_consumer = std::make_unique<protocol::ServerFrameConsumer>();

        if (auto result = impl_->Start(server_name, std::move(callback), new_consumer.get()); !result)
        {
            LOG_ERROR("IpcServer start failed: {}", result.error());
            return Status::Err(result.error().code(), "server start failed: " + result.error().message());
        }
        frame_consumer_ = std::move(new_consumer);
        LOG_INFO("IpcServer started successfully");
        return Status::Ok();
    }

    /** @brief 停止 IPC 服务端，关闭所有客户端连接并释放资源。 */
    void IpcServer::Stop()
    {
        LOG_INFO("IpcServer stopping");
        impl_->Stop();
        frame_consumer_.reset();
        LOG_INFO("IpcServer stopped");
    }

    /**
     * @brief 注册连接断开回调
     *
     * 直接转发给平台实现。允许在 Start() 前后任意时刻注册，也允许传入空函数取消。
     *
     * @param callback 断开回调，参数为被断开连接的 ClientId。
     */
    void IpcServer::SetDisconnectedCallback(ClientDisconnectedCallback callback)
    {
        impl_->SetDisconnectedCallback(std::move(callback));
    }

    /**
     * @brief 注册连接建立回调
     *
     * @param callback 建立回调，参数为新分配的 ClientId。
     */
    void IpcServer::SetConnectedCallback(ClientConnectedCallback callback)
    {
        impl_->SetConnectedCallback(std::move(callback));
    }

    /**
     * @brief 设置服务端参数
     *
     * 保存一份副本供 `GetOptions()` 查询，同时转发给平台实现。
     *
     * @param options 参数集合。
     */
    void IpcServer::SetOptions(const ServerOptions &options)
    {
        options_ = options;
        impl_->SetOptions(options);
    }

    /** @brief 读取当前服务端参数。 */
    ServerOptions IpcServer::GetOptions() const
    {
        return options_;
    }

    /** @brief 读取当前已启动的 I/O worker 数量 */
    uint32_t IpcServer::GetIoWorkerCount() const
    {
        return impl_ ? impl_->GetIoWorkerCount() : 0;
    }

    /** @brief 读取当前已建立（尚未断开）的连接数 */
    size_t IpcServer::GetConnectedClientCount() const
    {
        return impl_ ? impl_->GetConnectedClientCount() : 0;
    }

    /** @brief 服务端当前是否处于监听状态 */
    bool IpcServer::IsListening() const
    {
        return impl_ ? impl_->IsRunning() : false;
    }

    /**
     * @brief 注册对端身份回调
     *
     * @param callback 身份回调，参数为 ClientId 与 PeerCredentials。
     */
    void IpcServer::SetCredentialsCallback(ClientCredentialsCallback callback)
    {
        impl_->SetCredentialsCallback(std::move(callback));
    }

    /** @brief 注册背压回调（转发给平台实现）。 */
    void IpcServer::SetOverloadCallback(ClientOverloadCallback callback)
    {
        impl_->SetOverloadCallback(std::move(callback));
    }

    /** @brief 设置某条连接是否豁免跨连接预算。 */
    bool IpcServer::SetConnectionExempt(const ClientId id, const bool exempt)
    {
        return impl_ ? impl_->SetConnectionExempt(id, exempt) : false;
    }

    /** @brief 读取本服务端实例的跨连接预算快照。 */
    ServerBudgetSnapshot IpcServer::GetBudgetSnapshot() const
    {
        return impl_ ? impl_->GetBudgetSnapshot() : ServerBudgetSnapshot{};
    }

    /**
     * @brief 向指定客户端发送数据。
     *
     * @param id 客户端标识
     * @param data 待发送的数据
     * @return 成功返回 true，失败返回错误信息。
     */
    BoolResult IpcServer::SendToClient(ClientId id, const std::vector<uint8_t> &data)
    {
        LOG_DEBUG("SendToClient: client_id={}, data_size={}", id, data.size());
        if (auto result = impl_->SendToClient(id, data); !result)
        {
            LOG_ERROR("SendToClient failed: client_id={}, error={}", id, result.error());
            return Status::Err(result.error().code(), "send to client failed: " + result.error().message());
        }
        return Status::Ok();
    }
} // namespace tyke
