/**
 * @file frame_pipeline.h
 * @brief 服务端/客户端共用的帧处理管线（平台无关，内部头）。
 *
 * Windows 与 Linux 的 I/O 原语不同（IOCP 重叠 I/O vs epoll），但"从字节流里
 * 提取帧 → 分片重组 → 批量拆分 → 交付"这一段逻辑完全一致。把它抽到这里
 * ipc_platform_*.cpp 里各写一份，已经出现行为漂移（例如批量帧解析失败的日志
 * 只有 Windows 有）。这里把它收敛成一份，平台文件只负责 I/O 与生命周期。
 *
 * 用模板 + 依赖注入而不是虚接口：调用方只需提供带 `raw_recv_buf` /
 * `reassembler` 成员的状态对象，编译器可以完全内联，没有运行期开销。
 *
 * @note 本文件是内部头：随源码放在 include/tyke/ipc/ 下，但**不随安装导出**
 *       （见 tyke/CMakeLists.txt 的 install 规则）。
 */

#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "tyke/common/log_def.h"
#include "tyke/protocol/frame.h"

namespace tyke::protocol::detail
{
    /**
     * @brief 服务端：把缓冲区里所有完整帧处理完。
     *
     * 帧处理规则（两平台唯一实现）：
     * - 坏帧头：ExtractFrameAt 已消费 4 字节 → 立即重试，不等下一次读；
     * - 半帧：一个字节都没消费 → 退出，等待更多数据；
     * - 数据帧：整条交付；
     * - 分片帧：交给 reassembler，重组完成后整条交付；
     * - 批量帧：拆成子消息，按顺序逐条交付（同连接 FIFO）；
     * - 未知帧类型：协议错误，调用方应关闭连接。
     *
     * @param raw_recv_buf 读缓冲（已消费前缀在返回前被摘除）。
     * @param reassembler 分片重组状态（调用方按连接持有）。
     * @param client_id 连接标识，仅用于日志。
     * @param dispatch 交付一条已完整的逻辑消息；返回 false 表示背压/停机，
     *                 应立即停止处理并让调用方关闭连接。
     * @return true 表示全部处理成功；false 表示协议错误或交付失败。
     */
    template<typename DispatchFn, typename BatchDispatchFn>
    bool ProcessServerFrames(std::vector<uint8_t> &raw_recv_buf, frame::FragmentReassembler &reassembler,
                             const ClientId client_id, DispatchFn &&dispatch,
                             BatchDispatchFn &&dispatch_batch)
    {
        uint8_t type = 0;
        std::vector<uint8_t> payload;
        // 坏帧头（消费 4 字节）与半帧（消费 0 字节）由游标是否前进区分：
        // 未前进必须退出等待下一次读，否则 continue 会变成死循环。
        size_t cursor = 0;
        while (raw_recv_buf.size() - cursor >= frame::kFrameHeaderSize)
        {
            const size_t before = cursor;
            if (!frame::FrameParser::ExtractFrameAt(raw_recv_buf, cursor, type, payload))
            {
                if (cursor == before)
                {
                    break; // 半帧：等下一次读
                }
                continue; // 坏帧头：已丢弃 4 字节，重试
            }

            if (type == frame::kMsgData)
            {
                if (!dispatch(std::move(payload)))
                {
                    return false;
                }
            }
            else if (type == frame::kMsgDataFragment)
            {
                // 连续性校验在 FragmentReassembler 内完成（与 Go 侧
                // FragmentReassembly.ValidateOffset 语义一致）。
                const auto reassembled = reassembler.Append(payload);
                if (!reassembled)
                {
                    LOG_WARN("server frame pipeline: fragment failed: {}", reassembled.error());
                    return false;
                }
                if (reassembled.value())
                {
                    if (!dispatch(reassembler.TakeMessage()))
                    {
                        return false;
                    }
                }
            }
            else if (type == frame::kMsgBatch)
            {
                // 批量帧**整帧**交给派发器：队列上限只按整帧判定一次，
                // 排空时再切分并逐条交付。若在这里拆开逐条入队，前面几条被
                // 接受、最后一条超限时，对端会收到半套批量消息。
                if (!dispatch_batch(std::move(payload)))
                {
                    return false;
                }
            }
            else
            {
                LOG_WARN("server frame pipeline: unknown frame type={}, closing client_id={}",
                         static_cast<int>(type), client_id);
                return false;
            }
        }
        frame::FrameParser::SkipConsumed(raw_recv_buf, cursor);
        return true;
    }

