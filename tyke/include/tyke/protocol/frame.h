/**
 * @file frame.h
 * @brief IPC 帧解析与分片重组声明。提供消息帧的构建、解析及大消息分片重组功能。
 * @author Nick
 * @date 2026/04/19
 *
 * @details
 * 本模块提供 IPC 传输层的分帧能力（与加密无关），主要特性包括：
 * - 帧格式：[4B total_len (LE)][1B frame_type][payload]
 * - 大消息分片：>64KB 消息按 64KB 切片，每片带 [total_size][offset] 头用于重组
 * - 最大帧载荷：1MB
 *
 * @note 自 2026-06 起，IPC 传输不再使用加密，所有帧载荷为明文。
 */


#pragma once

#include "tyke/common/tyke_export.h"

#include <cstdint>
#include <vector>

#include "tyke/common/tyke_def.h"
#include "tyke/common/protocol_limits.h"

namespace tyke::frame
{
    /// @brief 数据帧类型（单帧消息）
    constexpr uint8_t kMsgData = 0x03;

    /// @brief 分片数据帧类型（大消息分片）
    constexpr uint8_t kMsgDataFragment = 0x04;

    /// @brief 批量帧类型（载荷为多个以 [4B len][msg] 前缀的子消息）
    constexpr uint8_t kMsgBatch = 0x05;

    /// @brief 批量帧中的子消息数量上限（防 DoS），来自 common 层的唯一协议定义。
    constexpr uint32_t kMaxBatchCount = kProtocolMaxBatchCount;

    /// @brief 最大帧载荷长度（1 MiB），来自 common 层的唯一协议定义。
    constexpr uint32_t kMaxFramePayloadLen = kProtocolMaxFramePayloadLen;

    /// @brief 帧头大小（5B: total_len[4] + frame_type[1]）。
    ///
    /// 注意与 `kFragmentHeaderSize` 区分：后者是**分片载荷内部**的前缀，
    /// 本身已经包含在帧载荷里。
    constexpr uint32_t kFrameHeaderSize = 5;

    /// @brief 分片块大小（64 KiB），来自 common 层的唯一协议定义。
    constexpr uint32_t kFragmentChunkSize = kProtocolFragmentChunkSize;

    /// @brief 分片头大小（8B: total_size[4] + offset[4]）
    constexpr uint32_t kFragmentHeaderSize = 8;

    /// @brief 分片重组后的逻辑消息最大大小（1 MiB），防止恶意 totalSize 触发 OOM。
    /// 与 core 层的编码上限引用同一个 common 常量。
    constexpr uint32_t kMaxMessageSize = kProtocolMaxMessageLen;


    /**
     * @class FrameParser
     * @brief 帧解析器，提供帧构建和解析功能。
     *
     * 帧格式：[4B total_len (LE)][1B frame_type][payload]
     * - total_len: 载荷长度（1B frame_type + payload 字节数，不含 4B 长度字段本身）
     * - frame_type: 帧类型（kMsgData / kMsgDataFragment）
     * - payload: 帧载荷（明文）
     */
    class TYKE_API FrameParser
    {
    public:
        /**
         * @brief 构建帧。
         *
         * @param type 帧类型
         * @param payload 载荷数据
         *
         * @return std::vector<uint8_t> 完整的帧数据
         */
        /// 载荷超过 kMaxFramePayloadLen 时返回空向量（避免 total_len 截断）；
        /// 需要明确错误时使用 BuildFrameChecked。
        static std::vector<uint8_t> BuildFrame(uint8_t type, const std::vector<uint8_t> &payload);

        /// @brief 构建帧并校验载荷上限（≤ kMaxFramePayloadLen）。
        static BoolResult BuildFrameChecked(uint8_t type, const std::vector<uint8_t> &payload,
                                            std::vector<uint8_t> &frame);

