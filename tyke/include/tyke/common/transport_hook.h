/**
 * @file transport_hook.h
 * @brief 业务层访问传输能力的**单向钩子**（由传输层实现）。
 *
 * @section why 为什么要这一个头
 *
 * 业务层（core）需要"把一段已编码好的字节发出去"，但它不该知道传输层是
 * 命名管道、AF_UNIX 还是别的什么，也不该 include 传输层的实现头。因此在
 * common 声明两个自由函数，由传输层（`src/tyke/ipc/ipc_transport_hook.cpp`）
 * 提供实现：
 *
 *   core  ──引用符号──▶  common 的声明  ◀──提供实现──  ipc(传输层)
 *
 * 依赖方向因此是单向的（core 只 include common），链接期由最终产物把两边
 * 接上；如果使用方只链接 core 而没有链接传输实现，会在链接期得到明确的
 * "undefined reference"，而不是运行期的悬空指针或静默回退。
 *
 * @note 这两个函数是**内部接缝**，不是公开 API：宿主请用
 *       `IpcClient::Send/SendAsync` 或 `core::Request::Send`。
 */

#pragma once

#include <cstdint>
#include <functional>
#include <string_view>
#include <vector>

#include "tyke/common/result.h"
#include "tyke/common/tyke_export.h"

namespace tyke
{
    /**
     * @brief 传输层默认超时（毫秒）：连接建立、单次读写、同步请求的默认值。
     *
     * 单一来源：`kIpcDefaultTimeoutMs`（传输层别名）与 core 的默认参数都引用它，
     * 避免"业务层写死 5000、传输层改成 3000"这类漂移。
     */
    constexpr uint32_t kDefaultTransportTimeoutMs = 5000;

    /// @brief 逐帧接收回调：返回 true 表示"收到想要的响应，可以停止读取"。
    using ByteRecvCallback = std::function<bool(const std::vector<uint8_t> &)>;

    /**
     * @brief 同步发送一段协议字节并等待响应（实现见传输层）。
     *
     * @param server_name 服务名
     * @param request 已编码的协议字节
     * @param callback 收到完整响应时调用；返回 true 停止读取
     * @param timeout_ms 超时
     */
    TYKE_API BoolResult TransportSendBytes(std::string_view server_name, const std::vector<uint8_t> &request,
                                           const ByteRecvCallback &callback, uint32_t timeout_ms);

    /**
     * @brief 异步即发即弃发送（实现见传输层）。
     */
    TYKE_API BoolResult TransportSendBytesAsync(std::string_view server_name, const std::vector<uint8_t> &request,
                                                uint32_t timeout_ms);

    /**
     * @brief 当前已建立连接数（实现见传输层）。
     *
     * 供 `core::CollectMetrics()` 采集 `connected_clients`：指标层因此不必
     * 引用 `IpcServer` 类型。没有传输实现时返回 0（不抛、不阻塞）。
     */
    TYKE_API int64_t TransportConnectedClients();

    /**
     * @brief 尝试重新投递一条因线程池拒绝而被推迟的派发排空任务（不抛、不阻塞）。
     *
     * 供线程池在每完成一个任务后调用（单次 O(1) 尝试），避免把 worker 变成
     * 调度循环，也不需要轮询线程。
     */
    TYKE_API void TransportWakeDeferredDispatch() noexcept;

    /**
     * @brief 是否仍有被推迟的派发排空任务待唤醒。
     *
     * 供 Windows IOCP worker 决定使用有限等待（超时后调用上面的唤醒函数），
     * 避免空闲时忙等。
     */
    [[nodiscard]] TYKE_API bool TransportHasDeferredDispatch() noexcept;
} // namespace tyke
