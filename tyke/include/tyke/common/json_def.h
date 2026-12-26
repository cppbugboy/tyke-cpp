/**
 * @file json_def.h
 * @brief JSON转换工具与动态类型定义 (C++17)。
 *        定义JsonValue变体类型及其与nlohmann::json之间的双向转换函数，
 *        以及协议元数据域的 UTF-8 / 数值校验辅助函数。
 * @author Nick
 * @date 2026/04/19
 *
 * @details
 * JsonValue是一个类型安全的变体类型，支持以下JSON兼容类型：
 * - std::monostate (null)
 * - bool
 * - int
 * - long long
 * - double
 * - std::string
 *
 * 用于元数据(headers)的动态类型存储与JSON序列化/反序列化。
 * 任意 JSON 值（嵌套对象/数组/null/精确整数）的保留见 JsonToOptionalVariant
 * 与 MetadataBase 的 AddMetadataJson/GetMetadataJson（PROTOCOL.md §6.1/§6.2）。
 *
 * 实现要点:
 * - std::variant 承载六种类型，std::visit + constexpr if 做编译期类型分发
 */

#pragma once

#include <cmath>
#include <cstdint>
#include <limits>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <variant>

/**
 * @brief JSON值变体类型，支持null、bool、int、long long、double、string六种类型
 */
using JsonValue = std::variant<std::monostate, bool, int, long long, double, std::string>;

/**
 * @brief 将JsonValue变体转换为nlohmann::json对象
 * @param v 源变体值
 * @return nlohmann::json 对应的JSON对象（null/boolean/integer/float/string）
 * @note 使用std::visit + constexpr if在编译期展开所有类型分支，无运行时开销
 */
inline nlohmann::json VariantToJson(const JsonValue &v)
{
    return std::visit(
        [](auto &&arg) -> nlohmann::json {
            using T = std::decay_t<decltype(arg)>;
            if constexpr (std::is_same_v<T, std::monostate>)
                return nullptr;
            else
                return arg;
        },
        v);
}

/**
 * @brief 将nlohmann::json对象转换为JsonValue变体
 * @param j 源JSON对象
 * @return JsonValue 对应的变体值
 * @note 按null -> bool -> integer -> float -> string顺序检查类型；
 *       无法匹配的类型会被dump为JSON字符串后存放。
 *       这是保持既有公开行为的兼容接口；元数据解析内部改用
 *       JsonToOptionalVariant，不再把嵌套值字符串化。
 */
inline JsonValue JsonToVariant(const nlohmann::json &j)
{
    if (j.is_null())
        return std::monostate{};
    if (j.is_boolean())
        return j.get<bool>();
    if (j.is_number_integer())
        return j.get<long long>();
    if (j.is_number_float())
        return j.get<double>();
    if (j.is_string())
        return j.get<std::string>();
    return j.dump();
}

/**
 * @brief 将nlohmann::json标量转换为JsonValue；非标量或无法无损表示时返回 nullopt。
 *
 * 供既有标量 getter 兼容层使用：嵌套对象/数组/二进制不 dump 成字符串；
 * 超过 int64 上限的无符号整数在 JsonValue 中没有精确表示，返回 nullopt
 * （调用方用 GetMetadataJson 读取精确值）。
 *
 * @param j 源JSON对象
 * @return 成功返回对应变体值；非标量或不可精确表示时返回 std::nullopt
 */
inline std::optional<JsonValue> JsonToOptionalVariant(const nlohmann::json &j)
{
    if (j.is_null())
        return JsonValue{std::monostate{}};
    if (j.is_boolean())
        return JsonValue{j.get<bool>()};
    if (j.type() == nlohmann::json::value_t::number_unsigned)
    {
        const uint64_t v = j.get<uint64_t>();
        if (v > static_cast<uint64_t>((std::numeric_limits<int64_t>::max)()))
            return std::nullopt;
        return JsonValue{static_cast<long long>(v)};
    }
    if (j.type() == nlohmann::json::value_t::number_integer)
        return JsonValue{j.get<long long>()};
    if (j.is_number_float())
        return JsonValue{j.get<double>()};
    if (j.is_string())
        return JsonValue{j.get<std::string>()};
    return std::nullopt;
}

