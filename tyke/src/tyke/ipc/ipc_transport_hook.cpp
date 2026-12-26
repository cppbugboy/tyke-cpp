/**
 * @file ipc_transport_hook.cpp
 * @brief 传输层对 common 钩子的实现（业务层 → 传输能力的单向接缝）。
 *
 * @details
 * `tyke/common/transport_hook.h` 只声明"发一段字节"与"读连接数"，实现在这里：
 * 一旦最终产物链接了传输层，core 就能直接调用；只链接 core 而不链接传输层
 * 会在**链接期**报 undefined reference，而不是运行期静默失效。
 *
 * 这里刻意不做任何协议处理：入参就是已编码好的协议字节，出参就是原始字节，
 * 分帧/分片/批量全部由 protocol 层与上层消费。
 */

#include "tyke/common/transport_hook.h"

#include "tyke/ipc/ipc_budget.h"
#include "tyke/ipc/ipc_client.h"
#include "tyke/ipc/ipc_server.h"

namespace tyke
{
    BoolResult TransportSendBytes(const std::string_view server_name, const std::vector<uint8_t> &request,
                                  const ByteRecvCallback &callback, const uint32_t timeout_ms)
    {
        return IpcClient::Send(server_name, request, callback, timeout_ms);
    }

    BoolResult TransportSendBytesAsync(const std::string_view server_name, const std::vector<uint8_t> &request,
                                       const uint32_t timeout_ms)
    {
        return IpcClient::SendAsync(server_name, request, timeout_ms);
    }

    int64_t TransportConnectedClients()
    {
        return static_cast<int64_t>(GetGlobalIpcServer().GetConnectedClientCount());
    }

    void TransportWakeDeferredDispatch() noexcept
    {
        WakeDeferredDispatch();
    }

    bool TransportHasDeferredDispatch() noexcept
    {
        return HasDeferredDispatch();
    }
} // namespace tyke
