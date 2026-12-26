/**
 * @file metadata_base.h
 * @brief 元数据模板基类 (C++17)。使用CRTP模式提取请求/响应元数据的公共字段和方法。
 * @author Nick
 * @date 2026/04/19
 *
 * 实现要点:
 * - std::string_view 传递 setter/getter 参数
 * - std::optional 表达"键不存在"（单一语义，不是三态）
 * - 结构化绑定遍历 map、if 初始化语句简化查找
 * - 任意 JSON 值保留在 json_headers_map_；既有标量视图在 headers_map_（PROTOCOL.md §6.1/§6.2）
 */

#pragma once

#include <nlohmann/json.hpp>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

#include "tyke/common/json_def.h"
#include "tyke/common/log_def.h"
#include "tyke/common/tyke_def.h"

namespace tyke
{
    namespace detail
    {
        /** @brief 读取已知字符串字段：缺失取默认空串，存在但非字符串判类型不符。 */
        inline BoolResult ReadKnownStringField(const nlohmann::json &j, const char *key, std::string &out,
                                               std::string &why)
        {
            const auto it = j.find(key);
            if (it == j.end())
            {
                out.clear();
                return Status::Ok();
            }
            if (!it->is_string())
            {
                why = std::string("known field \"") + key + "\" must be a JSON string";
                return Status::Err(why);
            }
            out = it->get<std::string>();
            return Status::Ok();
        }

        /** @brief 读取已知无符号整数字段（0..2^64-1）：缺失取 0；null/浮点/字符串/负数/越界判无效。 */
        inline BoolResult ReadKnownUint64Field(const nlohmann::json &j, const char *key, uint64_t &out,
                                               std::string &why)
        {
            const auto it = j.find(key);
            if (it == j.end())
            {
                out = 0;
                return Status::Ok();
            }
            if (it->type() == nlohmann::json::value_t::number_unsigned)
            {
                out = it->get<uint64_t>();
                return Status::Ok();
            }
            if (it->type() == nlohmann::json::value_t::number_integer)
            {
                const int64_t v = it->get<int64_t>();
                if (v < 0)
                {
                    why = std::string("known field \"") + key + "\" must be a non-negative integer";
                    return Status::Err(why);
                }
                out = static_cast<uint64_t>(v);
                return Status::Ok();
            }
            why = std::string("known field \"") + key + "\" must be a JSON integer";
            return Status::Err(why);
        }

        /** @brief 读取已知状态码字段（0..2^32-1）：缺失取 0；null/浮点/字符串/越界判无效。 */
        inline BoolResult ReadKnownStatusField(const nlohmann::json &j, const char *key, uint32_t &out,
                                               std::string &why)
        {
            const auto it = j.find(key);
            if (it == j.end())
            {
                out = 0;
                return Status::Ok();
            }
            if (it->type() == nlohmann::json::value_t::number_unsigned)
            {
                const uint64_t v = it->get<uint64_t>();
                if (v > 0xFFFFFFFFULL)
                {
                    why = std::string("known field \"") + key + "\" out of range [0, 4294967295]";
                    return Status::Err(why);
                }
                out = static_cast<uint32_t>(v);
                return Status::Ok();
            }
            if (it->type() == nlohmann::json::value_t::number_integer)
            {
                const int64_t v = it->get<int64_t>();
                if (v < 0 || v > 0xFFFFFFFFLL)
                {
                    why = std::string("known field \"") + key + "\" out of range [0, 4294967295]";
                    return Status::Err(why);
                }
                out = static_cast<uint32_t>(v);
                return Status::Ok();
            }
            why = std::string("known field \"") + key + "\" must be a JSON integer";
            return Status::Err(why);
        }

