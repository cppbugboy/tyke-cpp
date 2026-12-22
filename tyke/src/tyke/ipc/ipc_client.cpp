/**
 * @file ipc_client.cpp
 * @brief IPC 客户端实现。IpcConnection 封装单连接生命周期，IpcClient 提供 Send/SendAsync 静态方法。
 *
 * Send 为同步请求-响应模式（获取连接 -> 写入 -> 读循环 -> 归还/销毁连接）。
 * SendAsync 为即发即弃模式（获取连接 -> 写入 -> 立即归还连接以复用）。
 *
 * @author Nick
 * @date 2026/04/19
 */

#include "tyke/ipc/ipc_client.h"

#include "tyke/common/log_def.h"
#include "tyke/ipc/connection_pool_factory.h"
#include "tyke/protocol/frame.h"
#include "tyke/ipc/ipc_internal_platform.h"
#include "tyke/protocol/frame_consumer.h"

namespace tyke
{
    /** @brief 构造连接，创建平台实现对象。 */
    IpcConnection::IpcConnection() : impl_(CreateClientConnectionImpl())
    {
        LOG_DEBUG("IpcConnection constructed");
    }

    /** @brief 析构时关闭连接。 */
    IpcConnection::~IpcConnection()
    {
        Close();
        LOG_DEBUG("IpcConnection destructed");
    }

    /**
     * @brief 连接到指定服务端。
     *
     * @param server_name 服务端名称
     * @param timeout_ms 连接超时（毫秒）
     * @param rw_timeout_ms 读写超时（毫秒）
     * @return 成功返回 true，失败返回错误信息。
     */
    BoolResult IpcConnection::Connect(std::string_view server_name, uint32_t timeout_ms, const uint32_t rw_timeout_ms)
    {
        LOG_DEBUG("Connecting to server: server_name={}, timeout={}ms", server_name, timeout_ms);
        if (auto result = impl_->Connect(server_name, timeout_ms, rw_timeout_ms); !result)
        {
            LOG_ERROR("Connect failed: {}", result.error());
            // 分类码由底层平台实现给出（若能归因）；这里保留可读消息前缀。
            return Status::Err(Error{result.error().code(),
                                     "connect failed: " + result.error().message()});
        }
        LOG_DEBUG("Connected to server: {}", server_name);
        return Status::Ok();
    }

    /**
     * @brief 向连接写入数据。
     *
     * 内部处理大消息的分片（> kFragmentChunkSize 时自动分片）。
     *
     * @param data 数据指针
     * @param size 数据大小
     * @param timeout_ms 超时（毫秒）
     * @return 成功返回 true，失败返回错误信息。
     */
    BoolResult IpcConnection::Write(const void *data, size_t size, uint32_t timeout_ms)
    {
        LOG_DEBUG("Write: size={}, timeout={}ms", size, timeout_ms);
        if (auto result = impl_->Write(data, size, timeout_ms); !result)
        {
            LOG_ERROR("Write failed: {}", result.error());
            return Status::Err(Error{result.error().code(),
                                     "write failed: " + result.error().message()});
        }
        return Status::Ok();
    }

    /** @brief 写入一段已构建好的传输帧，不再封帧（用于批量帧等原始传输）。 */
    BoolResult IpcConnection::WriteFrame(const void *data, size_t size, uint32_t timeout_ms)
    {
        LOG_DEBUG("WriteFrame: size={}, timeout={}ms", size, timeout_ms);
        if (auto result = impl_->WriteFrame(data, size, timeout_ms); !result)
        {
            LOG_ERROR("WriteFrame failed: {}", result.error());
            return Status::Err(Error{result.error().code(),
                                     "write frame failed: " + result.error().message()});
        }
        return Status::Ok();
    }

