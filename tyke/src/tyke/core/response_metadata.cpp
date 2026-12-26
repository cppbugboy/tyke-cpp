/**
 * @file response_metadata.cpp
 * @brief 响应元数据实现。包含状态码/原因管理、JSON 序列化及 key 集合定义。
 * @author Nick
 * @date 2026/04/19
 */

#include "tyke/core/response_metadata.h"

namespace tyke
{
    StatusCode ResponseMetadata::GetStatus() const
    {
        return status_;
    }

    ResponseMetadata &ResponseMetadata::SetStatus(StatusCode status)
    {
        status_ = status;
        return *this;
    }

    const std::string &ResponseMetadata::GetReason() const
    {
        return reason_;
    }

    ResponseMetadata &ResponseMetadata::SetReason(std::string_view reason)
    {
        reason_ = reason;
        return *this;
    }

    /** @brief 将 ResponseMetadata 序列化为 JSON 对象（包含 status/reason 额外字段）。 */
    void to_json(nlohmann::json &j, const ResponseMetadata &t)
    {
        j = nlohmann::json{
            {"module", t.module_},
            {"async_uuid", t.async_uuid_},
            {"msg_uuid", t.msg_uuid_},
            {"route", t.route_},
            {"content_type", t.content_type_},
            {"timestamp", t.timestamp_},
            {"status", t.status_},
            {"reason", t.reason_},
            {"timeout", t.timeout_}};
    }

    /** @brief 从 JSON 对象反序列化为 ResponseMetadata。
     * @note 兼容接口（宽松）；协议解码路径使用 MetadataBase::FromJsonString 的严格校验。 */
    void from_json(const nlohmann::json &j, ResponseMetadata &t)
    {
        t.module_       = j.value("module", std::string{});
        t.async_uuid_   = j.value("async_uuid", std::string{});
        t.msg_uuid_     = j.value("msg_uuid", std::string{});
        t.route_        = j.value("route", std::string{});
        t.content_type_ = j.value("content_type", std::string{});
        t.timestamp_    = j.value("timestamp", std::string{});
        t.status_       = j.value("status", StatusCode::kNone);
        t.reason_       = j.value("reason", std::string{});
        t.timeout_      = j.value("timeout", uint64_t{});
    }

    /** @brief 严格校验并写入响应已知字段（PROTOCOL.md §6.1）。 */
    BoolResult ResponseMetadata::ApplyKnownFields(const nlohmann::json &j)
    {
        std::string module;
        std::string async_uuid;
        std::string msg_uuid;
        std::string route;
        std::string content_type;
        std::string timestamp;
        std::string reason;
        uint64_t timeout = 0;
        uint32_t status  = 0;
        std::string why;

        if (!detail::ReadKnownStringField(j, "module", module, why))
            return Status::Err(why);
        if (!detail::ReadKnownStringField(j, "async_uuid", async_uuid, why))
            return Status::Err(why);
        if (!detail::ReadKnownStringField(j, "msg_uuid", msg_uuid, why))
            return Status::Err(why);
        if (!detail::ReadKnownStringField(j, "route", route, why))
            return Status::Err(why);
        if (!detail::ReadKnownStringField(j, "content_type", content_type, why))
            return Status::Err(why);
        if (!detail::ReadKnownStringField(j, "timestamp", timestamp, why))
            return Status::Err(why);
        if (!detail::ReadKnownUint64Field(j, "timeout", timeout, why))
            return Status::Err(why);
        if (!detail::ReadKnownStatusField(j, "status", status, why))
            return Status::Err(why);
        if (!detail::ReadKnownStringField(j, "reason", reason, why))
            return Status::Err(why);

        module_       = std::move(module);
        async_uuid_   = std::move(async_uuid);
        msg_uuid_     = std::move(msg_uuid);
        route_        = std::move(route);
        content_type_ = std::move(content_type);
        timestamp_    = std::move(timestamp);
        timeout_      = timeout;
        status_       = static_cast<StatusCode>(status);
        reason_       = std::move(reason);
        return Status::Ok();
    }

    BoolResult ResponseMetadata::ValidateEncodeExtraFields(std::string &reason) const
    {
        if (!IsValidUtf8(reason_))
        {
            reason = "metadata field \"reason\" is not valid UTF-8";
            return Status::Err(reason);
        }
        return Status::Ok();
    }

    void ResponseMetadata::ResetKnownFields()
    {
        status_ = StatusCode::kNone;
        reason_.clear();
    }

    /** @brief 返回 ResponseMetadata JSON 序列化涉及的 key 集合。 */
    const std::unordered_set<std::string> &ResponseMetadata::JsonKeySet()
    {
        static const std::unordered_set<std::string> set = {
            "module", "async_uuid", "msg_uuid", "route", "content_type",
            "timestamp", "timeout", "status", "reason"};
        return set;
    }
} // namespace tyke