        /** @brief 元数据严格 SAX 解析器（PROTOCOL.md §6.1）。
         *
         * 在 nlohmann 的 json_sax_dom_parser 之上增加两项拒绝：
         *  - 非有限浮点（1e400/-1e400 等）→ 记错并中止；
         *  - 整数溢出时 nlohmann 词法器回退为 number_float，但原始 token 不含 '.'/'e'/'E'。
         *    这类值超出 int64/uint64，必须判整帧无效而不是近似为浮点。
         *
         * @tparam BaseSaxT nlohmann::detail::json_sax_dom_parser<...> 具体类型。
         */
        template<typename BaseSaxT>
        class StrictMetadataSax : public BaseSaxT
        {
        public:
            explicit StrictMetadataSax(nlohmann::json &root) : BaseSaxT(root, false, nullptr) {}

            bool number_float(typename BaseSaxT::number_float_t val, const typename BaseSaxT::string_t &raw)
            {
                if (!std::isfinite(val))
                {
                    RecordError("number out of range: " + raw);
                    return false;
                }
                for (const char c : raw)
                {
                    if (c == '.' || c == 'e' || c == 'E')
                    {
                        return BaseSaxT::number_float(val, raw);
                    }
                }
                RecordError("integer out of range: " + raw);
                return false;
            }

            template<class Exception>
            bool parse_error(std::size_t position, const std::string &last_token, const Exception &ex)
            {
                RecordError(ex.what());
                return BaseSaxT::parse_error(position, last_token, ex);
            }

            [[nodiscard]] const std::string &error() const
            {
                return error_;
            }

        private:
            void RecordError(const std::string &message)
            {
                if (error_.empty())
                {
                    error_ = message;
                }
            }
            std::string error_;
        };
    } // namespace detail

    /** @brief 元数据模板基类 (CRTP模式)。
     * @tparam Derived 派生类类型（RequestMetadata 或 ResponseMetadata）。
     *
     * 提供请求/响应共用的字段（模块、路由、UUID、时间戳、超时）及 JSON 序列化。
     * 使用 C++17 结构化绑定和 if-init-statement 优化序列化/查找操作。
     */
    template<typename Derived>
    // 这里的告警来自 __declspec(dllexport)：clang 把 dllexport 类的隐式特殊
    // 成员当成 noexcept，而 unordered_map 的移动构造在 MSVC STL 下不是
    // noexcept，于是报告"异常会从 noexcept 函数逃逸"。不是真实缺陷。
    // NOLINTNEXTLINE(bugprone-exception-escape)
    class MetadataBase
    {
        // 基类只能由派生类构造：MetadataBase 单独实例化没有意义，构造函数
        // 公开还会让 `MetadataBase<X> b;` 这类误用通过编译。
        // 用 private + friend 而不是 protected，是因为 protected 时仍可在
        // 派生类的派生类里构造，却无法阻止外部把基类当独立类型使用。
        MetadataBase() = default;
        friend Derived;

    public:
        /** @brief 获取目标模块名。 */
        [[nodiscard]] const std::string &GetModule() const
        {
            return module_;
        }

        /** @brief 设置目标模块名。返回派生类引用支持链式调用。 */
        Derived &SetModule(const std::string_view module)
        {
            module_ = module;
            return static_cast<Derived &>(*this);
        }

        /** @brief 获取异步回调UUID。 */
        [[nodiscard]] const std::string &GetAsyncUuid() const
        {
            return async_uuid_;
        }

        /** @brief 设置异步回调UUID。 */
        Derived &SetAsyncUuid(const std::string_view async_uuid)
        {
            async_uuid_ = async_uuid;
            return static_cast<Derived &>(*this);
        }

        /** @brief 获取消息UUID。 */
        [[nodiscard]] const std::string &GetMsgUuid() const
        {
            return msg_uuid_;
        }

        /** @brief 设置消息UUID。 */
        Derived &SetMsgUuid(const std::string_view msg_uuid)
        {
            msg_uuid_ = msg_uuid;
            return static_cast<Derived &>(*this);
        }

        /** @brief 获取路由路径。 */
        [[nodiscard]] const std::string &GetRoute() const
        {
            return route_;
        }

