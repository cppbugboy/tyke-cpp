/**
 * @file request_metadata.cpp
 * @brief 请求元数据实现。提供 to_json/from_json 序列化及 JSON key 集合定义。
 * @author Nick
 * @date 2026/04/19
 */

#include "tyke/core/request_metadata.h"

namespace tyke
{
    /** @brief 将 RequestMetadata 序列化为 JSON 对象。 */
    void to_json(nlohmann::json &j, const RequestMetadata &t)
    {
        j = nlohmann::json{
            {"module", t.module_},
            {"async_uuid", t.async_uuid_},
            {"msg_uuid", t.msg_uuid_},
            {"route", t.route_},
            {"content_type", t.content_type_},
            {"timestamp", t.timestamp_},
            {"timeout", t.timeout_}};
    }

    /** @brief 从 JSON 对象反序列化为 RequestMetadata。
     * @note 兼容接口（宽松）；协议解码路径使用 MetadataBase::FromJsonString 的严格校验。 */
    void from_json(const nlohmann::json &j, RequestMetadata &t)
    {
        t.module_       = j.value("module", std::string{});
        t.async_uuid_   = j.value("async_uuid", std::string{});
        t.msg_uuid_     = j.value("msg_uuid", std::string{});
        t.route_        = j.value("route", std::string{});
        t.content_type_ = j.value("content_type", std::string{});
        t.timestamp_    = j.value("timestamp", std::string{});
        t.timeout_      = j.value("timeout", uint64_t{});
    }

    /** @brief 严格校验并写入请求已知字段（PROTOCOL.md §6.1）。 */
    BoolResult RequestMetadata::ApplyKnownFields(const nlohmann::json &j)
    {
        std::string module;
        std::string async_uuid;
        std::string msg_uuid;
        std::string route;
        std::string content_type;
        std::string timestamp;
        uint64_t timeout = 0;
        std::string why;

        if (const BoolResult r = detail::ReadKnownStringField(j, "module", module, why); !r)
            return r;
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

        module_       = std::move(module);
        async_uuid_   = std::move(async_uuid);
        msg_uuid_     = std::move(msg_uuid);
        route_        = std::move(route);
        content_type_ = std::move(content_type);
        timestamp_    = std::move(timestamp);
        timeout_      = timeout;
        return Status::Ok();
    }

    BoolResult RequestMetadata::ValidateEncodeExtraFields(std::string &reason) const
    {
        static_cast<void>(reason);
        return Status::Ok();
    }

    void RequestMetadata::ResetKnownFields()
    {
    }

    /** @brief 返回 RequestMetadata JSON 序列化涉及的 key 集合（用于差异比对等场景）。 */
    const std::unordered_set<std::string> &RequestMetadata::JsonKeySet()
    {
        static const std::unordered_set<std::string> set = {
            "module", "async_uuid", "msg_uuid", "route",
            "content_type", "timeout", "timestamp"};
        return set;
    }
} // namespace tyke
