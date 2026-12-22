/**
 * @file request.cpp
 * @brief 请求消息实现，包含请求的构造、编码发送（同步/异步/回调/Future）以及元数据访问。
 * @author Nick
 * @date 2026/04/19
 */

#include "tyke/core/request.h"

#include <unordered_map>

#include "tyke/common/log_def.h"
#include "tyke/common/tyke_utils.h"
#include "tyke/core/data_proc.h"
#include "tyke/core/request_stub.h"
#include "tyke/core/transceiver.h"

namespace tyke
{
    namespace
    {
        /**
         * @brief "按 msg_uuid 精确配对"的响应接收器。
         *
         * 请求-响应必须按 msg_uuid 配对，而不是"读到的第一条 Response"：
         *   - 解码失败（可能只是半帧）      -> false，继续读；
         *   - msg_uuid 不匹配（前序残留）   -> false，继续读并告警；
         *   - msg_uuid 匹配且解码成功       -> true，结束读循环。
         *
         * 回调运行在传输层的读循环里，异常从这里逃出去会穿出
         * "库不抛异常"的契约，因此 `operator()` 整体包在 try/catch 里。
         *
         * @note 用普通函数对象而不是 lambda：把 `std::string` 按值捕获进
         *       lambda 再交给 `std::function` 时，libstdc++/libc++ 的
         *       `std::function` 构造函数是 noexcept 的，复制该捕获抛出就会
         *       std::terminate（clang-tidy 的 bugprone-exception-escape 会告警）；
         *       函数对象的拷贝构造不是 noexcept，不构成这个陷阱。
         */
        class UuidMatchedReceiver
        {
        public:
            UuidMatchedReceiver(Response &response, std::string expected_uuid)
                : response_(&response), expected_uuid_(std::move(expected_uuid))
            {
            }

            bool operator()(const std::vector<uint8_t> &recv_data) const
            {
                try
                {
                    const DecodeResult decode_result = DataProc::DecodeResponse(recv_data, *response_);
                    // 三态解码：
                    //   kIncomplete -> 数据不完整，仍需等待更多数据（返回 false 继续读）
                    //   kOk         -> 解码成功（返回 true 结束读循环）
                    //   kInvalid    -> 数据完整但解码失败（坏魔数/超长/坏 JSON），
                    //                  也返回 false，避免把"解码失败"误判为"收到完整响应"。
                    if (!decode_result.ok())
                    {
                        // 数据不完整或解码失败：继续等待。
                        return false;
                    }
                    if (response_->GetMsgUuid() != expected_uuid_)
                    {
                        LOG_WARN("Response uuid mismatch: expected={}, got={}, ignoring",
                                 expected_uuid_, response_->GetMsgUuid());
                        return false;
                    }
                    return true;
                }
                catch (const std::exception &e)
                {
                    LOG_ERROR("Response callback threw: {}", e.what());
                    return false;
                }
                catch (...)
                {
                    LOG_ERROR("Response callback threw an unknown exception");
                    return false;
                }
            }

        private:
            Response *response_;
            std::string expected_uuid_;
        };

        /// @brief 构造上面接收器的 ByteRecvCallback。
        ByteRecvCallback MakeUuidMatchedCallback(Response &response, const std::string &expected_uuid)
        {
            return UuidMatchedReceiver(response, expected_uuid);
        }
    } // namespace

    /** @brief 重置请求对象至初始状态，供对象池复用。 */
    void Request::Reset()
    {
        protocol_header_ = ProtocolHeader{};
        metadata_        = RequestMetadata{};
        content_.clear();
        // 必须释放 context_：对象池复用请求对象时，若保留旧上下文，
        // 会导致旧 TimerContext 引用计数无法归零（定时器残留、对象池不归还），
        // 且新请求 GetContext() 会拿到上一条请求的上下文（状态污染）。
        context_.reset();
    }