        /** @brief 设置路由路径。 */
        Derived &SetRoute(const std::string_view route)
        {
            route_ = route;
            return static_cast<Derived &>(*this);
        }

        /** @brief 获取内容类型。 */
        [[nodiscard]] const std::string &GetContentType() const
        {
            return content_type_;
        }

        /** @brief 设置内容类型。 */
        Derived &SetContentType(const std::string_view content_type)
        {
            content_type_ = content_type;
            return static_cast<Derived &>(*this);
        }

        /** @brief 获取时间戳。 */
        [[nodiscard]] const std::string &GetTimestamp() const
        {
            return timestamp_;
        }

        /** @brief 设置时间戳。 */
        Derived &SetTimestamp(const std::string_view timestamp)
        {
            timestamp_ = timestamp;
            return static_cast<Derived &>(*this);
        }

        /** @brief 获取超时时间(毫秒)。 */
        [[nodiscard]] uint64_t GetTimeout() const
        {
            return timeout_;
        }

        /** @brief 设置超时时间(毫秒)。 */
        Derived &SetTimeout(const uint64_t timeout)
        {
            timeout_ = timeout;
            return static_cast<Derived &>(*this);
        }

        /** @brief 添加自定义头部键值对（既有标量接口，签名保持不变）。
         * @param key 键名（非空）。
         * @param value JSON 变体值。
         * @return 成功返回 true，键为空或异常时返回 nullopt。
         * @note 值同时存入任意 JSON 存储（VariantToJson），因此 GetMetadataJson 也能读到。
         *       不在协议支持域内的值（如 NaN/非法 UTF-8）在编码阶段报 EncodeFailed(18)。
         */
        std::optional<bool> AddMetadata(const std::string_view key, const JsonValue &value)
        {
            if (key.empty())
            {
                return std::nullopt;
            }
            try
            {
                const std::string k(key);
                json_headers_map_[k] = VariantToJson(value);
                headers_map_[k]      = value;
            }
            catch (...)
            {
                LOG_ERROR("Unknown exception in AddMetadata for key={}", std::string(key));
                return std::nullopt;
            }
            return true;
        }

        /** @brief 添加任意 JSON 头部值（对象/数组/null/精确整数/字符串等）。
         * @param key 键名（非空）。
         * @param value nlohmann::json 值，按值保存，不字符串化。
         * @return 成功返回 true，键为空或异常时返回 nullopt。
         * @note 保留键（9 键并集）不覆盖已知字段，编码时跳过；
         *       不在协议支持域内的值在编码阶段报 EncodeFailed(18)。
         */
        std::optional<bool> AddMetadataJson(const std::string_view key, const nlohmann::json &value)
        {
            if (key.empty())
            {
                return std::nullopt;
            }
            try
            {
                const std::string k(key);
                json_headers_map_[k] = value;
                if (auto legacy = JsonToOptionalVariant(value); legacy.has_value())
                {
                    headers_map_[k] = std::move(*legacy);
                }
                else
                {
                    headers_map_.erase(k);
                }
            }
            catch (...)
            {
                LOG_ERROR("Unknown exception in AddMetadataJson for key={}", std::string(key));
                return std::nullopt;
            }
            return true;
        }

        /** @brief 获取自定义头部值（既有标量接口，签名保持不变）。
         * @param key 键名。
         * @return 存在且可表示为标量时返回对应 JSON 值，否则返回 nullopt。
         * @note 嵌套对象/数组不会被字符串化：旧接口返回 nullopt，请用 GetMetadataJson。
         */
        [[nodiscard]] std::optional<JsonValue> GetMetadata(const std::string_view key) const
        {
            if (auto it = headers_map_.find(std::string(key)); it != headers_map_.end())
            {
                return it->second;
            }
            return std::nullopt;
        }

