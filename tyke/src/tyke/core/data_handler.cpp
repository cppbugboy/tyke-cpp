/**
 * @file data_handler.cpp
 * @brief 数据处理器实现。接收 IPC 层解析后的原始数据，按消息类型分发到同步/异步请求处理器或响应处理器。
 * @author Nick
 * @date 2026/04/17
 */

#include "tyke/core/data_handler.h"

#include <cstring>
#include <mutex>
#include <nlohmann/json.hpp>
#include <unordered_map>

#include "tyke/common/log_def.h"
#include "tyke/component/timing_wheel.h"
#include "tyke/core/context_factory.h"
#include "tyke/core/data_proc.h"
#include "tyke/core/dispatcher.h"
#include "tyke/core/pubsub.h"
#include "tyke/core/request.h"
#include "tyke/core/request_stub.h"
#include "tyke/core/response.h"

namespace tyke::data_handler
{
    namespace
    {
        // 全局事件处理器（收到 kEvent 时调用）与按 topic 的专属处理器，线程安全。
        //
        // 两者共用同一把锁：kEvent 派发时要"topic 优先、全局兜底"地做一次
        // 一致判定（见 EventHandlerFor），分开加锁反而需要额外约定锁序。
        std::mutex g_event_handler_mutex;
        EventHandler g_event_handler;
        std::unordered_map<std::string, EventHandler> g_topic_event_handlers;

        /**
         * @brief 请求处理超时（毫秒）：元数据里的 0 视为"未设置"，回落到默认值。
         */
        uint64_t EffectiveTimeoutMs(const Request &request)
        {
            const auto timeout = request.GetTimeout();
            return timeout == 0 ? static_cast<uint64_t>(kDefaultTimeoutMs) : timeout;
        }

        /**
         * @brief 把请求类型映射为对应的响应类型。
         *
         * 只有"请求方向"才有可供配对的响应类型；响应 / 订阅 / 事件一律返回
         * kNone，调用方据此放弃回包（避免回声风暴）。
         */
        MessageType ReplyTypeFor(const MessageType request_type) noexcept
        {
            switch (request_type)
            {
                case MessageType::kRequest:
                    return MessageType::kResponse;
                case MessageType::kRequestAsync:
                    return MessageType::kResponseAsync;
                case MessageType::kRequestAsyncFunc:
                    return MessageType::kResponseAsyncFunc;
                case MessageType::kRequestAsyncFuture:
                    return MessageType::kResponseAsyncFuture;
                default:
                    return MessageType::kNone;
            }
        }

        /**
         * @brief 一条"尽力而为"的错误响应：配对 msg_uuid、按请求类型回对应响应。
         *
         * 版本不匹配与背压过载两个路径共用它。共同点是：
         * - 元数据段始终是 JSON，因此总能尽力解出 msg_uuid / async_uuid；
         * - 只对请求方向回包；
         * - 回包失败只记日志（对端可能已经断开）。
         *
         * @param client_id 触发这次调用的连接
         * @param request_type 原始消息的请求类型
         * @param metadata_json 元数据 JSON（可为空）
         * @param status 回包携带的状态码
         * @param reason 回包携带的原因文本
         * @param send 同步方向回包用的发送函数（可为空）
         * @param log_tag 日志前缀，用于区分调用来源
         */
        void ReplyErrorTo(const ClientId client_id, const MessageType request_type,
                          const std::string &metadata_json, const StatusCode status,
                          const std::string &reason, const SendDataHandler &send, const char *log_tag)
        {
            const auto reply_type = ReplyTypeFor(request_type);
            if (reply_type == MessageType::kNone)
            {
                LOG_WARN("{}: non-request type {}; not replying", log_tag,
                         static_cast<int>(request_type));
                return;
            }

            std::string msg_uuid;
            std::string async_uuid;
            if (!metadata_json.empty())
            {
                try
                {
                    const auto json = nlohmann::json::parse(metadata_json);
                    if (json.contains("msg_uuid") && json["msg_uuid"].is_string())
                    {
                        msg_uuid = json["msg_uuid"].get<std::string>();
                    }
                    if (json.contains("async_uuid") && json["async_uuid"].is_string())
                    {
                        async_uuid = json["async_uuid"].get<std::string>();
                    }
                }
                catch (const std::exception &e)
                {
                    LOG_WARN("{}: metadata is not parseable ({}), cannot correlate", log_tag, e.what());
                }
            }
            if (msg_uuid.empty())
            {
                LOG_WARN("{}: no msg_uuid in metadata, cannot send a correlated reply", log_tag);
                return;
            }

            auto response = Response::Acquire();
            response->SetMessageType(reply_type).SetMsgUuid(msg_uuid).SetResult(status, reason);

            if (reply_type == MessageType::kResponse)
            {
                if (!send)
                {
                    LOG_WARN("{}: no send handler, dropping sync reply", log_tag);
                    return;
                }
                response->SetClientId(client_id).SetSendDataHandler(send);
                if (auto send_result = response->Send(); !send_result)
                {
                    LOG_WARN("{}: sync reply not delivered: {}", log_tag, send_result.error());
                }
                return;
            }
            if (async_uuid.empty())
            {
                LOG_WARN("{}: async reply has no async_uuid, dropping (msg_uuid={})", log_tag, msg_uuid);
                return;
            }
            response->SetAsyncUuid(async_uuid);
            if (auto send_result = response->SendAsync(); !send_result)
            {
                LOG_WARN("{}: async reply failed: {}", log_tag, send_result.error());
            }
        }