    std::array<char, 4> Request::GetMagic() const
    {
        return std::array<char, 4>{
            protocol_header_.magic[0], protocol_header_.magic[1],
            protocol_header_.magic[2], protocol_header_.magic[3]};
    }

    MessageType Request::GetMessageType() const
    {
        return static_cast<MessageType>(protocol_header_.msg_type);
    }

    /** @brief 设置消息类型，供上层自行控制发送方向。 */
    Request &Request::SetMessageType(const MessageType msg_type)
    {
        protocol_header_.msg_type = msg_type;
        return *this;
    }

    void Request::GetContent(std::string &content_type, std::vector<uint8_t> &content) const
    {
        content_type = metadata_.GetContentType();
        content      = content_;
    }

    Request &Request::SetContent(const ContentType &content_type, const std::vector<uint8_t> &content)
    {
        metadata_.SetContentType(ContentTypeMap().at(content_type));
        content_ = content;
        return *this;
    }

    Request &Request::SetContent(const ContentType &content_type, const std::string &content)
    {
        return SetContent(content_type, std::vector<uint8_t>(content.begin(), content.end()));
    }

    void Request::GetContent(std::string &content_type, std::string &content) const
    {
        std::vector<uint8_t> content_vec;
        GetContent(content_type, content_vec);
        content = std::string(content_vec.begin(), content_vec.end());
    }

    Request &Request::SetModule(const std::string_view module)
    {
        metadata_.SetModule(module);
        return *this;
    }

    const std::string &Request::GetModule() const
    {
        return metadata_.GetModule();
    }

    Request &Request::SetRoute(const std::string_view route)
    {
        metadata_.SetRoute(route);
        return *this;
    }

    const std::string &Request::GetRoute() const
    {
        return metadata_.GetRoute();
    }

    /**
     * @brief 编码请求并通过 IPC 发送。
     *
     * 设置 msg_uuid 和时间戳，将请求编码为协议帧，通过 TransceiverProvider::Get()->SendAsync 异步发送。
     *
     * @param send_uuid 目标服务端 UUID
     * @param msg_type 消息类型（kRequest / kRequestAsync / kRequestAsyncFunc / kRequestAsyncFuture）
     * @param timeout_ms 超时时间（毫秒）
     * @return 成功返回 true，失败返回错误信息。
     */
    BoolResult Request::EncodeAndSend(const std::string &send_uuid, MessageType msg_type, uint32_t timeout_ms)
    {
        LOG_DEBUG("EncodeAndSend: send_uuid={}, route={}, msg_type={}, timeout={}ms", send_uuid, GetRoute(),
                  static_cast<int>(msg_type), timeout_ms);

        metadata_.SetTimeout(timeout_ms);
        protocol_header_.msg_type = msg_type;
        // 仅在未预设消息 UUID 时生成新 UUID（时间戳始终刷新）。
        // 异步回调/Future 路径会预先设置 UUID 并先注册 stub，保证发送所用
        // UUID 与注册条目的 UUID 严格一致，避免"先发后注册"竞态丢响应。
        if (metadata_.GetMsgUuid().empty())
        {
            metadata_.SetMsgUuid(utils::GenerateUUID());
        }
        metadata_.SetTimestamp(utils::GenerateTimestamp());

        std::vector<uint8_t> data_vec;
        if (const Status encode_status = DataProc::EncodeRequest(*this, data_vec); !encode_status)
        {
            LOG_ERROR("Encode request failed: {}", encode_status.error());
            return Status::Err(InternalErrorCode::kEncodeFailed, "encode request failed");
        }

        auto send_result = TransceiverProvider::Get()->SendAsync(send_uuid, data_vec, timeout_ms);
        if (!send_result)
        {
            LOG_ERROR("Send request failed: {}", send_result.error());
            return Status::Err("send request failed: " + send_result.error().message());
        }

        LOG_DEBUG("Request sent successfully, msg_uuid={}", GetMsgUuid());
        return Status::Ok();
    }