        /** @brief 获取自定义头部的任意 JSON 值。
         * @param key 键名。
         * @return 存在则返回原始 JSON 值（嵌套/数组/null/精确整数），否则返回 nullopt。
         */
        [[nodiscard]] std::optional<nlohmann::json> GetMetadataJson(const std::string_view key) const
        {
            if (auto it = json_headers_map_.find(std::string(key)); it != json_headers_map_.end())
            {
                return it->second;
            }
            return std::nullopt;
        }

        /** @brief 将元数据序列化为 JSON 字符串。
         * @param json_string 输出 JSON 字符串。
         * @return 序列化成功返回 true，失败返回错误信息。
         * @note 已知字段通过 nlohmann::json 自动序列化，自定义头部按任意 JSON 值写出；
         *       不在协议支持域内的值（非有限浮点、越界数、非法 UTF-8）返回错误（上层映射 EncodeFailed）。
         */
        BoolResult ToJsonString(std::string &json_string) const
        {
            try
            {
                // 已知字符串字段必须是合法 UTF-8（PROTOCOL.md §6.2 编码失败）。
                const std::pair<const char *, const std::string *> known_strings[] = {
                    {"module", &module_},
                    {"async_uuid", &async_uuid_},
                    {"msg_uuid", &msg_uuid_},
                    {"route", &route_},
                    {"content_type", &content_type_},
                    {"timestamp", &timestamp_},
                };
                for (const auto &[name, value] : known_strings)
                {
                    if (!IsValidUtf8(*value))
                    {
                        return Status::Err(std::string("metadata field \"") + name + "\" is not valid UTF-8");
                    }
                }
                std::string extra_reason;
                if (const BoolResult extra = static_cast<const Derived *>(this)->ValidateEncodeExtraFields(extra_reason);
                    !extra)
                {
                    return Status::Err(extra_reason);
                }

                nlohmann::json json = *static_cast<const Derived *>(this);
                // 保留字段（9 键并集）不能被自定义 header 覆盖：请求/响应元数据中的
                // 保留键以已知字段为准，也不写出未知的 status/reason 等保留键。
                const auto &reserved = ReservedKeySet();
                for (const auto &[key, value] : json_headers_map_)
                {
                    if (reserved.count(key) != 0)
                    {
                        LOG_WARN("Custom metadata key collides with a reserved field, skipping: {}", key);
                        continue;
                    }
                    if (!IsValidUtf8(key))
                    {
                        return Status::Err("metadata key is not valid UTF-8");
                    }
                    std::string why;
                    if (!ValidateWireJsonValue(value, why))
                    {
                        return Status::Err("metadata value for key \"" + key +
                                           "\" is not representable on the wire: " + why);
                    }
                    json[key] = value;
                }
                // 兼容仅经旧接口写入的条目（正常情况下两条 map 同步，这里做防御性补齐）。
                for (const auto &[key, value] : headers_map_)
                {
                    if (json_headers_map_.count(key) != 0 || reserved.count(key) != 0)
                    {
                        continue;
                    }
                    if (!IsValidUtf8(key))
                    {
                        return Status::Err("metadata key is not valid UTF-8");
                    }
                    const nlohmann::json jval = VariantToJson(value);
                    std::string why;
                    if (!ValidateWireJsonValue(jval, why))
                    {
                        return Status::Err("metadata value for key \"" + key +
                                           "\" is not representable on the wire: " + why);
                    }
                    json[key] = jval;
                }
                json_string = json.dump();
                return Status::Ok();
            }
            catch (const nlohmann::json::exception &e)
            {
                return Status::Err(std::string("JSON serialization error: ") + e.what());
            }
            catch (const std::exception &e)
            {
                return Status::Err(std::string("Serialization failed: ") + e.what());
            }
        }