        /**
         * @brief 从缓冲区按游标提取一帧，不搬移数据
         *
         * 只把帧载荷拷进 `payload`，并推进 `cursor`：成功时前进整帧长度，
         * 坏帧头时前进 4 字节，半帧（载荷不足）时保持不变。调用方在同一缓冲区
         * 上反复调用（cursor 跨调用累积），最后用 `SkipConsumed` 一次性摘除已
         * 消费前缀，避免逐帧 erase 队首的 O(n) 搬移。
         *
         * @param buffer 只读输入缓冲区（不会修改）
         * @param cursor [in,out] 下一次解析的起始偏移
         * @param type [out] 帧类型
         * @param payload [out] 载荷
         * @return 成功返回 true；坏帧头或数据不完整返回错误（见 cursor 变化）
         */
        static BoolResult ExtractFrameAt(const std::vector<uint8_t> &buffer, size_t &cursor,
                                         uint8_t &type, std::vector<uint8_t> &payload);

        /// @brief 摘除缓冲区已消费的前缀返回实际摘除字节数。
        static size_t SkipConsumed(std::vector<uint8_t> &buffer, size_t consumed);

        /**
         * @brief 编码32位小端整数。
         *
         * @param val 要编码的值
         * @param out 输出缓冲区
         */
        static void EncodeLe32(uint32_t val, std::vector<uint8_t> &out);

        /**
         * @brief 解码32位小端整数。
         *
         * @param data 数据指针（至少4字节）
         *
         * @return uint32_t 解码后的值
         */
        static uint32_t DecodeLe32(const uint8_t *data);

        /**
         * @brief 构建批量帧载荷：拼接多个 [4B len][msg] 子消息。
         *
         * @param msgs 各子消息的完整字节（28B 协议头 + metadata + content）
         * @param out 输出：批量载荷（不含帧头/帧类型）
         * @return 成功返回 true；子消息数超过上限返回 false。
         */
        static bool BuildBatchPayload(const std::vector<std::vector<uint8_t>> &msgs, std::vector<uint8_t> &out);

        /**
         * @brief 解析批量帧载荷：拆出所有 [4B len][msg] 子消息。
         *
         * @param payload 批量载荷
         * @param msgs [out] 拆出的子消息
         * @return 成功返回 true；载荷损坏或子消息数超限返回 false。
         */
        static bool ParseBatchPayload(const std::vector<uint8_t> &payload, std::vector<std::vector<uint8_t>> &msgs);
    };

    /**
     * @class FragmentReassembler
     * @brief 大消息分片重组状态机
     *
     * - `total_size` 必须在本条消息的所有分片间保持一致；
     * - `offset` 必须等于已接收字节数（不允许重复、空洞、乱序）；
     * - `offset + chunk <= total_size`，且 `total_size <= kMaxMessageSize`；
     * - 收到 `offset == 0` 分片时视为新消息开始（重置之前未完成的状态）。
     *
     * 该类不是线程安全的：调用方需保证同一条连接的分片按读循环顺序串行进入。
     */
    class TYKE_API FragmentReassembler
    {
    public:
        /**
         * @brief 追加一个分片载荷（8B `[total_size][offset]` + chunk）。
         *
         * 直接按指针读取，不再先构造 chunk 向量
         *
         * @param payload 分片载荷起始地址
         * @param size 载荷字节数
         * @return 成功时携带"本条消息是否已完整"（true=已收齐，可 TakeMessage）；
         *         校验失败（分片不连续/越界/长度漂移）返回错误，调用方应断开该连接。
         * @note 返回类型是 `TResult<bool>`：与 `BoolResult`（Status）不同，这里
         *       "成功但未收齐"不是失败，不能压成 bool。
         */
        TResult<bool> Append(const uint8_t *payload, size_t size);

        /// @brief `std::vector` 便捷重载，语义同上。
        TResult<bool> Append(const std::vector<uint8_t> &payload);

        /// @brief 当前是否已收齐一条完整消息（`Append` 返回 true 后为 true）。
        [[nodiscard]] bool IsComplete() const
        {
            return total_ != 0 && received_ == total_;
        }

        /// @brief 取出完整消息并复位状态；未完成时返回空 vector。
        std::vector<uint8_t> TakeMessage();

        /// @brief 丢弃未完成的重组状态（连接关闭时调用）。
        void Reset();

    private:
        std::vector<uint8_t> buffer_;
        uint32_t total_    = 0;
        uint32_t received_ = 0;
    };
} // namespace tyke::frame