        /**
         * @brief 版本不兼容时回发一条带 kVersionMismatch 的响应
         *
         * ## 为什么必须回
         *
         * ## 做法
         *
         * 只对"请求方向"回包；响应 / 订阅 / 事件一律不回，避免两端互相回包
         * 形成回声风暴。元数据解不出来（没有 msg_uuid）时降级为"只记日志"，
         * 因为回一条对不上号的响应对调用方毫无价值。
         *
         * @param header 已解析的协议头（含对端版本号）
         * @param metadata 元数据 JSON（可为空串）
         * @param client_id 触发这次调用的连接
         * @param send_data_handler 同步方向回包用
         */
        void ReplyVersionMismatch(const ProtocolHeader &header, const std::string &metadata,
                                  const ClientId client_id, const SendDataHandler &send_data_handler)
        {
            const auto peer_version = GetProtocolVersion(header.reserved);
            if (ReplyTypeFor(header.msg_type) == MessageType::kNone)
            {
                LOG_WARN("Protocol version mismatch from peer v{} on non-request type {}; not replying",
                         peer_version, static_cast<int>(header.msg_type));
                return;
            }
            ReplyErrorTo(client_id, header.msg_type, metadata, StatusCode::kVersionMismatch,
                         "protocol version mismatch: peer v" + std::to_string(peer_version) + ", local v" +
                             std::to_string(kProtocolVersion),
                         send_data_handler, "version-mismatch reply");
        }

        /**
         * @brief 从原始报文里截取元数据 JSON 段
         *
         * 回包时需要用原始元数据里的 msg_uuid 做配对。Request 对象没有暴露
         * 元数据的 JSON 序列化入口（它面向字段访问），因此这里直接从报文按
         * 头部声明长度截取。
         */
        std::string RawMetadata(const std::vector<uint8_t> &raw_msg, const ProtocolHeader &header)
        {
            const auto declared = static_cast<size_t>(header.metadata_len);
            if (declared == 0 || sizeof(ProtocolHeader) + declared > raw_msg.size())
            {
                return {};
            }
            return std::string(reinterpret_cast<const char *>(raw_msg.data() + sizeof(ProtocolHeader)), declared);
        }

    } // namespace

    void SetGlobalEventHandler(EventHandler handler)
    {
        std::lock_guard<std::mutex> lock(g_event_handler_mutex);
        g_event_handler = std::move(handler);
    }

    void SubscribeEventHandler(const std::string &topic, EventHandler handler)
    {
        if (topic.empty())
        {
            LOG_WARN("SubscribeEventHandler ignored: empty topic");
            return;
        }
        std::lock_guard<std::mutex> lock(g_event_handler_mutex);
        if (!handler)
        {
            g_topic_event_handlers.erase(topic);
            return;
        }
        g_topic_event_handlers[topic] = std::move(handler);
    }

    void UnsubscribeEventHandler(const std::string &topic)
    {
        std::lock_guard<std::mutex> lock(g_event_handler_mutex);
        g_topic_event_handlers.erase(topic);
    }

    EventHandler EventHandlerFor(const std::string &topic)
    {
        std::lock_guard<std::mutex> lock(g_event_handler_mutex);
        if (const auto it = g_topic_event_handlers.find(topic); it != g_topic_event_handlers.end())
        {
            return it->second;
        }
        return g_event_handler;
    }