    /**
     * @brief 进入读循环，持续读取并调用回调直到回调返回 true 或连接关闭。
     *
     * @param callback 接收数据的回调，返回 true 表示完成并退出循环
     * @param timeout_ms 读写超时（毫秒）
     * @return 成功返回 true，失败返回错误信息。
     */
    ReadLoopResult IpcConnection::ReadLoop(const ClientRecvDataCallback &callback, uint32_t timeout_ms)
    {
        LOG_DEBUG("ReadLoop: timeout={}ms", timeout_ms);
        // 客户端帧消费者是进程级无状态实现；**协议状态**（半帧/分片重组）
        // 由平台实现按连接持有，因此跨 ReadLoop 调用不会丢进度。
        static protocol::ClientFrameConsumer consumer;
        const auto result = impl_->ReadLoop(callback, timeout_ms, &consumer);
        if (result.status() != ReadLoopStatus::kStoppedByCallback)
        {
            if (result.IsPeerClosed() || result.IsClosedByLocal())
            {
                LOG_INFO("ReadLoop ended: {} ({})", result.StatusName(), result.error());
            }
            else
            {
                LOG_ERROR("ReadLoop failed: {} ({})", result.StatusName(), result.error());
            }
        }
        // 直接透传：status 已经带上原因，error() 已是可读文本。
        return result;
    }

    /** @brief 关闭连接并释放平台资源。 */
    void IpcConnection::Close()
    {
        LOG_DEBUG("Closing connection");
        impl_->Close();
    }

    /** @brief 检查连接是否有效（管道/套接字句柄是否有效）。 */
    bool IpcConnection::IsValid() const
    {
        return impl_->IsValid();
    }

    /**
     * @brief 同步发送请求并等待响应。
     *
     * 从连接池获取连接 -> 写入请求 -> 读循环等待响应（回调解析） -> 释放连接。
     * 若写入或读取失败，连接标记为需重连（Release with should_reconnect=true）。
     *
     * @param server_name 目标服务端名称
     * @param request 请求数据
     * @param callback 接收响应数据的回调（返回 true 表示完成）
     * @param timeout_ms 超时（毫秒）
     * @return 成功返回 true，失败返回错误信息。
     */
    BoolResult IpcClient::Send(std::string_view server_name, const std::vector<uint8_t> &request,
                               const ClientRecvDataCallback &callback, const uint32_t timeout_ms)
    {
        LOG_DEBUG("IpcClient::Send: server_name={}, request_size={} bytes", server_name, request.size());

        // 同步 Send 使用"每请求独立短连接"，不从连接池复用。
        //
        // 连接池的语义是"连接可复用"，而同步 Send 的语义是"写入 -> 读到一条
        // 响应 -> 完成"。两者叠加时，只要某次 ReadLoop 提前返回（超时、回调
        // 返回 true 时缓冲里还有后续字节），残留字节就留在池中那条连接的
        // plain_buf_ 里，下一次 Acquire 复用时会先读到它，返回的响应就会
        // 串到前一条请求的数据上。
        //
        // 让同步路径使用**独占连接**，读完立即关闭，保证"连接上不存在任何
        // 前序残留"。代价是每请求一次 CreateFile/connect。异步/即发即弃路径
        // （SendAsync/SendBatch）语义本就是不读响应，继续复用连接池不受影响。
        IpcConnection conn;
        if (auto connect_result = conn.Connect(server_name, timeout_ms, timeout_ms); !connect_result)
        {
            LOG_ERROR("IpcClient::Send connect failed: {}", connect_result.error());
            return Status::Err(Error{InternalErrorCode::kConnectFailed,
                                     "send: " + connect_result.error().message()});
        }

        // 独占连接上不存在残留，因此可以放心用"读到一条即返回"的读循环。
        struct ConnectionGuard
        {
            IpcConnection &c;
            ~ConnectionGuard() { c.Close(); }
        } guard{conn};

        if (auto write_result = conn.Write(request.data(), request.size(), timeout_ms); !write_result)
        {
            LOG_ERROR("IpcClient::Send write failed: {}", write_result.error());
            return Status::Err(Error{InternalErrorCode::kWriteFailed,
                                     "send: " + write_result.error().message()});
        }

        if (auto read_result = conn.ReadLoop(callback, timeout_ms);
            read_result.status() != ReadLoopStatus::kStoppedByCallback)
        {
            LOG_ERROR("IpcClient::Send read failed: {}", read_result.error());
            // 把读循环的结束原因映射成传输错误码，调用方可据此决定是否重试。
            const auto code = read_result.status() == ReadLoopStatus::kTimeout
                                  ? InternalErrorCode::kReadTimeout
                                  : (read_result.IsPeerClosed() ? InternalErrorCode::kPeerClosed
                                                                : InternalErrorCode::kProtocolError);
            return Status::Err(Error{code, "send: " + read_result.error()});
        }

        LOG_DEBUG("IpcClient::Send completed successfully");
        return Status::Ok();
    }

