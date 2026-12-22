/**
 * @file request_stub.h
 * @brief 请求存根声明。管理异步请求的回调函数、Future对象及超时清理。
 * @author Nick
 * @date 2026/04/19
 *
 * 现在 `IpcServer` 的断开回调里可以调 `stub::DeleteByOwner(cid)` 一次性回收。
 */

#pragma once

#include <chrono>
#include <cstdint>
#include <functional>
#include <future>
#include <string>

#include "tyke/common/tyke_export.h"
#include "tyke/core/response.h"

namespace tyke::stub
{
    /**
     * @brief stub 条目归属
     */
    using StubOwner = ClientId;

    /// @brief 表示"无归属"的哨兵值（进程级条目）。
    constexpr StubOwner kNoOwner = 0;

    /** @brief 注册异步等待的 future。当响应到达时通过 promise 传递结果。
     * @param uuid 用于匹配响应的消息UUID。
     * @param promise 用于设置异步结果的 promise。
     * @param timeout_ms 超时时间(毫秒)，超时后自动清理。
     * @param owner 归属，默认 kNoOwner 表示进程级、不随连接断开回收。
     */
    TYKE_API void AddFuture(const std::string &uuid, std::promise<Response> &promise,
                            uint32_t timeout_ms = kDefaultStubTimeoutMs, StubOwner owner = kNoOwner);

    /** @brief 设置 future 的结果。响应到达时调用，匹配 uuid 并 set_value。 */
    TYKE_API void SetFuture(Response response);

    /** @brief 删除指定 uuid 的 future 条目。 */
    TYKE_API void DeleteFuture(const std::string &uuid);

    /** @brief 清理所有已超时的 future 条目。 */
    TYKE_API void CleanupExpiredFutures();

    /** @brief 注册异步回调函数。响应到达时执行回调。
     * @param msg_uuid 用于匹配响应的消息UUID。
     * @param func 响应处理回调函数。
     * @param timeout_ms 超时时间(毫秒)，超时后自动清理。
     * @param owner 归属，默认 kNoOwner 表示进程级、不随连接断开回收。
     */
    TYKE_API void AddFunc(const std::string &msg_uuid, const std::function<void(const Response &)> &func,
                          uint32_t timeout_ms = kDefaultStubTimeoutMs, StubOwner owner = kNoOwner);

    /** @brief 执行匹配的回调函数。响应到达时调用，匹配 msg_uuid 并执行回调。 */
    TYKE_API void ExecFunc(const Response &response);

    /** @brief 删除指定 msg_uuid 的回调条目。 */
    TYKE_API void DeleteFunc(const std::string &msg_uuid);

    /** @brief 清理所有已超时的回调条目。 */
    TYKE_API void CleanupExpiredFuncs();

    /**
     * @brief 批量回收某个归属下的全部 stub 条目
     *
     * 在服务端的"连接断开"回调里调用即可一次性释放该连接留下的
     * promise 与回调闭包，而不必等它们各自超时。
     *
     * @param owner 归属标识（通常为 ClientId）。
     * @return 被回收的条目总数（future + func）。
     *
     * @note 对 future 条目，回收时会把 promise 以 `kPeerDisconnected`
     *       状态 set_value，让等待方立刻解除阻塞——而不是静默丢弃导致
     *       `future.get()` 永远等下去
     */
    TYKE_API size_t DeleteByOwner(StubOwner owner);

    /** @brief 当前 stub 条目总数（诊断/测试用）。 */
    TYKE_API size_t PendingCount();

    /** @brief 某个归属下的 stub 条目数（诊断/测试用）。 */
    TYKE_API size_t PendingCountByOwner(StubOwner owner);
} // namespace tyke::stub