        /** @brief 从 JSON 字符串反序列化元数据。
         * @param json_string 输入的 JSON 字符串。
         * @return 反序列化成功返回 true，解析失败返回错误信息。
         * @note 严格按 PROTOCOL.md §6.1 解析：拒绝非法 UTF-8、孤立代理项、BOM、
         *       溢出整数/浮点、非对象与尾随垃圾；已知字段类型不符或越界判失败；
         *       未知键按任意 JSON 值结构化保留；上一次的 headers 被整体替换。
         */
        BoolResult FromJsonString(const std::string &json_string)
        {
            try
            {
                // BOM 不属于 JSON 空白（RFC 8259）；三侧统一拒收。
                if (json_string.size() >= 3 && static_cast<unsigned char>(json_string[0]) == 0xEF &&
                    static_cast<unsigned char>(json_string[1]) == 0xBB &&
                    static_cast<unsigned char>(json_string[2]) == 0xBF)
                {
                    return Status::Err("JSON parse error: unexpected UTF-8 BOM");
                }

                using Adapter = decltype(nlohmann::detail::input_adapter(json_string));
                using BaseSax = nlohmann::detail::json_sax_dom_parser<nlohmann::json, Adapter>;

                nlohmann::json json;
                detail::StrictMetadataSax<BaseSax> sax(json);
                Adapter adapter = nlohmann::detail::input_adapter(json_string);
                nlohmann::detail::parser<nlohmann::json, Adapter> parser(std::move(adapter), nullptr, false, false);
                const bool ok = parser.sax_parse(&sax, true);
                if (!ok || sax.is_errored())
                {
                    const std::string detail = sax.error().empty() ? std::string("invalid JSON") : sax.error();
                    return Status::Err("JSON parse error: " + detail);
                }
                if (!json.is_object())
                {
                    return Status::Err("JSON parse error: metadata must be a JSON object");
                }
                std::unordered_map<std::string, nlohmann::json> new_json_headers;
                std::unordered_map<std::string, JsonValue> new_legacy_headers;
                const auto &reserved = ReservedKeySet();
                for (auto it = json.begin(); it != json.end(); ++it)
                {
                    const std::string &key = it.key();
                    if (reserved.count(key) != 0)
                    {
                        continue;
                    }
                    new_json_headers[key] = it.value();
                    if (auto legacy = JsonToOptionalVariant(it.value()); legacy.has_value())
                    {
                        new_legacy_headers[key] = std::move(*legacy);
                    }
                }

                if (const BoolResult known = static_cast<Derived *>(this)->ApplyKnownFields(json); !known)
                {
                    return known;
                }
                json_headers_map_ = std::move(new_json_headers);
                headers_map_      = std::move(new_legacy_headers);
                return Status::Ok();
            }
            catch (const nlohmann::json::exception &e)
            {
                return Status::Err(std::string("JSON parse error: ") + e.what());
            }
            catch (const std::exception &e)
            {
                return Status::Err(std::string("Deserialization failed: ") + e.what());
            }
        }

        /** @brief 清除所有字段和自定义头部，恢复默认状态。 */
        void Clear()
        {
            module_.clear();
            async_uuid_.clear();
            msg_uuid_.clear();
            route_.clear();
            content_type_.clear();
            timestamp_.clear();
            timeout_ = 0;
            headers_map_.clear();
            json_headers_map_.clear();
            static_cast<Derived *>(this)->ResetKnownFields();
        }

    protected:
        /** @brief 9 个保留键的并集（请求 7 键 ∪ 响应 9 键）。 */
        static const std::unordered_set<std::string> &ReservedKeySet()
        {
            static const std::unordered_set<std::string> set = {
                "module", "async_uuid", "msg_uuid", "route", "content_type",
                "timestamp", "timeout", "status", "reason"};
            return set;
        }

        std::string module_;
        std::string async_uuid_;
        std::string msg_uuid_;
        std::string route_;
        std::string content_type_;
        std::string timestamp_;
        uint64_t timeout_ = 0;
        /** @brief 既有标量视图（兼容 AddMetadata/GetMetadata）。 */
        std::unordered_map<std::string, JsonValue> headers_map_;
        /** @brief 任意 JSON 值保留（AddMetadataJson/GetMetadataJson 与解析结果）。 */
        std::unordered_map<std::string, nlohmann::json> json_headers_map_;
    };
} // namespace tyke