    /**
     * @brief 异步即发即弃发送请求。
     *
     * 从连接池获取连接 -> 写入请求 -> 立即归还连接以复用。
     * 异步响应由高层 stub/ResponseRouter 机制处理。
     *
     * @param server_name 目标服务端名称
     * @param request 请求数据
     * @param timeout_ms 写入超时（毫秒）
     * @return 成功返回 true，失败返回错误信息。
     */
    BoolResult IpcClient::SendAsync(std::string_view server_name, const std::vector<uint8_t> &request,
                                    const uint32_t timeout_ms)
    {
        LOG_DEBUG("IpcClient::SendAsync: server_name={}, request_size={} bytes", server_name, request.size());

        const auto pool  = GetGlobalConnectionPoolFactory().GetPool(std::string(server_name));
        auto conn_result = pool->Acquire();
        if (!conn_result)
        {
            LOG_ERROR("IpcClient::SendAsync acquire connection failed: {}", conn_result.error());
            return Status::Err("send async: " + conn_result.error().message());
        }

        auto &conn = *conn_result.value();

        if (auto write_result = conn.Write(request.data(), request.size(), timeout_ms); !write_result)
        {
            LOG_ERROR("IpcClient::SendAsync write failed: {}", write_result.error());
            // release() 是把所有权从 PooledConnection 转交给 ConnectionPool::Release
            // 的必要一步：不先断开删除器，unique_ptr 析构时会再归还一次。
            // NOLINTNEXTLINE(bugprone-unused-return-value)
            conn_result.value().release();
            pool->Release(&conn, true);
            return Status::Err("send async: write failed");
        }

        // 成功路径显式归还连接以复用。
        // SendAsync 语义为"即发即弃"，异步响应由高层 stub/ResponseRouter 机制处理，
        // 连接可安全复用。
        // NOLINTNEXTLINE(bugprone-unused-return-value)
        conn_result.value().release();
        pool->Release(&conn, false);

        LOG_DEBUG("IpcClient::SendAsync completed successfully");
        return Status::Ok();
    }

    BoolResult IpcClient::SendBatch(std::string_view server_name, const std::vector<std::vector<uint8_t>> &requests,
                                    const uint32_t timeout_ms)
    {
        LOG_DEBUG("IpcClient::SendBatch: server_name={}, batch_count={}", server_name, requests.size());
        if (requests.empty())
        {
            return Status::Err("send batch: empty request list");
        }

        // 构建批量帧载荷 + 帧。
        std::vector<uint8_t> batch_payload;
        if (!frame::FrameParser::BuildBatchPayload(requests, batch_payload))
        {
            LOG_ERROR("IpcClient::SendBatch BuildBatchPayload failed");
            return Status::Err("send batch: build batch payload failed");
        }
        auto frame = frame::FrameParser::BuildFrame(frame::kMsgBatch, batch_payload);

        const auto pool  = GetGlobalConnectionPoolFactory().GetPool(std::string(server_name));
        auto conn_result = pool->Acquire();
        if (!conn_result)
        {
            LOG_ERROR("IpcClient::SendBatch acquire connection failed: {}", conn_result.error());
            return Status::Err("send batch: " + conn_result.error().message());
        }

        auto &conn = *conn_result.value();
        // 用 WriteFrame 直接写批量帧本身（不经 Write 再封一层 MsgData 帧），
        // 否则服务端收到的是内容为批量帧字节的普通数据帧而非 kMsgBatch 帧。
        const auto write_result = conn.WriteFrame(frame.data(), frame.size(), timeout_ms);
        if (!write_result)
        {
            LOG_ERROR("IpcClient::SendBatch write failed: {}", write_result.error());
            // release() 把所有权转交给 ConnectionPool::Release，见 SendAsync 同名说明。
            // NOLINTNEXTLINE(bugprone-unused-return-value)
            conn_result.value().release();
            pool->Release(&conn, true);
            return Status::Err("send batch: " + write_result.error().message());
        }

        // 即发即弃：写完后归还连接复用。
        // NOLINTNEXTLINE(bugprone-unused-return-value)
        conn_result.value().release();
        pool->Release(&conn, false);

        LOG_DEBUG("IpcClient::SendBatch completed successfully");
        return Status::Ok();
    }
} // namespace tyke
