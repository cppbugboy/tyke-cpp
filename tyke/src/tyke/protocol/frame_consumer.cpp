/**
 * @file frame_consumer.cpp
 * @brief 协议层 `IFrameConsumer` 实现。帧遍历逻辑复用 frame_pipeline.h（唯一实现）。
 */

#include "tyke/protocol/frame_consumer.h"

#include <string>

#include "tyke/common/log_def.h"
#include "tyke/protocol/frame_pipeline.h"

namespace tyke::protocol
{
    namespace
    {
        /// @brief 每连接的协议私有状态：只有分片重组。
        class ConnectionState final : public IFrameState
        {
        public:
            frame::FragmentReassembler reassembler;
        };

        ConnectionState &State(IFrameState &base)
        {
            return static_cast<ConnectionState &>(base);
        }

        /// @brief 把 `IMessageDispatch` 适配成管线要的两个可调用对象。
        struct DispatchAdapter
        {
            IMessageDispatch &out;
            ClientId client_id;

            bool Message(std::vector<uint8_t> payload) const
            {
                return out.OnMessage(client_id, std::move(payload));
            }

            bool Batch(std::vector<uint8_t> payload) const
            {
                return out.OnBatch(client_id, std::move(payload));
            }
        };
    } // namespace

    // ---------------------------------------------------------------------
    // TykeFrameCodec
    // ---------------------------------------------------------------------

    size_t TykeFrameCodec::PrefixSize() const noexcept
    {
        return 4;
    }

    bool TykeFrameCodec::PeekFrameLen(const uint8_t *prefix, const size_t available,
                                      uint32_t &total_len) const noexcept
    {
        if (prefix == nullptr || available < PrefixSize())
        {
            return false;
        }
        const uint32_t payload_len = frame::FrameParser::DecodeLe32(prefix);
        // total_len = 4B 长度字段 + (1B 类型 + 载荷)
        const uint64_t total = static_cast<uint64_t>(payload_len) + PrefixSize();
        if (total > MaxFrameLen() || payload_len == 0)
        {
            return false;
        }
        total_len = static_cast<uint32_t>(total);
        return true;
    }

    uint32_t TykeFrameCodec::MaxFrameLen() const noexcept
    {
        // 帧头（5B）+ 最大帧载荷。与 frame::kMaxFramePayloadLen 同源。
        return frame::kFrameHeaderSize + frame::kMaxFramePayloadLen;
    }

    const IFrameCodec &DefaultFrameCodec()
    {
        static const TykeFrameCodec codec;
        return codec;
    }

    // ---------------------------------------------------------------------
    // ServerFrameConsumer
    // ---------------------------------------------------------------------

    std::unique_ptr<IFrameState> ServerFrameConsumer::NewConnection()
    {
        return std::make_unique<ConnectionState>();
    }

    bool ServerFrameConsumer::ConsumeServer(IFrameState &state, const ClientId client_id,
                                            std::vector<uint8_t> &raw_buffer, IMessageDispatch &dispatch)
    {
        const DispatchAdapter adapter{dispatch, client_id};
        return detail::ProcessServerFrames(
            raw_buffer, State(state).reassembler, client_id,
            [&adapter](std::vector<uint8_t> msg) {
                return adapter.Message(std::move(msg));
            },
            [&adapter](std::vector<uint8_t> batch) {
                return adapter.Batch(std::move(batch));
            });
    }

    ClientConsumeOutcome ServerFrameConsumer::ConsumeClient(IFrameState &, std::vector<uint8_t> &raw_buffer,
                                                            std::vector<uint8_t> &out)
    {
        // 接线错误（把服务端消费者塞给客户端）；如实失败而不是静默丢数据。
        raw_buffer.clear();
        out.clear();
        ClientConsumeOutcome outcome;
        outcome.failed = true;
        outcome.error  = "ServerFrameConsumer used on client side";
        LOG_ERROR("{}", outcome.error);
        return outcome;
    }

    // ---------------------------------------------------------------------
    // ClientFrameConsumer
    // ---------------------------------------------------------------------

    std::unique_ptr<IFrameState> ClientFrameConsumer::NewConnection()
    {
        return std::make_unique<ConnectionState>();
    }

    bool ClientFrameConsumer::ConsumeServer(IFrameState &, ClientId, std::vector<uint8_t> &raw_buffer,
                                            IMessageDispatch &)
    {
        raw_buffer.clear();
        LOG_ERROR("ClientFrameConsumer used on server side");
        return false;
    }

    ClientConsumeOutcome ClientFrameConsumer::ConsumeClient(IFrameState &state, std::vector<uint8_t> &raw_buffer,
                                                            std::vector<uint8_t> &out)
    {
        // 管线返回的是自己的轻量结构；这里统一成跨层契约类型。
        const auto pipeline = detail::ProcessClientFrames(raw_buffer, State(state).reassembler, out);
        ClientConsumeOutcome outcome;
        outcome.got_message = pipeline.got_message;
        outcome.failed      = pipeline.failed;
        outcome.error       = pipeline.error;
        outcome.messages    = std::move(pipeline.messages);
        return outcome;
    }
} // namespace tyke::protocol
