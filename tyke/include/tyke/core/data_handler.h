/**
 * @file data_handler.h
 * @brief 数据处理器声明。解析IPC数据包并通过路由分发到相应处理器。
 * @author Nick
 * @date 2026/04/19
 */

#pragma once

#include <functional>
#include <string>
#include <vector>

#include "tyke/common/tyke_export.h"
#include "tyke/core/request.h"

namespace tyke::data_handler
{
    /** @brief 全局事件处理回调：收到 kEvent（发布/订阅事件推送）时调用。
     * @param topic 事件主题
     * @param content 事件内容
     */
    using EventHandler = std::function<void(const std::string &topic, const std::vector<uint8_t> &content)>;

    /** @brief 设置全局事件处理器。传入空函数可取消注册。
     *
     * 全局处理器只承担"兜底"：某个 topic 若通过 `SubscribeEventHandler()`
     * 注册了专属处理器，该 topic 的事件**只**投递给专属处理器。
     */
    TYKE_API void SetGlobalEventHandler(EventHandler handler);

    /**
     * @brief 为指定 topic 注册事件处理器（与 Go 侧 `SubscribeEventHandler` 同构）。
     *
     * 语义：
     * - 精确匹配 topic（pubsub 本身不支持通配符，此处也不做前缀/正则匹配）；
     * - 同一 topic 重复注册覆盖旧处理器；
     * - 空函数等价于 `UnsubscribeEventHandler()`；
     * - 空 topic 被忽略并记 WARN 日志。
     *
     * @note 处理器在**每连接串行派发**的线程里同步调用（与业务请求处理器
     *       同一约束）：不要在里面做长阻塞操作，否则会堵住该连接后续消息。
     *
     * @param topic 事件主题。
     * @param handler 处理函数；传空函数表示注销。
     */
    TYKE_API void SubscribeEventHandler(const std::string &topic, EventHandler handler);

    /// @brief 注销指定 topic 的专属处理器；之后该 topic 回落到全局处理器。
    TYKE_API void UnsubscribeEventHandler(const std::string &topic);

    /**
     * @brief 返回处理某 topic 事件时应调用的处理器。
     *
     * 有专属处理器则返回它，否则返回全局处理器。两者都可能为空函数
     * （表示"没有处理器，事件应被丢弃并记日志"）。
     */
    TYKE_API EventHandler EventHandlerFor(const std::string &topic);

    /**
     * @brief 背压回复：把一条因队列超限而未被派发的原始消息，回一条
     *        StatusCode::kOverloaded 响应
     *
     * 注册给 `IpcServer::SetOverloadCallback` 使用。函数内部解析原始消息的
     * 协议头与元数据，按请求类型回对应的响应类型（kResponse /
     * kResponseAsync*），保证对端能收到"过载可重试"而不是被断开。
     *
     * @param client_id 被压的连接
     * @param raw_msg 原始逻辑消息字节（28B 头 + 元数据 + 内容）
     * @param send 同步回包用的发送函数（框架注入，通常是 IpcServer::SendToClient）
     *
     * @note 对响应/订阅/事件类消息不回包（避免回声风暴），只记日志。
     * @note 元数据拿不到 msg_uuid 时无法配对，也放弃回包。
     */
    TYKE_API void ReplyOverloaded(ClientId client_id, const std::vector<uint8_t> &raw_msg,
                                  const SendDataHandler &send);

    /** @brief IPC数据回调入口。解析并解码原始数据包，分流到请求/响应处理。
     * @param client_id 发送方客户端ID。
     * @param data_vec 原始字节流。
     * @param send_data_handler 发送数据的回调函数。
     * @return 显式消费结果（Incomplete 等更多数据 / Discard 丢弃 / Consumed(n) 消费 n 字节）。
     */
    TYKE_API ConsumeResult DataCallback(ClientId client_id, const std::vector<uint8_t> &data_vec,
                                        const SendDataHandler &send_data_handler);

    /** @brief 处理同步请求：通过分发器路由到对应的控制器和过滤器链。
     * @param request 已解码的请求对象。
     * @param client_id 请求方客户端ID。
     * @param send_data_handler 用于发送响应的回调函数。
     */
    TYKE_API void RequestHandler(Request &request, ClientId client_id, const SendDataHandler &send_data_handler);

    /** @brief 处理异步请求：通过分发器路由到对应的异步处理器。
     * @param request 已解码的请求对象。
     */
    TYKE_API void RequestHandlerAsync(Request &request);

    /** @brief 处理响应：匹配并触发等待的异步回调或future。
     * @param response 已解码的响应对象。
     */
    TYKE_API void ResponseHandler(Response response);

    /** @brief 处理发布/订阅订阅/取消请求：更新全局订阅表，并回发结果。
     * @param request 已解码的请求对象。
     * @param client_id 订阅方客户端ID。
     * @param msg_type kSubscribe 或 kUnsubscribe。
     * @param send_data_handler 用于回发确认的发送回调。
     */
    TYKE_API void PubSubHandler(Request &request, ClientId client_id, MessageType msg_type,
                                const SendDataHandler &send_data_handler);

    /** @brief 处理发布请求：向该主题的所有订阅者广播一条 kEvent 消息。
     * @param request 已解码的请求对象（含 topic 与内容）。
     * @param send_data_handler 用于向各订阅者推送事件的发送回调。
     */
    TYKE_API void PublishHandler(Request &request, const SendDataHandler &send_data_handler);
} // namespace tyke::data_handler