    /**
     * @brief 同步发送请求并等待响应。
     *
     * 将请求编码后通过 TransceiverProvider::Get()->Send 同步发送，传入解码回调在收到数据时解析响应。
     * 调用会阻塞直到收到完整响应或超时。
     *
     * @param send_uuid 目标服务端 UUID
     * @param response [out] 接收到的响应对象
     * @param timeout_ms 超时时间（毫秒）
     * @return 成功返回 true，失败返回错误信息。
     */
    BoolResult Request::Send(const std::string &send_uuid, Response &response, uint32_t timeout_ms)
    {
        LOG_DEBUG("Send: send_uuid={}, route={}, timeout={}ms", send_uuid, GetRoute(), timeout_ms);

        metadata_.SetTimeout(timeout_ms);
        protocol_header_.msg_type = MessageType::kRequest;
        // 仅在未预设 UUID 时生成（与 EncodeAndSend 一致），时间戳始终刷新。
        if (metadata_.GetMsgUuid().empty())
        {
            metadata_.SetMsgUuid(utils::GenerateUUID());
        }
        metadata_.SetTimestamp(utils::GenerateTimestamp());

        std::vector<uint8_t> data_vec;
        if (const Status encode_status = DataProc::EncodeRequest(*this, data_vec); !encode_status)
        {
            LOG_ERROR("Encode request failed: {}", encode_status.error());
            return Status::Err(InternalErrorCode::kEncodeFailed, "encode request failed");
        }

        // 请求-响应必须按 msg_uuid 精确配对，而不是"读到的第一条 Response"。
        // 具体判定见 MakeUuidMatchedCallback。
        const std::string expected_uuid = metadata_.GetMsgUuid();
        auto send_result                = TransceiverProvider::Get()->Send(
            send_uuid, data_vec, MakeUuidMatchedCallback(response, expected_uuid), timeout_ms);
        if (!send_result)
        {
            LOG_ERROR("Send request failed: {}", send_result.error());
            return Status::Err("send request failed: " + send_result.error().message());
        }

        LOG_DEBUG("Sync request completed, msg_uuid={}", GetMsgUuid());
        return Status::Ok();
    }

    /** @brief 异步即发即弃请求，不等待响应。 */
    BoolResult Request::SendAsync(const std::string &send_uuid, const uint32_t timeout_ms)
    {
        return EncodeAndSend(send_uuid, MessageType::kRequestAsync, timeout_ms);
    }

    /**
     * @brief 异步发送请求并在收到响应时执行回调函数。
     *
     * 将回调注册到 stub 映射中，当响应到达时由 ResponseHandler 调用 ExecFunc 执行。
     *
     * @param send_uuid 目标服务端 UUID
     * @param func 收到响应时执行的回调函数
     * @param timeout_ms 超时时间（毫秒）
     * @return 成功返回 true，失败返回错误信息。
     */
    BoolResult Request::SendAsyncWithFunc(const std::string &send_uuid,
                                          const std::function<void(const Response &)> &func,
                                          uint32_t timeout_ms)
    {
        LOG_DEBUG("SendAsyncWithFunc: send_uuid={}, route={}, timeout={}ms", send_uuid, GetRoute(), timeout_ms);

        // 预生成消息 UUID 并先注册回调，再发送。EncodeAndSend 检测到已预设 UUID 时
        // 不会覆盖，因此发送所用 UUID 与注册条目严格一致；同时避免响应先于注册到达
        // 而被 stub 判定 "Callback entry not found" 丢弃（竞态丢响应）。
        metadata_.SetMsgUuid(utils::GenerateUUID());
        stub::AddFunc(metadata_.GetMsgUuid(), func, timeout_ms);

        auto result = EncodeAndSend(send_uuid, MessageType::kRequestAsyncFunc, timeout_ms);
        if (!result)
        {
            LOG_ERROR("Send request failed: {}", result.error());
            // 发送失败：清理已注册的回调，避免残留条目直到超时才被回收。
            stub::DeleteFunc(metadata_.GetMsgUuid());
            return Status::Err("send request failed: " + result.error().message());
        }
        return result;
    }

