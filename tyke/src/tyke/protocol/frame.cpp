/**
 * @file frame.cpp
 * @brief IPC 帧解析与分片重组实现。
 *
 * 帧格式：
 * - 4 字节小端总长度（含类型字节）
 * - 1 字节类型（kMsgData 或 kMsgDataFragment）
 * - [total_len - 1] 字节载荷
 *
 * 分片载荷格式：
 * - 4 字节小端原始消息总大小
 * - 4 字节小端当前分片偏移
 * - [剩余] 分片数据块
 *
 * @author Nick
 * @date 2026/04/19
 */

#include "tyke/protocol/frame.h"

#include <algorithm>
#include <cstring>
#include <string>

#include "tyke/common/log_def.h"

namespace tyke::frame
{
    /** @brief 以小端序编码 32 位无符号整数到输出向量。 */
    static void EncodeLe32Impl(const uint32_t val, std::vector<uint8_t> &out)
    {
        out.push_back(static_cast<uint8_t>(val & 0xFF));
        out.push_back(static_cast<uint8_t>((val >> 8) & 0xFF));
        out.push_back(static_cast<uint8_t>((val >> 16) & 0xFF));
        out.push_back(static_cast<uint8_t>((val >> 24) & 0xFF));
    }

    /** @brief 从小端序字节数组解码 32 位无符号整数。 */
    static uint32_t DecodeLe32Impl(const uint8_t *data)
    {
        return static_cast<uint32_t>(data[0]) | (static_cast<uint32_t>(data[1]) << 8) |
               (static_cast<uint32_t>(data[2]) << 16) | (static_cast<uint32_t>(data[3]) << 24);
    }

    /** @brief 公共接口：将 32 位值以小端序写入输出向量。 */
    void FrameParser::EncodeLe32(const uint32_t val, std::vector<uint8_t> &out)
    {
        EncodeLe32Impl(val, out);
    }

    /** @brief 公共接口：从小端序字节数组读取 32 位值。 */
    uint32_t FrameParser::DecodeLe32(const uint8_t *data)
    {
        return DecodeLe32Impl(data);
    }

    /**
     * @brief 构建 IPC 帧。
     *
     * 格式：[4B total_len (LE)] [1B type] [payload...]
     *
     * @param type 帧类型（kMsgData 或 kMsgDataFragment）
     * @param payload 载荷数据
     * @return 完整的帧数据向量
     */
    std::vector<uint8_t> FrameParser::BuildFrame(const uint8_t type, const std::vector<uint8_t> &payload)
    {
        std::vector<uint8_t> frame;
        if (!BuildFrameChecked(type, payload, frame))
        {
            return {};
        }
        return frame;
    }

    BoolResult FrameParser::BuildFrameChecked(const uint8_t type, const std::vector<uint8_t> &payload,
                                              std::vector<uint8_t> &frame)
    {
        frame.clear();
        if (payload.size() > static_cast<size_t>(kMaxFramePayloadLen))
        {
            return Status::Err(InternalErrorCode::kMessageTooLarge,
                               "frame payload size " + std::to_string(payload.size()) + " exceeds limit " +
                                   std::to_string(kMaxFramePayloadLen));
        }
        frame.reserve(kFrameHeaderSize + payload.size());
        const uint32_t total_len = 1 + static_cast<uint32_t>(payload.size());
        EncodeLe32Impl(total_len, frame);
        frame.push_back(type);
        frame.insert(frame.end(), payload.begin(), payload.end());
        return Status::Ok();
    }

    /**
     * @brief 从缓冲区按游标提取一帧，不搬移剩余数据
     *
     * @param buffer  只读输入缓冲区。
     * @param cursor  [in,out] 下一次解析的起始偏移；成功时前进整帧长度，
     *                坏帧头时前进 4 字节，半帧时保持不变。
     */
    BoolResult FrameParser::ExtractFrameAt(const std::vector<uint8_t> &buffer, size_t &cursor,
                                           uint8_t &type, std::vector<uint8_t> &payload)
    {
        if (cursor > buffer.size())
            cursor = buffer.size();
        if (buffer.size() - cursor < kFrameHeaderSize)
            return Status::Err("buffer too small for frame header");

        const uint32_t total_len = DecodeLe32Impl(buffer.data() + cursor);
        if (total_len < 1 || total_len > kMaxFramePayloadLen + 1)
        {
            LOG_ERROR("Invalid frame header: total_len={}, discarding 4-byte header (buffer size={})",
                      total_len, buffer.size());
            cursor += std::min(size_t(4), buffer.size() - cursor);
            return Status::Err("invalid frame header: total_len out of range");
        }
        const size_t frame_size = size_t(4) + static_cast<size_t>(total_len);
        if (buffer.size() - cursor < frame_size)
            return Status::Err("buffer incomplete");

        type = buffer[cursor + 4];
        payload.assign(buffer.begin() + static_cast<std::ptrdiff_t>(cursor + 5),
                       buffer.begin() + static_cast<std::ptrdiff_t>(cursor + frame_size));
        cursor += frame_size;
        return Status::Ok();
    }

    size_t FrameParser::SkipConsumed(std::vector<uint8_t> &buffer, const size_t consumed)
    {
        const size_t n = std::min(consumed, buffer.size());
        if (n > 0)
        {
            buffer.erase(buffer.begin(), buffer.begin() + static_cast<std::ptrdiff_t>(n));
        }
        return n;
    }