    /**
     * @brief IPC 数据回调入口。
     *
     * 从 IPC 层接收原始数据，解析协议头判定消息类型，然后路由到相应的处理器。
     *
     * 消息类型路由：
     * - kRequest -> RequestHandler（同步请求-响应模式）
     * - kRequestAsync / kRequestAsyncFunc / kRequestAsyncFuture -> RequestHandlerAsync（异步模式）
     * - kResponseAsync* -> ResponseHandler（异步响应分发）
     *
     * @param client_id 客户端标识
     * @param data_vec 原始数据缓冲区
     * @param send_data_handler 发送数据的回调（服务端用于 Send 响应回客户端）
     * @return 显式消费结果：Incomplete 等更多数据；Discard 丢弃；Consumed(n) 消费 n 字节。
     *
     * @note 数据不足 sizeof(ProtocolHeader) 或魔数不匹配时返回 Discard。
     * @note 解码 kIncomplete 时返回 Incomplete；kInvalid 时返回 Discard（整条消息作废）。
     */
    ConsumeResult DataCallback(const ClientId client_id, const std::vector<uint8_t> &data_vec,
                               const SendDataHandler &send_data_handler)
    {
        try
        {
            LOG_DEBUG("DataCallback invoked, client_id={}, data_size={}", client_id, data_vec.size());

            if (data_vec.size() < sizeof(ProtocolHeader))
            {
                LOG_WARN("Data too short for protocol header, size={}, discarding", data_vec.size());
                return ConsumeResult::Discard();
            }

            ProtocolHeader header;
            if (!DataProc::PeekHeader(data_vec.data(), data_vec.size(), header))
            {
                LOG_WARN("Failed to peek protocol header, size={}, discarding", data_vec.size());
                return ConsumeResult::Discard();
            }

            if (std::memcmp(header.magic, kProtocolMagic, sizeof(header.magic)) != 0)
            {
                LOG_WARN("Protocol magic mismatch, expected=TYKE, discarding {} bytes", data_vec.size());
                return ConsumeResult::Discard();
            }

            // 版本不兼容时**主动回一条 kVersionMismatch 响应**，而不是
            // 静默丢帧让对端等到超时。判断放在这里（解码之前），这样能在
            // 解码失败之前就拿到明确的"版本不兼容"结论，且能按新版本语义
            // 解读长度字段前就把整帧作废。
            if (const auto peer_version = GetProtocolVersion(header.reserved); !IsAcceptableProtocolVersion(peer_version))
            {
                LOG_ERROR("Protocol version mismatch: peer=v{}, local=v{}, replying kVersionMismatch",
                          peer_version, kProtocolVersion);
                std::string metadata;
                if (header.metadata_len > 0 && header.metadata_len <= kMaxMetadataLen &&
                    sizeof(ProtocolHeader) + static_cast<size_t>(header.metadata_len) <= data_vec.size())
                {
                    metadata.assign(reinterpret_cast<const char *>(data_vec.data() + sizeof(ProtocolHeader)),
                                    header.metadata_len);
                }
                ReplyVersionMismatch(header, metadata, client_id, send_data_handler);
                // 整帧作废（长度字段可能按新版本语义解释，不能再信任）。
                return ConsumeResult::Discard();
            }

            LOG_DEBUG("Received message, type={}, metadata_len={}, content_len={}", static_cast<int>(header.msg_type),
                      header.metadata_len, header.content_len);

            switch (header.msg_type)
            {
                case MessageType::kRequest:
                {
                    // 三态解码：只有 kOk 才进入处理；kIncomplete 保留缓冲；
                    // kInvalid 整帧丢弃（`consumed` 只是给 IP 层推进读缓冲用，
                    // 这里返回 Discard 表示"这一整条消息作废"）。
                    const auto tyke_request_ptr      = Request::Acquire();
                    const DecodeResult decode_result = DataProc::DecodeRequest(data_vec, *tyke_request_ptr);
                    if (decode_result.ok())
                    {
                        LOG_DEBUG("Processing sync request, route={}", tyke_request_ptr->GetRoute());
                        // 内容类型非法是**调用方错误**：重试同样的字节不会有不同结果，
                        // 因此用不可重试的 kContentError，让对端直接报错而不是盲重试。
                        std::string req_content_type;
                        std::vector<uint8_t> req_content;
                        tyke_request_ptr->GetContent(req_content_type, req_content);
                        if (!tyke::IsKnownContentType(req_content_type))
                        {
                            LOG_WARN("Request has unknown content_type='{}', replying kContentError", req_content_type);
                            ReplyErrorTo(client_id, header.msg_type, RawMetadata(data_vec, header),
                                         StatusCode::kContentError,
                                         "unknown content_type '" + req_content_type + "': expected text/json/binary",
                                         send_data_handler, "content-type reply");
                            return ConsumeResult::Discard();
                        }
                        RequestHandler(*tyke_request_ptr, client_id, send_data_handler);
                    }
                    else
                    {
                        if (decode_result.state == DecodeState::kIncomplete)
                        {
                            LOG_WARN("Decode request failed, data incomplete, waiting for more data");
                            return ConsumeResult::Incomplete();
                        }
                        LOG_WARN("Decode request failed, invalid data, discarding: {}", decode_result.message);
                        return ConsumeResult::Discard();
                    }
                    break;
                }
                case MessageType::kRequestAsync:
                case MessageType::kRequestAsyncFunc:
                case MessageType::kRequestAsyncFuture:
                {
                    // 同上：三态解码。
                    const auto tyke_request_ptr      = Request::Acquire();
                    const DecodeResult decode_result = DataProc::DecodeRequest(data_vec, *tyke_request_ptr);
                    if (decode_result.ok())
                    {
                        LOG_DEBUG("Processing async request, route={}, msg_type={}", tyke_request_ptr->GetRoute(),
                                  static_cast<int>(header.msg_type));
                        std::string async_content_type;
                        std::vector<uint8_t> async_content;
                        tyke_request_ptr->GetContent(async_content_type, async_content);
                        if (!tyke::IsKnownContentType(async_content_type))
                        {
                            LOG_WARN("Async request has unknown content_type='{}', replying kContentError",
                                     async_content_type);
                            ReplyErrorTo(client_id, header.msg_type, RawMetadata(data_vec, header),
                                         StatusCode::kContentError,
                                         "unknown content_type '" + async_content_type + "': expected text/json/binary",
                                         send_data_handler, "content-type reply");
                            return ConsumeResult::Discard();
                        }
                        RequestHandlerAsync(*tyke_request_ptr);
                    }
                    else
                    {
                        if (decode_result.state == DecodeState::kIncomplete)
                        {
                            LOG_WARN("Decode async request failed, data incomplete, waiting for more data");
                            return ConsumeResult::Incomplete();
                        }
                        LOG_WARN("Decode async request failed, invalid data, discarding: {}", decode_result.message);
                        return ConsumeResult::Discard();
                    }
                    break;
                }
                case MessageType::kResponseAsync:
                case MessageType::kResponseAsyncFunc:
                case MessageType::kResponseAsyncFuture:
                {
                    const auto tyke_response_ptr     = Response::Acquire();
                    const DecodeResult decode_result = DataProc::DecodeResponse(data_vec, *tyke_response_ptr);
                    if (decode_result.ok())
                    {
                        LOG_DEBUG("Processing async response, route={}, msg_uuid={}", tyke_response_ptr->GetRoute(),
                                  tyke_response_ptr->GetMsgUuid());
                        ResponseHandler(std::move(*tyke_response_ptr));
                    }
                    else
                    {
                        if (decode_result.state == DecodeState::kIncomplete)
                        {
                            LOG_WARN("Decode async response failed, data incomplete, waiting for more data");
                            return ConsumeResult::Incomplete();
                        }
                        LOG_WARN("Decode async response failed, invalid data, discarding: {}", decode_result.message);
                        return ConsumeResult::Discard();
                    }
                    break;
                }
                case MessageType::kSubscribe:
                case MessageType::kUnsubscribe:
                {
                    const auto tyke_request_ptr      = Request::Acquire();
                    const DecodeResult decode_result = DataProc::DecodeRequest(data_vec, *tyke_request_ptr);
                    if (decode_result.ok())
                    {
                        LOG_DEBUG("Processing pubsub (subscribe/unsubscribe), route={}, msg_type={}",
                                  tyke_request_ptr->GetRoute(), static_cast<int>(header.msg_type));
                        PubSubHandler(*tyke_request_ptr, client_id, header.msg_type, send_data_handler);
                    }
                    else
                    {
                        if (decode_result.state == DecodeState::kIncomplete)
                        {
                            LOG_WARN("Decode pubsub request failed, data incomplete, waiting for more data");
                            return ConsumeResult::Incomplete();
                        }
                        LOG_WARN("Decode pubsub request failed, invalid data, discarding: {}", decode_result.message);
                        return ConsumeResult::Discard();
                    }
                    break;
                }
                case MessageType::kPublish:
                {
                    const auto tyke_request_ptr      = Request::Acquire();
                    const DecodeResult decode_result = DataProc::DecodeRequest(data_vec, *tyke_request_ptr);
                    if (decode_result.ok())
                    {
                        LOG_DEBUG("Processing publish, topic={}", tyke_request_ptr->GetTopic());
                        PublishHandler(*tyke_request_ptr, send_data_handler);
                    }
                    else
                    {
                        if (decode_result.state == DecodeState::kIncomplete)
                        {
                            LOG_WARN("Decode publish request failed, data incomplete, waiting for more data");
                            return ConsumeResult::Incomplete();
                        }
                        LOG_WARN("Decode publish request failed, invalid data, discarding: {}", decode_result.message);
                        return ConsumeResult::Discard();
                    }
                    break;
                }
                case MessageType::kEvent:
                {
                    const auto tyke_response_ptr     = Response::Acquire();
                    const DecodeResult decode_result = DataProc::DecodeResponse(data_vec, *tyke_response_ptr);
                    if (decode_result.ok())
                    {
                        LOG_DEBUG("Processing event, topic={}, msg_uuid={}", tyke_response_ptr->GetTopic(),
                                  tyke_response_ptr->GetMsgUuid());
                        // topic 专属处理器优先，全局处理器兜底（与 Go 侧一致）。
                        const auto topic   = tyke_response_ptr->GetTopic();
                        const auto handler = EventHandlerFor(topic);
                        if (handler)
                        {
                            std::string content_type;
                            std::vector<uint8_t> content;
                            tyke_response_ptr->GetContent(content_type, content);
                            handler(topic, content);
                        }
                        else
                        {
                            LOG_WARN("No event handler registered, dropping event, topic={}", topic);
                        }
                    }
                    else
                    {
                        if (decode_result.state == DecodeState::kIncomplete)
                        {
                            LOG_WARN("Decode event failed, data incomplete, waiting for more data");
                            return ConsumeResult::Incomplete();
                        }
                        LOG_WARN("Decode event failed, invalid data, discarding: {}", decode_result.message);
                        return ConsumeResult::Discard();
                    }
                    break;
                }
                default:
                    LOG_WARN("Unknown message type: {}", static_cast<int>(header.msg_type));
                    break;
            }
            // 处理成功：整条已重组消息已被消费。
            return ConsumeResult::Consumed(static_cast<uint32_t>(data_vec.size()));
        }
        catch (const nlohmann::json::exception &e)
        {
            LOG_ERROR("DataCallback JSON error: id={}, message={}", e.id, e.what());
            // 这里收到的是一条**已完整重组**的逻辑消息。
            // 返回 nullopt 会被派发器当成"数据不完整"，把整条消息塞进
            // unconsumed_ 等下一次拼接——但异常路径是确定性失败，下一条
            // 消息不该拼上这段垃圾，且反复异常会让 unconsumed_ 无界增长。
            // 返回 0 = 整段丢弃，与版本不匹配分支（上方 return 0）一致。
            return ConsumeResult::Discard();
        }
        catch (const std::exception &e)
        {
            LOG_ERROR("DataCallback exception: {}", e.what());
            return ConsumeResult::Discard();
        }
        catch (...)
        {
            LOG_ERROR("DataCallback unknown exception");
            return ConsumeResult::Discard();
        }
    }

