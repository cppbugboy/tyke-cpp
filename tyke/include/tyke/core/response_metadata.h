/**
 * @file response_metadata.h
 * @brief 响应元数据声明。继承MetadataBase，额外包含状态码和原因描述。
 * @author Nick
 * @date 2026/04/19
 */

#pragma once

#include <nlohmann/json.hpp>
#include <string>
#include <string_view>
#include <unordered_set>

#include "tyke/core/metadata_base.h"

namespace tyke
{
    /** @brief 响应元数据。继承 MetadataBase，额外包含状态码和原因描述。
     * @note 通过 CRTP 模式共享 MetadataBase 的通用字段和方法。
     */
    // dllexport 类的隐式特殊成员被 clang 当作 noexcept 引起的误报，见
    // metadata_base.h 同名说明。
    // NOLINTNEXTLINE(bugprone-exception-escape)
    class ResponseMetadata : public MetadataBase<ResponseMetadata>
    {
    public:
        // 同 RequestMetadata：基类构造函数为 private + friend，派生类必须提供
        // 用户提供的构造函数，不能用 `= default`。
        ResponseMetadata() {}

        /** @brief 获取响应状态码。 */
        [[nodiscard]] StatusCode GetStatus() const;
        /** @brief 设置响应状态码。 */
        ResponseMetadata &SetStatus(StatusCode status);

        /** @brief 获取响应原因描述。 */
        [[nodiscard]] const std::string &GetReason() const;
        /** @brief 设置响应原因描述。 */
        ResponseMetadata &SetReason(std::string_view reason);

        friend void to_json(nlohmann::json &j, const ResponseMetadata &t);
        friend void from_json(const nlohmann::json &j, ResponseMetadata &t);

        /** @brief 返回已注册的 JSON 键名集合（含 status、reason）。 */
        static const std::unordered_set<std::string> &JsonKeySet();

    private:
        friend class MetadataBase<ResponseMetadata>;

        /** @brief 严格校验并写入响应已知字段（PROTOCOL.md §6.1）：模块/路由/原因等为字符串，
         *         timeout 为 0..2^64-1 的非负整数，status 为 0..2^32-1 的整数；
         *         缺失取默认值，类型不符或越界判失败。
         * @note 先全部校验到局部变量，全部通过后再写入，失败不产生部分修改。 */
        BoolResult ApplyKnownFields(const nlohmann::json &j);
        /** @brief 编码前校验响应专属字符串字段（reason）为合法 UTF-8。 */
        BoolResult ValidateEncodeExtraFields(std::string &reason) const;
        /** @brief 清除响应专属字段（status 归零、reason 清空）。 */
        void ResetKnownFields();

        StatusCode status_ = StatusCode::kNone;
        std::string reason_;
    };
} // namespace tyke
