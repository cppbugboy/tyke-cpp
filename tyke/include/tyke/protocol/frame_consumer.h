/**
 * @file frame_consumer.h
 * @brief 协议层对 `IFrameConsumer` 的实现：分帧 → 分片重组 → 批量拆分 → 交付。
 *
 * @details
 * 传输层只负责搬运字节，本文件是"字节 → 逻辑消息"的唯一实现点。两条链路：
 *
 * - **服务端**（`ServerFrameConsumer`）：数据帧整条交付；分片帧进重组状态机；
 *   批量帧整帧交给派发器（由它按整帧判定队列上限，排空时再切分）。
 * - **客户端**（`ClientFrameConsumer`）：把逻辑消息追加进调用方的缓冲，
 *   由 ReadLoop 决定何时回调。
 *
 * 两者共用 `tyke/protocol/frame_pipeline.h`（内部头）里的帧遍历逻辑，
 * 平台文件不再参与任何协议判断。
 */

#pragma once

#include "tyke/common/frame_consumer.h"
#include "tyke/protocol/frame.h"

namespace tyke::protocol
{
    /**
     * @brief tyke 线格式的帧边界描述：`[4B total_len LE][1B frame_type][payload]`。
     *
     * `total_len` 是"帧类型 + 载荷"的字节数，不含 4 字节长度字段本身。
     */
    class TykeFrameCodec final : public IFrameCodec
    {
    public:
        [[nodiscard]] size_t PrefixSize() const noexcept override;

        [[nodiscard]] bool PeekFrameLen(const uint8_t *prefix, size_t available,
                                        uint32_t &total_len) const noexcept override;

        [[nodiscard]] uint32_t MaxFrameLen() const noexcept override;
    };

    /// @brief 服务端帧消费者（可多连接并发使用，状态按连接隔离）。
    class ServerFrameConsumer final : public IFrameConsumer
    {
    public:
        ServerFrameConsumer() = default;

        [[nodiscard]] std::unique_ptr<IFrameState> NewConnection() override;

        [[nodiscard]] bool ConsumeServer(IFrameState &state, ClientId client_id,
                                         std::vector<uint8_t> &raw_buffer,
                                         IMessageDispatch &dispatch) override;

        /// @brief 客户端侧不使用该实现：返回 failed，提示接线错误。
        [[nodiscard]] ClientConsumeOutcome ConsumeClient(IFrameState &state,
                                                         std::vector<uint8_t> &raw_buffer,
                                                         std::vector<uint8_t> &out) override;
    };

    /// @brief 客户端帧消费者。
    class ClientFrameConsumer final : public IFrameConsumer
    {
    public:
        ClientFrameConsumer() = default;

        [[nodiscard]] std::unique_ptr<IFrameState> NewConnection() override;

        [[nodiscard]] bool ConsumeServer(IFrameState &state, ClientId client_id,
                                         std::vector<uint8_t> &raw_buffer,
                                         IMessageDispatch &dispatch) override;

        [[nodiscard]] ClientConsumeOutcome ConsumeClient(IFrameState &state,
                                                         std::vector<uint8_t> &raw_buffer,
                                                         std::vector<uint8_t> &out) override;
    };

    /// @brief 进程级共享的帧边界描述（无状态，可安全共享）。
    [[nodiscard]] const IFrameCodec &DefaultFrameCodec();
} // namespace tyke::protocol