    /**
     * @brief 同步请求处理器。
     *
     * 创建 TimerContext 设置超时回调，将请求上下文与响应绑定后分发到业务处理链。
     * 若处理器未发送响应，则自动发送（取消超时回调后发送）。
     *
     * @param request 解码后的请求对象
     * @param client_id 客户端标识（用于写回响应）
     * @param send_data_handler 发送响应数据的回调
     */
    void RequestHandler(Request &request, const ClientId client_id, const SendDataHandler &send_data_handler)
    {
        LOG_DEBUG("RequestHandler: client_id={}, route={}, msg_uuid={}", client_id, request.GetRoute(),
                  request.GetMsgUuid());

        const auto response_ptr = Response::Acquire();
        response_ptr->SetClientId(client_id)
            .SetMessageType(MessageType::kResponse)
            .SetModule(request.GetModule())
            .SetMsgUuid(request.GetMsgUuid())
            .SetRoute(request.GetRoute())
            .SetAsyncUuid(request.GetAsyncUuid())
            .SetSendDataHandler(send_data_handler);

        // 创建带超时的上下文
        const auto [fst, snd] = context::ContextFactory::WithTimeout(context::ContextFactory::Background(),
                                                                     std::chrono::milliseconds(EffectiveTimeoutMs(request)));
        const auto timer_ctx  = std::dynamic_pointer_cast<tyke::TimerContext>(fst);
        if (!timer_ctx)
        {
            LOG_ERROR("Failed to cast context to TimerContext");
            response_ptr->SetResult(StatusCode::kInternalError, "internal error");
            if (auto send_result = response_ptr->Send(); !send_result)
            {
                LOG_ERROR("Send response failed: {}", send_result.error());
            }
            snd();
            return;
        }
        // 注册超时回调：到期自动发送超时响应
        auto token = timer_ctx->RegisterCallback(
            [response_ptr]() {
                response_ptr->SetResult(StatusCode::kTimeout, "timeout");
                if (auto send_result = response_ptr->Send(); !send_result)
                {
                    LOG_ERROR("Send response failed: {}", send_result.error());
                }
            });
        timer_ctx->ActivateTimer();
        request.SetContext(timer_ctx);

        dispatcher::DispatchRequest(request, *response_ptr);

        // 同步路径已完成（业务已发送或下面兜底发送），超时回调必须注销。
        // 之前只在"业务未发送"分支注销，导致业务已回应时 token 残留，
        // 后面的 snd() 触发 Cancel 还会跑一次超时回调，被 is_send 拦截后
        // 打出误导性的 "response already sent" ERROR 日志。
        timer_ctx->UnregisterCallback(token);

        // 若业务处理未显式发送响应，则自动发送
        if (!response_ptr->IsSent())
        {
            if (auto send_result = response_ptr->Send(); !send_result)
            {
                LOG_ERROR("Send response failed: {}", send_result.error());
            }
        }
        snd();
    }