    /**
     * @brief 客户端：把缓冲区里所有完整帧处理完，拼进 plain_buf。
     *
     * 与 Go 侧 `clientConnState.processFrames` 对齐：
     * - 坏帧头立即重试；半帧退出等待；
     * - 空逻辑消息也要交付（用 got_message 而非 plain_buf 非空判断）；
     * - 未知帧类型是协议错误。
     */
    struct ClientFrameOutcome
    {
        /// @brief 本轮是否解析出过完整逻辑消息（空消息也算）。
        bool got_message = false;
        /// @brief 是否遇到协议错误；true 时 error 给出原因。
        bool failed = false;
        std::string error;
        /// @brief 按到达顺序列出的每条逻辑消息（批量帧的子消息逐条列出；空消息表现为空向量）。
        std::vector<std::vector<uint8_t>> messages;
    };

    /// @param raw_buf 尚未解析的原始字节（半帧会保留，跨调用有效）。
    /// @param reassembler 分片重组状态（同样跨调用保留）。
    /// @param plain_buf 已解析出、待交付的完整逻辑消息（追加）。
    inline ClientFrameOutcome ProcessClientFrames(std::vector<uint8_t> &raw_buf, frame::FragmentReassembler &reassembler,
                                                  std::vector<uint8_t> &plain_buf)
    {
        ClientFrameOutcome outcome;
        uint8_t type = 0;
        std::vector<uint8_t> payload;
        size_t cursor = 0;
        while (raw_buf.size() - cursor >= frame::kFrameHeaderSize)
        {
            const size_t cursor_before = cursor;
            if (!frame::FrameParser::ExtractFrameAt(raw_buf, cursor, type, payload))
            {
                if (cursor == cursor_before)
                {
                    break; // 半帧：等下一次读
                }
                continue; // 坏帧头：已丢弃 4 字节，重试
            }

            if (type == frame::kMsgData)
            {
                outcome.got_message = true;
                plain_buf.insert(plain_buf.end(), payload.begin(), payload.end());
                outcome.messages.push_back(payload);
            }
            else if (type == frame::kMsgDataFragment)
            {
                const auto reassembled = reassembler.Append(payload);
                if (!reassembled)
                {
                    outcome.failed = true;
                    outcome.error  = "read loop fragment failed: " + reassembled.error().message();
                    break;
                }
                if (reassembled.value())
                {
                    const auto whole = reassembler.TakeMessage();
                    plain_buf.insert(plain_buf.end(), whole.begin(), whole.end());
                    outcome.got_message = true;
                    outcome.messages.push_back(whole);
                }
            }
            else if (type == frame::kMsgBatch)
            {
                // 批量帧：拆出各子消息并拼接进 plain_buf（每条都是完整逻辑消息）。
                std::vector<std::vector<uint8_t>> sub_msgs;
                if (!frame::FrameParser::ParseBatchPayload(payload, sub_msgs))
                {
                    outcome.failed = true;
                    outcome.error  = "read loop invalid batch payload";
                    break;
                }
                for (const auto &sub : sub_msgs)
                {
                    plain_buf.insert(plain_buf.end(), sub.begin(), sub.end());
                    outcome.got_message = true;
                    outcome.messages.push_back(sub);
                }
            }
            else
            {
                outcome.failed = true;
                outcome.error  = "read loop unknown frame type: " + std::to_string(static_cast<int>(type));
                break;
            }
        }
        frame::FrameParser::SkipConsumed(raw_buf, cursor);
        return outcome;
    }
} // namespace tyke::protocol::detail
