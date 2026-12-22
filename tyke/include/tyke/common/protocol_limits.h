/**
 * @file protocol_limits.h
 * @brief 线协议的长度上限常量（唯一来源）。
 *
 * 这些数值同时约束三层：core 的编解码、ipc 的帧处理与分片重组、以及
 * 对端的接收校验。任何一层单独改动都会造成"本端认为合法、对端拒绝"
 * 的不一致，因此统一放在 common 层（core 与 ipc 都依赖 common）。
 *
 * 数值定义见 PROTOCOL.md §8：元数据段 256 KiB、内容段 1 MiB、
 * 单帧载荷 1 MiB、分片重组后的逻辑消息 1 MiB。
 *
 * @note 本文件只包含纯常量，不 include 任何头文件，可被任意层引用。
 */

#pragma once

#include <cstdint>

namespace tyke
{
    /// @brief 元数据 JSON 段的字节上限（256 KiB）。
    constexpr uint32_t kProtocolMaxMetadataLen = 256 * 1024;

    /// @brief 内容二进制段的字节上限（1 MiB）。
    constexpr uint32_t kProtocolMaxContentLen = 1 * 1024 * 1024;

    /// @brief 单帧载荷的字节上限（1 MiB），超出即触发分片。
    constexpr uint32_t kProtocolMaxFramePayloadLen = 1 * 1024 * 1024;

    /// @brief 分片重组后的整条逻辑消息上限（1 MiB）。
    ///
    /// 注意它与 `kProtocolMaxContentLen` 是**两个不同的上限**：
    /// 整条逻辑消息 = 28B 头 + 元数据 + 内容，因此内容实际可用上限约为
    /// `1 MiB - 28B - 元数据长度`。
    constexpr uint32_t kProtocolMaxMessageLen = 1 * 1024 * 1024;

    /// @brief 分片块大小（64 KiB）。
    constexpr uint32_t kProtocolFragmentChunkSize = 64 * 1024;

    /// @brief 批量帧中的子消息数量上限（防 DoS 放大）。
    constexpr uint32_t kProtocolMaxBatchCount = 1024;
} // namespace tyke