    /**
     * @brief 异步发送请求并返回 std::future<Response>。
     *
     * 创建 promise/future 对并注册到 stub 映射中，当响应到达时由 ResponseHandler 调用 SetFuture 设置结果。
     *
     * @param send_uuid 目标服务端 UUID
     * @param timeout_ms 超时时间（毫秒）
     * @return 包含 future<Response> 的 expected，调用方可通过 future.get() 阻塞等待结果。
     */
    Result<std::future<Response>> Request::SendAsyncWithFuture(const std::string &send_uuid,
                                                               uint32_t timeout_ms)
    {
        LOG_DEBUG("SendAsyncWithFuture: send_uuid={}, route={}, timeout={}ms", send_uuid, GetRoute(), timeout_ms);

        // 与 SendAsyncWithFunc 同理：预生成 UUID、先注册 future，再发送。
        // 确保发送所用 UUID 与 future 条目一致，且响应先于注册到达时不会丢。
        metadata_.SetMsgUuid(utils::GenerateUUID());

        std::promise<Response> promise;
        auto future = promise.get_future();
        stub::AddFuture(metadata_.GetMsgUuid(), promise, timeout_ms);

        if (auto result = EncodeAndSend(send_uuid, MessageType::kRequestAsyncFuture, timeout_ms); !result)
        {
            LOG_ERROR("Send request failed: {}", result.error());
            // 发送失败：删除已注册的 future 条目，避免残留占用 stub 表。
            stub::DeleteFuture(metadata_.GetMsgUuid());
            return Status::Err(result.error());
        }

        LOG_DEBUG("Future registered, msg_uuid={}", GetMsgUuid());
        return Result<std::future<Response>>::Ok(std::move(future));
    }

    BoolResult Request::Subscribe(const std::string &server_uuid, const std::string &listener_uuid,
                                  const std::string &topic, Response &response, uint32_t timeout_ms)
    {
        LOG_DEBUG("Subscribe: server_uuid={}, listener_uuid={}, topic={}, timeout={}ms", server_uuid, listener_uuid,
                  topic, timeout_ms);
        metadata_.SetTimeout(timeout_ms).SetTopic(topic).SetAsyncUuid(listener_uuid);
        protocol_header_.msg_type = MessageType::kSubscribe;
        // 仅在未预设 UUID 时生成（与 EncodeAndSend 一致），时间戳始终刷新。
        if (metadata_.GetMsgUuid().empty())
        {
            metadata_.SetMsgUuid(utils::GenerateUUID());
        }
        metadata_.SetTimestamp(utils::GenerateTimestamp());

        std::vector<uint8_t> data_vec;
        if (const Status encode_status = DataProc::EncodeRequest(*this, data_vec); !encode_status)
        {
            LOG_ERROR("Encode subscribe request failed: {}", encode_status.error());
            return Status::Err(InternalErrorCode::kEncodeFailed, "encode subscribe request failed");
        }

        // 同样按 msg_uuid 精确配对，避免读到前序残留响应。
        const std::string expected_uuid = metadata_.GetMsgUuid();
        auto send_result                = TransceiverProvider::Get()->Send(
            server_uuid, data_vec, MakeUuidMatchedCallback(response, expected_uuid), timeout_ms);
        if (!send_result)
        {
            LOG_ERROR("Subscribe request failed: {}", send_result.error());
            return Status::Err(send_result.error());
        }
        LOG_DEBUG("Subscribe completed, topic={}", topic);
        return Status::Ok();
    }