    /**
     * @brief 异步请求处理器。
     *
     * 与 RequestHandler 类似，但为异步模式：根据请求类型设置对应响应消息类型，
     * 响应通过 SendAsync 发送回请求方的 listen_uuid。
     *
     * @param request 解码后的异步请求对象
     */
    void RequestHandlerAsync(Request &request)
    {
        LOG_DEBUG("RequestHandlerAsync: route={}, msg_uuid={}", request.GetRoute(), request.GetMsgUuid());

        const auto response_ptr = Response::Acquire();
        response_ptr->SetAsyncUuid(request.GetAsyncUuid())
            .SetMessageType(MessageType::kResponseAsync)
            .SetModule(request.GetModule())
            .SetMsgUuid(request.GetMsgUuid())
            .SetRoute(request.GetRoute());

        // 根据请求类型设置对应的响应类型，确保请求-响应对的类型一致
        switch (request.GetMessageType())
        {
            case MessageType::kRequestAsync:
                response_ptr->SetMessageType(MessageType::kResponseAsync);
                break;
            case MessageType::kRequestAsyncFunc:
                response_ptr->SetMessageType(MessageType::kResponseAsyncFunc);
                break;
            case MessageType::kRequestAsyncFuture:
                response_ptr->SetMessageType(MessageType::kResponseAsyncFuture);
                break;
            default:
                break;
        }

        const auto [fst, snd] = context::ContextFactory::WithTimeout(context::ContextFactory::Background(),
                                                                     std::chrono::milliseconds(EffectiveTimeoutMs(request)));
        const auto timer_ctx  = std::dynamic_pointer_cast<tyke::TimerContext>(fst);
        if (!timer_ctx)
        {
            LOG_ERROR("Failed to cast context to TimerContext");
            response_ptr->SetResult(StatusCode::kInternalError, "internal error");
            if (auto send_result = response_ptr->SendAsync(); !send_result)
            {
                LOG_ERROR("Send async response failed: {}", send_result.error());
            }
            snd();
            return;
        }
        auto token = timer_ctx->RegisterCallback(
            [response_ptr]() {
                response_ptr->SetResult(StatusCode::kTimeout, "timeout");
                if (auto send_result = response_ptr->SendAsync(); !send_result)
                {
                    LOG_ERROR("Send async response failed: {}", send_result.error());
                }
            });
        timer_ctx->ActivateTimer();
        request.SetContext(timer_ctx);

        dispatcher::DispatchRequest(request, *response_ptr);

        // 同同步路径：无论业务是否已发送，都要注销超时回调。
        timer_ctx->UnregisterCallback(token);

        if (!response_ptr->IsSent())
        {
            if (auto send_result = response_ptr->SendAsync(); !send_result)
            {
                LOG_ERROR("Send async response failed: {}", send_result.error());
            }
        }
        snd();
    }

