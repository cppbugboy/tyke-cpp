/**
 * @file response.cpp
 * @brief 响应消息实现，包含响应的构造、编码发送（同步/异步）、防重复发送保护以及元数据管理。
 * @author Nick
 * @date 2026/04/19
 */

#include "tyke/core/response.h"

#include "tyke/common/log_def.h"
#include "tyke/common/tyke_utils.h"
#include "tyke/core/data_proc.h"
#include "tyke/core/transceiver.h"

namespace tyke
{
    namespace
    {
        /// @brief 编码失败时保留底层错误码（未分类则归为 EncodeFailed(18)），并附上调用点前缀。
        Status EncodeFailure(const Status &encode_status, const std::string &prefix)
        {
            InternalErrorCode code = encode_status.error().code();
            if (code == InternalErrorCode::kNone)
            {
                code = InternalErrorCode::kEncodeFailed;
            }
            return Status::Err(code, prefix + ": " + encode_status.error().message());
        }
    } // namespace

    /** @brief 重置响应对象至初始状态，处理移动后 state_ 为空的防御情况，并重置防重复发送标记。 */
    void Response::Reset()
    {
        // 防御移动后 state_ 为 nullptr 的情况：std::move(*ptr) 移出后
        // 自定义删除器仍会调用 Reset()，必须重新创建 state_。
        if (!state_)
            state_ = std::make_shared<ResponseState>();
        else
            MutableState().is_send.store(false, std::memory_order_release);
        protocol_header_ = ProtocolHeader{};
        metadata_        = ResponseMetadata{};
        content_.clear();
        client_id_         = {};
        send_data_handler_ = {};
    }

    std::array<char, 4> Response::GetMagic() const
    {
        return std::array<char, 4>{
            protocol_header_.magic[0], protocol_header_.magic[1],
            protocol_header_.magic[2], protocol_header_.magic[3]};
    }

    const std::string &Response::GetMsgUuid() const
    {
        return metadata_.GetMsgUuid();
    }

    Response &Response::SetRoute(const std::string_view route)
    {
        metadata_.SetRoute(route);
        return *this;
    }

    const std::string &Response::GetRoute() const
    {
        return metadata_.GetRoute();
    }

    Response &Response::SetContent(const ContentType &content_type, const std::vector<uint8_t> &response_content)
    {
        metadata_.SetContentType(ContentTypeMap().at(content_type));
        content_ = response_content;
        return *this;
    }

    Response &Response::SetContent(const ContentType &content_type, const std::string &content)
    {
        return SetContent(content_type, std::vector<uint8_t>(content.begin(), content.end()));
    }

    void Response::GetContent(std::string &content_type, std::string &content) const
    {
        std::vector<uint8_t> content_vec;
        GetContent(content_type, content_vec);
        content = std::string(content_vec.begin(), content_vec.end());
    }

    Response &Response::SetMessageType(const MessageType msg_type)
    {
        protocol_header_.msg_type = msg_type;
        return *this;
    }

    MessageType Response::GetMessageType() const
    {
        return static_cast<MessageType>(protocol_header_.msg_type);
    }

    Response &Response::SetModule(const std::string_view module)
    {
        metadata_.SetModule(module);
        return *this;
    }

    const std::string &Response::GetModule() const
    {
        return metadata_.GetModule();
    }

    Response &Response::SetMsgUuid(const std::string_view msg_uuid)
    {
        metadata_.SetMsgUuid(msg_uuid);
        return *this;
    }

    void Response::GetContent(std::string &content_type, std::vector<uint8_t> &content) const
    {
        content_type = metadata_.GetContentType();
        content      = content_;
    }

    std::optional<bool> Response::AddMetadata(const std::string_view key, const JsonValue &value)
    {
        return metadata_.AddMetadata(key, value);
    }

    std::optional<JsonValue> Response::GetMetadata(const std::string_view key) const
    {
        return metadata_.GetMetadata(key);
    }

    std::optional<bool> Response::AddMetadataJson(const std::string_view key, const nlohmann::json &value)
    {
        return metadata_.AddMetadataJson(key, value);
    }

    std::optional<nlohmann::json> Response::GetMetadataJson(const std::string_view key) const
    {
        return metadata_.GetMetadataJson(key);
    }

    Response &Response::SetResult(const StatusCode status, const std::string_view reason)
    {
        metadata_.SetStatus(status).SetReason(reason);
        return *this;
    }

    void Response::GetResult(StatusCode &status, std::string &reason) const
    {
        status = metadata_.GetStatus();
        reason = metadata_.GetReason();
    }

