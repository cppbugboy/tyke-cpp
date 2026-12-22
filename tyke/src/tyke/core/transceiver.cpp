/**
 * @file transceiver.cpp
 * @brief 传输层抽象实现。
 *
 * 生产默认实现委托 common 的传输钩子（`TransportSendBytes*`，由传输层实现）；
 * 提供者可被测试覆盖。
 */

#include "tyke/core/transceiver.h"

#include <mutex>

#include "tyke/common/log_def.h"
#include "tyke/common/transport_hook.h"

namespace tyke
{
    BoolResult DefaultTransceiver::Send(const std::string_view server_name, const std::vector<uint8_t> &request,
                                        const ByteRecvCallback &callback, const uint32_t timeout_ms)
    {
        // 经 common 的传输钩子发出：core 的实现文件不再 include 传输层头。
        return TransportSendBytes(server_name, request, callback, timeout_ms);
    }

    BoolResult DefaultTransceiver::SendAsync(const std::string_view server_name, const std::vector<uint8_t> &request,
                                             const uint32_t timeout_ms)
    {
        return TransportSendBytesAsync(server_name, request, timeout_ms);
    }

    namespace
    {
        /**
         * @brief 保护 TransceiverProvider 全局实例的唯一互斥量。
         */
        std::mutex &ProviderMutex()
        {
            static std::mutex mutex;
            return mutex;
        }

        std::shared_ptr<IpcTransceiver> &InstanceRef()
        {
            static std::shared_ptr<IpcTransceiver> instance = std::make_shared<DefaultTransceiver>();
            return instance;
        }
    } // namespace

    std::shared_ptr<IpcTransceiver> TransceiverProvider::Get()
    {
        std::lock_guard<std::mutex> lock(ProviderMutex());
        return InstanceRef();
    }

    std::shared_ptr<IpcTransceiver> TransceiverProvider::Override(const std::shared_ptr<IpcTransceiver> transceiver)
    {
        std::lock_guard<std::mutex> lock(ProviderMutex());
        auto old = InstanceRef();
        if (transceiver)
        {
            InstanceRef() = transceiver;
        }
        return old;
    }

    void TransceiverProvider::Reset()
    {
        std::lock_guard<std::mutex> lock(ProviderMutex());
        InstanceRef() = std::make_shared<DefaultTransceiver>();
    }
} // namespace tyke