    BoolResult Request::Unsubscribe(const std::string &server_uuid, const std::string &listener_uuid,
                                    const std::string &topic, Response &response, uint32_t timeout_ms)
    {
        LOG_DEBUG("Unsubscribe: server_uuid={}, listener_uuid={}, topic={}, timeout={}ms", server_uuid, listener_uuid,
                  topic, timeout_ms);
        metadata_.SetTimeout(timeout_ms).SetTopic(topic).SetAsyncUuid(listener_uuid);
        protocol_header_.msg_type = MessageType::kUnsubscribe;
        // 仅在未预设 UUID 时生成（与 EncodeAndSend 一致），时间戳始终刷新。
        if (metadata_.GetMsgUuid().empty())
        {
            metadata_.SetMsgUuid(utils::GenerateUUID());
        }
        metadata_.SetTimestamp(utils::GenerateTimestamp());

        std::vector<uint8_t> data_vec;
        if (const Status encode_status = DataProc::EncodeRequest(*this, data_vec); !encode_status)
        {
            LOG_ERROR("Encode unsubscribe request failed: {}", encode_status.error());
            return Status::Err(InternalErrorCode::kEncodeFailed, "encode unsubscribe request failed");
        }

        // 同样按 msg_uuid 精确配对，避免读到前序残留响应。
        const std::string expected_uuid = metadata_.GetMsgUuid();
        auto send_result                = TransceiverProvider::Get()->Send(
            server_uuid, data_vec, MakeUuidMatchedCallback(response, expected_uuid), timeout_ms);
        if (!send_result)
        {
            LOG_ERROR("Unsubscribe request failed: {}", send_result.error());
            return Status::Err(send_result.error());
        }
        LOG_DEBUG("Unsubscribe completed, topic={}", topic);
        return Status::Ok();
    }

    BoolResult Request::PublishContent(const std::string &server_uuid, const std::string &topic,
                                       const ContentType &content_type, const std::vector<uint8_t> &content,
                                       uint32_t timeout_ms)
    {
        LOG_DEBUG("PublishContent: server_uuid={}, topic={}, content_size={}", server_uuid, topic, content.size());
        SetTopic(topic);
        SetContent(content_type, content);
        return EncodeAndSend(server_uuid, MessageType::kPublish, timeout_ms);
    }

    Request &Request::SetContext(const std::shared_ptr<Context> &context)
    {
        context_ = context;
        return *this;
    }

    std::shared_ptr<Context> Request::GetContext() const
    {
        return context_;
    }

    std::optional<bool> Request::AddMetadata(const std::string_view key, const JsonValue &value)
    {
        return metadata_.AddMetadata(key, value);
    }

    std::optional<JsonValue> Request::GetMetadata(const std::string_view key) const
    {
        return metadata_.GetMetadata(key);
    }

    /** @brief 设置消息 UUID（与 Response::SetMsgUuid 对称）。传空串等于清除。 */
    Request &Request::SetMsgUuid(const std::string_view msg_uuid)
    {
        metadata_.SetMsgUuid(msg_uuid);
        return *this;
    }

    const std::string &Request::GetMsgUuid() const
    {
        return metadata_.GetMsgUuid();
    }

    Request &Request::SetAsyncUuid(const std::string_view async_uuid)
    {
        metadata_.SetAsyncUuid(async_uuid);
        return *this;
    }

    const std::string &Request::GetAsyncUuid() const
    {
        return metadata_.GetAsyncUuid();
    }

    Request &Request::SetTimeout(const uint64_t timeout)
    {
        metadata_.SetTimeout(timeout);
        return *this;
    }

    uint64_t Request::GetTimeout() const
    {
        return metadata_.GetTimeout();
    }

    Request &Request::SetTopic(const std::string_view topic)
    {
        metadata_.SetTopic(topic);
        return *this;
    }

    const std::string &Request::GetTopic() const
    {
        return metadata_.GetTopic();
    }
} // namespace tyke