    /**
     * @brief 异步响应处理器。
     *
     * 根据响应的消息类型分发：
     * - kResponseAsync -> dispatcher::DispatchResponse（路由到业务响应处理器）
     * - kResponseAsyncFunc -> stub::ExecFunc（执行注册的回调函数）
     * - kResponseAsyncFuture -> stub::SetFuture（设置 future 结果唤醒等待者）
     *
     * @param response 解码后的响应对象（值传递，转移所有权）
     */
    void ResponseHandler(Response response)
    {
        LOG_DEBUG("ResponseHandler: route={}, msg_uuid={}, msg_type={}", response.GetRoute(), response.GetMsgUuid(),
                  static_cast<int>(response.GetMessageType()));

        switch (response.GetMessageType())
        {
            case MessageType::kResponseAsync:
                dispatcher::DispatchResponse(response);
                break;
            case MessageType::kResponseAsyncFunc:
                stub::ExecFunc(response);
                break;
            case MessageType::kResponseAsyncFuture:
                stub::SetFuture(std::move(response));
                break;
            default:
                LOG_WARN("Unknown response type: {}", static_cast<int>(response.GetMessageType()));
                break;
        }
    }

    /**
     * @brief 发布/订阅订阅/取消订阅处理器。
     *
     * 从请求中取出 topic，更新全局 PubSub 订阅表，并向请求方回发一条
     * 确认响应（kResponse，含订阅结果状态码）。
     *
     * @param request 已解码的订阅/取消订阅请求
     * @param client_id 订阅方客户端ID
     * @param msg_type kSubscribe 或 kUnsubscribe
     * @param send_data_handler 回发确认响应的发送回调
     */
    void PubSubHandler(Request &request, const ClientId client_id, const MessageType msg_type,
                       const SendDataHandler &send_data_handler)
    {
        LOG_DEBUG("PubSubHandler: client_id={}, msg_type={}, topic={}", client_id, static_cast<int>(msg_type),
                  request.GetTopic());

        const auto response_ptr = Response::Acquire();
        response_ptr->SetClientId(client_id)
            .SetMessageType(MessageType::kResponse)
            .SetRoute(request.GetRoute())
            .SetMsgUuid(request.GetMsgUuid())
            .SetModule(request.GetModule())
            .SetAsyncUuid(request.GetAsyncUuid())
            .SetSendDataHandler(send_data_handler);

        const std::string topic      = request.GetTopic();
        const std::string subscriber = request.GetAsyncUuid();
        if (topic.empty())
        {
            LOG_WARN("PubSub {} with empty topic, client_id={}", static_cast<int>(msg_type), client_id);
            // 空 topic 是**调用方参数错误**，重试同样的请求不会成功，
            // 因此回 kInvalidArgument 而不是可重试类状态码。
            response_ptr->SetResult(StatusCode::kInvalidArgument, "empty topic");
            if (auto send_result = response_ptr->Send(); !send_result)
            {
                LOG_ERROR("Send pubsub response failed: {}", send_result.error());
            }
            return;
        }

        bool ok = false;
        if (msg_type == MessageType::kSubscribe)
        {
            // 订阅键为订阅方的监听器 async_uuid，服务端通过 SendAsync 向其推送事件。
            //
            // 但 IPC 上收到的订阅请求几乎总是走**短命控制连接**
            // （Request::Subscribe 用同步发送，每条请求独占一条连接、读完即关），
            // 而真正收事件的地址是请求里的 listener async_uuid，不是这条连接。
            // 若仍按连接回收，订阅会在 ACK 之后立刻被清掉，表现为 subscribe
            // 成功、publish 成功、订阅端永远收不到事件。
            //
            // 因此这里把该 owner 标记为"控制连接"：连接断开时由
            // PubSub::UnsubscribeAll 把订阅转为进程级，而不是删除。
            // 进程级订阅的生命周期由 listener 自身决定；失效的订阅仍由
            // PublishHandler 的"投递失败 → 退订"懒清理兜底。
            // 需要"随连接回收"语义的上层，可直接调用 PubSub API（不走 IPC），
            // 其行为保持不变。
            const auto owner = static_cast<pubsub::SubscriberOwner>(client_id);
            pubsub::GetGlobalPubSub().MarkOwnerClosed(owner);
            ok = pubsub::GetGlobalPubSub().Subscribe(topic, subscriber, owner);
        }
        else
        {
            pubsub::GetGlobalPubSub().Unsubscribe(topic, subscriber);
            ok = true;
        }

        response_ptr->SetResult(ok ? StatusCode::kSuccess : StatusCode::kFailure,
                                ok ? "ok" : "subscribe failed");
        if (auto send_result = response_ptr->Send(); !send_result)
        {
            LOG_ERROR("Send pubsub response failed: {}", send_result.error());
        }
    }

