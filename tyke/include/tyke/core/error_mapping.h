/**
 * @file error_mapping.h
 * @brief 内部错误码 → 业务状态码的单向映射（框架内唯一允许跨两套码的地方）。
 *
 * 为什么需要它：框架内部的失败（传输断开、解析失败、超长、背压……）在"需要
 * 给对方回一条业务错误响应"时必须表现为 `StatusCode`——那是唯一上线路的错误码。
 * 映射规则集中在这里，避免每个调用点各写一套 switch 而漂移。
 *
 * **不存在反向映射**：业务状态码不驱动框架内部行为（业务码是"给对方看的答案"，
 * 不是"框架该怎么重试"的输入）。
 *
 * @author Nick
 * @date 2026/12/15
 */

#pragma once

#include "tyke/common/result.h"
#include "tyke/common/tyke_def.h"

namespace tyke
{
    /**
     * @brief 把内部失败分类映射为对外的业务状态码
     *
     * 映射原则：对端能据此采取行动的信息要保留（超时→kTimeout、过载→kOverloaded，
     * 两者都是"可延后重试"）；"数据本身有问题"→kContentError；其余内部原因
     * 不外泄细节，统一 kInternalError，避免把内部实现暴露给业务对端。
     */
    StatusCode ToStatusCode(InternalErrorCode code) noexcept;
} // namespace tyke