/**
 * @brief 校验一段字节是否为合法 UTF-8（拒绝过长编码、代理项码点与超出 U+10FFFF 的码点）。
 * @param s 待校验字节序列
 * @return 合法返回 true
 */
inline bool IsValidUtf8(const std::string_view s)
{
    const auto *p  = reinterpret_cast<const unsigned char *>(s.data());
    const size_t n = s.size();
    size_t i       = 0;
    while (i < n)
    {
        const unsigned char c = p[i];
        if (c < 0x80)
        {
            ++i;
            continue;
        }
        size_t len  = 0;
        uint32_t cp = 0;
        if ((c & 0xE0) == 0xC0)
        {
            len = 2;
            cp  = static_cast<uint32_t>(c & 0x1F);
        }
        else if ((c & 0xF0) == 0xE0)
        {
            len = 3;
            cp  = static_cast<uint32_t>(c & 0x0F);
        }
        else if ((c & 0xF8) == 0xF0)
        {
            len = 4;
            cp  = static_cast<uint32_t>(c & 0x07);
        }
        else
        {
            return false;
        }
        if (i + len > n)
            return false;
        for (size_t k = 1; k < len; ++k)
        {
            const unsigned char cc = p[i + k];
            if ((cc & 0xC0) != 0x80)
                return false;
            cp = (cp << 6) | static_cast<uint32_t>(cc & 0x3F);
        }
        if (len == 2 && cp < 0x80)
            return false;
        if (len == 3 && cp < 0x800)
            return false;
        if (len == 4 && cp < 0x10000)
            return false;
        if (cp > 0x10FFFF)
            return false;
        if (cp >= 0xD800 && cp <= 0xDFFF)
            return false;
        i += len;
    }
    return true;
}

/**
 * @brief 校验 JSON 值是否在协议元数据支持域内（PROTOCOL.md §6.1/§6.2 编码侧）。
 *
 * 支持域：null、bool、合法 UTF-8 字符串、int64/uint64 整数、有限 binary64 浮点，
 * 以及由它们递归组成的数组/对象（对象键必须是合法 UTF-8）。
 * 非有限浮点、非法 UTF-8 字符串/键、二进制/已丢弃值均不在支持域内。
 *
 * @param j 待校验的 JSON 值
 * @param reason 失败时写入原因
 * @return 在支持域内返回 true
 */
inline bool ValidateWireJsonValue(const nlohmann::json &j, std::string &reason)
{
    switch (j.type())
    {
        case nlohmann::json::value_t::null:
        case nlohmann::json::value_t::boolean:
        case nlohmann::json::value_t::number_integer:
        case nlohmann::json::value_t::number_unsigned:
            return true;
        case nlohmann::json::value_t::number_float:
            if (!std::isfinite(j.get<double>()))
            {
                reason = "non-finite floating point value";
                return false;
            }
            return true;
        case nlohmann::json::value_t::string:
            if (!IsValidUtf8(j.get_ref<const std::string &>()))
            {
                reason = "string is not valid UTF-8";
                return false;
            }
            return true;
        case nlohmann::json::value_t::array:
        {
            size_t index = 0;
            for (const auto &item : j)
            {
                std::string item_reason;
                if (!ValidateWireJsonValue(item, item_reason))
                {
                    reason = "array element " + std::to_string(index) + ": " + item_reason;
                    return false;
                }
                ++index;
            }
            return true;
        }
        case nlohmann::json::value_t::object:
        {
            for (auto it = j.begin(); it != j.end(); ++it)
            {
                if (!IsValidUtf8(it.key()))
                {
                    reason = "JSON object key is not valid UTF-8";
                    return false;
                }
                std::string item_reason;
                if (!ValidateWireJsonValue(it.value(), item_reason))
                {
                    reason = "value for key \"" + it.key() + "\": " + item_reason;
                    return false;
                }
            }
            return true;
        }
        case nlohmann::json::value_t::binary:
        case nlohmann::json::value_t::discarded:
        default:
            reason = "unsupported JSON value type";
            return false;
    }
}
