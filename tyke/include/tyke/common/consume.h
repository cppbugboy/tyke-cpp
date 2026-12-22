/**
 * @file consume.h
 * @brief 接收回调的"消费结论"（跨层词汇）。
 *
 * @details
 * 语义与"消费了多少字节"是两件独立的事：只说字节数时，"0 字节"既可能
 * 表示"数据不完整，再等等"，也可能表示"数据非法，丢掉"——两种处理方式
 * 完全相反（保留缓冲 vs 丢弃缓冲），压成一个数字必然有一方解读错误。
 *
 * 自 v1.1 起从 `tyke/ipc/ipc_def.h` 迁到 common：它描述的是"上层如何消费
 * 一条消息"，与具体传输机制无关，业务层（core）的公开头需要它。
 */

#pragma once

#include <cstdint>

namespace tyke
{
    /// @brief 回调处理完一段数据后的三种结果。
    enum class ConsumeState : uint8_t
    {
        kIncomplete, ///< 数据不完整，保留未消费字节等待更多数据
        kDiscard,    ///< 数据确认非法，整段丢弃
        kConsumed,   ///< 已消费 `consumed` 字节（小于输入长度时保留剩余）
    };

    /// @brief 回调的消费结果：状态 + 字节数。
    struct ConsumeResult
    {
        ConsumeState state = ConsumeState::kIncomplete;
        uint32_t consumed  = 0;

        /// @brief 数据不完整，等待更多数据。
        static ConsumeResult Incomplete()
        {
            return ConsumeResult{};
        }

        /// @brief 数据确认非法，整段丢弃。
        static ConsumeResult Discard()
        {
            ConsumeResult r;
            r.state = ConsumeState::kDiscard;
            return r;
        }

        /// @brief 消费 `n` 字节；`n < 输入长度` 时保留剩余字节。
        static ConsumeResult Consumed(const uint32_t n)
        {
            ConsumeResult r;
            r.state    = ConsumeState::kConsumed;
            r.consumed = n;
            return r;
        }
    };
} // namespace tyke