    /**
     * @brief 发送同步响应到请求方。
     *
     * @note 发送前检查 send_data_handler_ 是否设置；编码或发送失败时会将 is_send 标记恢复为 false。
     * @return 成功返回 true，失败返回错误信息。
     */
    BoolResult Response::Send()
    {
        LOG_DEBUG("Send: route={}, msg_uuid={}", GetRoute(), GetMsgUuid());

        bool expected = false;
        if (!MutableState().is_send.compare_exchange_strong(expected, true, std::memory_order_acq_rel,
                                                            std::memory_order_acquire))
        {
            LOG_WARN("Response already sent, msg_uuid={}", GetMsgUuid());
            return Status::Err("response already sent");
        }

        if (!send_data_handler_)
        {
            LOG_ERROR("Send data handler is not set, msg_uuid={}", GetMsgUuid());
            MutableState().is_send.store(false, std::memory_order_release);
            return Status::Err("send data handler is not set");
        }

        metadata_.SetTimestamp(utils::GenerateTimestamp());
        std::vector<uint8_t> data_vec;
        if (const Status encode_status = DataProc::EncodeResponse(*this, data_vec); !encode_status)
        {
            LOG_ERROR("Encode response failed: {}", encode_status.error());
            MutableState().is_send.store(false, std::memory_order_release);
            return EncodeFailure(encode_status, "encode response failed");
        }

        if (!send_data_handler_(client_id_, data_vec))
        {
            LOG_ERROR("Send data handler failed, msg_uuid={}", GetMsgUuid());
            MutableState().is_send.store(false, std::memory_order_release);
            return Status::Err("send data handler failed");
        }

        LOG_DEBUG("Response sent successfully, msg_uuid={}", GetMsgUuid());
        return Status::Ok();
    }

    /**
     * @brief 发送异步响应到请求方的 async_uuid 地址。
     *
     * 与 Send() 不同，此方法通过 TransceiverProvider::Get()->SendAsync 发送独立帧而非使用 send_data_handler_ 回调，
     * 适用于异步请求-响应模式中服务端向发起方的响应。
     *
     * @return 成功返回 true，失败返回错误信息。
     */
    BoolResult Response::SendAsync()
    {
        LOG_DEBUG("SendAsync: route={}, msg_uuid={}, async_uuid={}", GetRoute(), GetMsgUuid(),
                  metadata_.GetAsyncUuid());

        bool expected = false;
        if (!MutableState().is_send.compare_exchange_strong(expected, true, std::memory_order_acq_rel,
                                                            std::memory_order_acquire))
        {
            LOG_WARN("Response already sent, msg_uuid={}", GetMsgUuid());
            return Status::Err("response already sent");
        }

        metadata_.SetTimestamp(utils::GenerateTimestamp());
        std::vector<uint8_t> data_vec;
        if (const Status encode_status = DataProc::Encode(*this, data_vec); !encode_status)
        {
            LOG_ERROR("Encode response failed: {}", encode_status.error());
            MutableState().is_send.store(false, std::memory_order_release);
            return EncodeFailure(encode_status, "encode response failed");
        }

        if (auto send_result = TransceiverProvider::Get()->SendAsync(metadata_.GetAsyncUuid(), data_vec); !send_result)
        {
            LOG_ERROR("Send async failed: {}", send_result.error());
            MutableState().is_send.store(false, std::memory_order_release);
            return Status::Err(send_result.error().code(), "send async failed: " + send_result.error().message());
        }

        LOG_DEBUG("Async response sent successfully, msg_uuid={}", GetMsgUuid());
        return Status::Ok();
    }

    Response &Response::SetAsyncUuid(const std::string_view target_uuid)
    {
        metadata_.SetAsyncUuid(target_uuid);
        return *this;
    }

    /** @brief 设置超时时间 */
    Response &Response::SetTimeout(const uint64_t timeout)
    {
        metadata_.SetTimeout(timeout);
        return *this;
    }

    /** @brief 获取超时时间 */
    uint64_t Response::GetTimeout() const
    {
        return metadata_.GetTimeout();
    }

    const std::string &Response::GetAsyncUuid() const
    {
        return metadata_.GetAsyncUuid();
    }

    Response &Response::SetSendDataHandler(const SendDataHandler &send_data_handler)
    {
        send_data_handler_ = send_data_handler;
        return *this;
    }

    Response &Response::SetClientId(const ClientId client_id)
    {
        client_id_ = client_id;
        return *this;
    }

    /** @brief 检查响应是否已发送（原子读取 is_send 标记）。 */
    bool Response::IsSent() const
    {
        return MutableState().is_send.load(std::memory_order_acquire);
    }
} // namespace tyke