    /**
     * @brief 发布处理器。
     *
     * 从请求中取出 topic，向该主题的所有订阅者广播一条 kEvent 消息。
     * 每个订阅者独立发送（send_data_handler 按 client_id 定向推送）。
     *
     * @param request 已解码的发布请求（含 topic 与内容）
     * @param send_data_handler 向订阅者推送事件的发送回调
     */
    void PublishHandler(Request &request, const SendDataHandler &send_data_handler)
    {
        (void) send_data_handler; // 事件通过订阅者 async_uuid 的 SendAsync 投递，无需 send_data_handler。
        const std::string topic = request.GetTopic();
        if (topic.empty())
        {
            LOG_WARN("Publish called with empty topic");
            return;
        }

        std::string content_type;
        std::vector<uint8_t> content;
        request.GetContent(content_type, content);
        LOG_DEBUG("PublishHandler: topic={}, content_type={}, content_size={}", topic, content_type, content.size());

        // 快照：锁内只拷贝 shared_ptr（O(1)），遍历在锁外（见 pubsub.h 的说明）。
        const auto subscribers = pubsub::GetGlobalPubSub().SubscribersOf(topic);
        if (subscribers->empty())
        {
            LOG_DEBUG("Publish to topic '{}' has no subscribers", topic);
            return;
        }

        // 将内容类型字符串映射回 ContentType 枚举（未知类型回退到 kBinary）。
        ContentType ctype = ContentType::kBinary;
        for (const auto &[key, name] : ContentTypeMap())
        {
            if (name == content_type)
            {
                ctype = key;
                break;
            }
        }

        // 向每个订阅者的监听器 async_uuid 推送 kEvent 消息（复用异步响应投递）。
        //
        // 扇出优化：各订阅者的帧只有 async_uuid 不同，内容完全一样。这里只
        // 设置内容类型，发送时把同一份 `content` 交给 SendAsyncWithContent，
        // 避免每条事件先把内容复制进 Response、编码时再复制一次（内容拷贝
        // 从 2×N 次降到 N 次）。
        for (const std::string &subscriber : *subscribers)
        {
            const auto event_ptr = Response::Acquire();
            event_ptr->SetMessageType(MessageType::kEvent)
                .SetAsyncUuid(subscriber)
                .SetRoute(request.GetRoute())
                .SetModule(request.GetModule())
                .SetTopic(topic)
                .SetContentType(ctype);
            if (auto send_result = event_ptr->SendAsyncWithContent(content); !send_result)
            {
                LOG_WARN("Send event to subscriber {} failed, unsubscribing: {}", subscriber, send_result.error());
                // 懒清理：投递失败说明订阅者监听器已失效，移除其订阅，避免持续推送。
                pubsub::GetGlobalPubSub().Unsubscribe(topic, subscriber);
            }
        }
    }

