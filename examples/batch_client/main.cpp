/**
 * @file main.cpp
 * @brief 批量帧（kMsgBatch）客户端：把多条完整消息拼成一条帧发送。
 *
 * ============================================================================
 * 这个示例想说明什么
 * ============================================================================
 * 每次 Write 都是一次系统调用 + 一次帧封装。要发很多条小消息时，用批量帧
 * 把它们装进**一帧**，接收端会按 `[4B len][msg]` 逐条拆开并逐条回调——
 * 语义上与分开发送完全一致，但系统调用次数少一个数量级。
 *
 * 关键约束（来自 PROTOCOL.md §8）：
 *   - 单帧最多 1024 条子消息；
 *   - 整帧载荷不超过 1 MiB（所以"1024 条 × 每条 1 MiB"是非法组合）。
 * 框架在发送前会做这两项校验，超限直接返回错误，不会发出半套消息。
 *
 * ============================================================================
 * 运行方式
 * ============================================================================
 *   终端 A： tyke_batch_server -addr tyke_demo_batch
 *   终端 B： tyke_batch_client -addr tyke_demo_batch -count 8
 */

#include <cstdio>
#include <string>
#include <vector>

#include "tyke/common/tyke_def.h"
#include "tyke/core/data_proc.h"
#include "tyke/core/request.h"
#include "tyke/ipc/ipc_client.h"
#include "tyke/ipc/ipc_def.h"
#include "tyke/protocol/frame.h"
#include "args.h"

using namespace tyke;

namespace
{
    /// 构造一条带 28B 协议头的完整逻辑消息。
    ///
    /// 批量帧里的每条子消息都必须是**完整逻辑消息**（而不是裸内容），
    /// 因为接收端拆开后直接交给 DataCallback 解析。
    bool BuildMessage(const std::string &route, const size_t content_size, std::vector<uint8_t> &out)
    {
        auto request = Request::Acquire();
        request->SetMessageType(MessageType::kRequest).SetRoute(route);

        std::vector<uint8_t> content(content_size);
        for (size_t i = 0; i < content_size; ++i)
        {
            content[i] = static_cast<uint8_t>(i % 251 + 1);
        }
        request->SetContent(ContentType::kText, content);

        try
        {
            (void) DataProc::EncodeRequest(*request, out);
        }
        catch (...)
        {
            return false;
        }
        return true;
    }

    /// 检查一条逻辑消息的协议头与长度字段是否自洽（示例里的防御性校验）。
    bool VerifyHeader(const std::vector<uint8_t> &msg)
    {
        if (msg.size() < sizeof(ProtocolHeader))
        {
            return false;
        }
        ProtocolHeader header{};
        if (!DataProc::PeekHeader(reinterpret_cast<const unsigned char *>(msg.data()), msg.size(), header))
        {
            return false;
        }
        if (std::memcmp(header.magic, kProtocolMagic, sizeof(header.magic)) != 0)
        {
            return false;
        }
        const size_t total = sizeof(ProtocolHeader) + header.metadata_len + header.content_len;
        return total == msg.size();
    }
} // namespace

int main(int const argc, char **argv)
{
    const tyke_example::Args args(argc, argv);
    const std::string addr = args.Get("-addr", "tyke_demo_batch");
    const int count        = args.GetInt("-count", 8);

    if (count < 1 || static_cast<uint32_t>(count) > frame::kMaxBatchCount)
    {
        std::fprintf(stderr, "count must be in 1..%u\n", frame::kMaxBatchCount);
        return 2;
    }

    // ========================================================================
    // 1. 构造 N 条完整逻辑消息
    // ========================================================================
    std::vector<std::vector<uint8_t>> messages;
    messages.reserve(static_cast<size_t>(count));
    for (int i = 0; i < count; ++i)
    {
        std::vector<uint8_t> msg;
        if (!BuildMessage("/api/batch/" + std::to_string(i), 16, msg))
        {
            std::fprintf(stderr, "encode message %d failed\n", i);
            return 1;
        }
        if (!VerifyHeader(msg))
        {
            std::fprintf(stderr, "message %d header invalid\n", i);
            return 1;
        }
        messages.push_back(std::move(msg));
    }

    // ========================================================================
    // 2. 一次调用发出整帧
    // ========================================================================
    //
    // SendBatch 内部会：校验条数与总长 → 拼成 [4B len][msg]... 载荷 →
    // 用一条短连接发出。整帧要么全部到达、要么整帧被拒绝（不会只到一半）。
    if (const auto sent = IpcClient::SendBatch(addr, messages, 10000); !sent)
    {
        std::printf("[batch_client] send failed: %s\n", sent.error().message().c_str());
        return 1;
    }
    std::printf("[batch_client] sent %zu sub-messages in one batch frame\n", messages.size());
    return 0;
}
