/**
 * @file transceiver.h
 * @brief 传输层抽象。
 *
 * 将"向指定 UUID 发送请求/响应字节"从全局单例 IpcClient 中解耦为可注入接口：
 * - 生产实现：DefaultTransceiver（内部委托 IpcClient 静态方法）
 * - 测试实现：可注入内存/模拟传输，避免测试真实启动线程池+IPC server
 *
 * Request::EncodeAndSend / Response::Send / Response::SendAsync 通过
 * TransceiverProvider::Get() 获取当前传输实例；默认使用 DefaultTransceiver，
 * 测试可通过 TransceiverProvider::Override() 临时替换。
 */

#pragma once

#include "tyke/common/tyke_export.h"

#include <functional>
#include <memory>
#include <string_view>
#include <vector>

#include "tyke/common/transport_hook.h"
#include "tyke/common/tyke_def.h"

namespace tyke
{
    /**
     * @brief 传输层抽象接口。
     *
     * 只包含 core 实际使用的方法：
     * - Send: 同步请求-响应（回调返回 true 表示收到完整响应，结束读循环）
     * - SendAsync: 即发即弃
     *
     * 批量发送（IpcClient::SendBatch）是 ipc 层的用户 API，core 从不发起
     * 批量请求，因此不在本接口内。
     */
    class TYKE_API IpcTransceiver
    {
    public:
        virtual ~IpcTransceiver() = default;

        /** @brief 同步发送并等待响应。 */
        virtual BoolResult Send(std::string_view server_name, const std::vector<uint8_t> &request,
                                const ByteRecvCallback &callback,
                                uint32_t timeout_ms = kDefaultTransportTimeoutMs) = 0;

        /** @brief 异步即发即弃发送。 */
        virtual BoolResult SendAsync(std::string_view server_name, const std::vector<uint8_t> &request,
                                     uint32_t timeout_ms = kDefaultTransportTimeoutMs) = 0;
    };

    /**
     * @brief 默认生产实现，委托 IpcClient 静态方法。
     */
    class TYKE_API DefaultTransceiver final : public IpcTransceiver
    {
    public:
        /// @brief 同步发送，阻塞等待对端响应并交给 callback；超时或失败返回错误。
        BoolResult Send(std::string_view server_name, const std::vector<uint8_t> &request,
                        const ByteRecvCallback &callback,
                        uint32_t timeout_ms) override;

        /// @brief 异步即发即弃发送（不等待响应）。
        BoolResult SendAsync(std::string_view server_name, const std::vector<uint8_t> &request,
                             uint32_t timeout_ms) override;
    };

    /**
     * @brief 传输实例提供者（可注入）。
     *
     * 持有当前 IpcTransceiver 的 shared_ptr。默认指向 DefaultTransceiver。
     * Override() 用于测试注入；Reset() 恢复默认。
     */
    class TYKE_API TransceiverProvider
    {
    public:
        /** @brief 获取当前传输实例（线程安全）。 */
        static std::shared_ptr<IpcTransceiver> Get();

        /** @brief 覆盖当前传输实例（测试注入用）。返回旧实例。 */
        static std::shared_ptr<IpcTransceiver> Override(std::shared_ptr<IpcTransceiver> transceiver);

        /** @brief 恢复默认生产实现。 */
        static void Reset();

    private:
    };
} // namespace tyke