    /**
     * @brief 构建批量帧载荷：[4B len_1][msg_1][4B len_2][msg_2]...
     *
     * @param msgs 各子消息的完整字节
     * @param out 输出批量载荷
     * @return true 构建成功；子消息数/大小超限返回 false。
     */
    bool FrameParser::BuildBatchPayload(const std::vector<std::vector<uint8_t>> &msgs, std::vector<uint8_t> &out)
    {
        if (msgs.empty() || msgs.size() > kMaxBatchCount)
        {
            return false;
        }
        // 先累计总长再构建。只校验"每条 ≤ 1MB"与"条数 ≤ 1024"不够：
        // 8 条 × 1MB 就已经产出 total_len=8388614 的帧（上限 1048577），
        // 接收端 ExtractFrame 判为坏帧后**只丢 4 字节**，剩下 8MB 的帧体
        // 被当成新帧解析 —— 流永久失步，后续所有消息都解不出来。
        // 上限处（1024 × 1MB）是 1GB。
        size_t total = 0;
        for (const auto &msg : msgs)
        {
            if (msg.empty() || msg.size() > kMaxMessageSize)
            {
                return false;
            }
            total += 4 + msg.size();
        }
        if (total > kMaxFramePayloadLen)
        {
            return false;
        }

        out.clear();
        out.reserve(total);
        for (const auto &msg : msgs)
        {
            EncodeLe32Impl(static_cast<uint32_t>(msg.size()), out);
            out.insert(out.end(), msg.begin(), msg.end());
        }
        return true;
    }

    /**
     * @brief 解析批量帧载荷，拆出所有 [4B len][msg] 子消息。
     *
     * @param payload 批量载荷
     * @param msgs [out] 拆出的子消息列表
     * @return true 解析成功；载荷损坏或子消息数超限返回 false。
     */
    bool FrameParser::ParseBatchPayload(const std::vector<uint8_t> &payload, std::vector<std::vector<uint8_t>> &msgs)
    {
        msgs.clear();
        size_t offset = 0;
        while (offset < payload.size())
        {
            if (msgs.size() >= kMaxBatchCount)
            {
                return false; // 子消息数超限，防 DoS
            }
            if (payload.size() - offset < 4)
            {
                return false; // 缺少长度前缀
            }
            const uint32_t sub_len = DecodeLe32Impl(payload.data() + offset);
            offset += 4;
            if (sub_len == 0 || sub_len > kMaxMessageSize)
            {
                return false; // 单个子消息超限
            }
            if (payload.size() - offset < sub_len)
            {
                return false; // 数据不完整
            }
            msgs.emplace_back(payload.begin() + static_cast<std::ptrdiff_t>(offset),
                              payload.begin() + static_cast<std::ptrdiff_t>(offset + sub_len));
            offset += sub_len;
        }
        return !msgs.empty();
    }

    TResult<bool> FragmentReassembler::Append(const std::vector<uint8_t> &payload)
    {
        return Append(payload.data(), payload.size());
    }

    TResult<bool> FragmentReassembler::Append(const uint8_t *payload, const size_t size)
    {
        if (payload == nullptr || size < kFragmentHeaderSize)
        {
            return Status::Err("fragment payload too small");
        }

        const uint32_t total_size = DecodeLe32Impl(payload);
        const uint32_t offset     = DecodeLe32Impl(payload + 4);
        const size_t chunk_size   = size - kFragmentHeaderSize;

        if (total_size == 0 || total_size > kMaxMessageSize)
        {
            return Status::Err("fragment total_size out of range");
        }
        if (offset > total_size)
        {
            return Status::Err("fragment offset > total_size");
        }

        if (offset == 0)
        {
            // 新消息开始：丢弃之前未完成的状态
            buffer_.assign(total_size, 0);
            total_    = total_size;
            received_ = 0;
        }
        else if (total_ != total_size)
        {
            return Status::Err("fragment total_size changed mid-stream");
        }

        // 与 Go 侧 FragmentReassembly.ValidateOffset 及 PROTOCOL.md §5 对齐：
        // 重复分片、空洞与乱序都必须拒绝，否则累加字节数可能凑巧等于
        // total_size，把错位数据当成完整消息交付。
        if (offset != received_)
        {
            return Status::Err("fragment offset out of order, expected " +
                               std::to_string(received_) + ", got " + std::to_string(offset));
        }
        if (static_cast<size_t>(offset) + chunk_size > total_)
        {
            return Status::Err("fragment offset overflow");
        }

        if (chunk_size > 0)
        {
            std::memcpy(buffer_.data() + offset, payload + kFragmentHeaderSize, chunk_size);
        }
        received_ += static_cast<uint32_t>(chunk_size);
        // "已收齐"与"尚未收齐"都不是失败：用 Result<bool> 携带这一位，
        // 避免把"未完整"写成错误而迫使调用方从错误码反推。
        return TResult<bool>::Ok(received_ == total_);
    }

    std::vector<uint8_t> FragmentReassembler::TakeMessage()
    {
        if (!IsComplete())
        {
            return {};
        }
        std::vector<uint8_t> whole = std::move(buffer_);
        Reset();
        return whole;
    }

    void FragmentReassembler::Reset()
    {
        buffer_.clear();
        total_    = 0;
        received_ = 0;
    }
} // namespace tyke::frame