    void ReplyOverloaded(const ClientId client_id, const std::vector<uint8_t> &raw_msg,
                         const SendDataHandler &send)
    {
        if (raw_msg.size() < sizeof(ProtocolHeader))
        {
            LOG_WARN("ReplyOverloaded: message too short ({} bytes)", raw_msg.size());
            return;
        }
        ProtocolHeader header{};
        if (!DataProc::PeekHeader(raw_msg.data(), raw_msg.size(), header))
        {
            LOG_WARN("ReplyOverloaded: cannot parse header");
            return;
        }
        if (std::memcmp(header.magic, kProtocolMagic, sizeof(header.magic)) != 0)
        {
            LOG_WARN("ReplyOverloaded: bad magic, dropping");
            return;
        }

        // 元数据段按头部声明长度截取；长度非法时不解析（解不出来就放弃回包）。
        std::string metadata_json;
        if (header.metadata_len > 0 && header.metadata_len <= kMaxMetadataLen &&
            sizeof(ProtocolHeader) + static_cast<size_t>(header.metadata_len) <= raw_msg.size())
        {
            metadata_json.assign(reinterpret_cast<const char *>(raw_msg.data() + sizeof(ProtocolHeader)),
                                 header.metadata_len);
        }

        ReplyErrorTo(client_id, header.msg_type, metadata_json, StatusCode::kOverloaded,
                     "overloaded: per-connection queue full, retry later", send, "overloaded reply");
    }
} // namespace tyke::data_handler
