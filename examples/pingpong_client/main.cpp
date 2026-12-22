/**
 * @file main.cpp
 * @brief 保序校验客户端：在一条长连接上连续往返，验证严格 FIFO。
 *
 * ============================================================================
 * 这个示例想说明什么
 * ============================================================================
 * tyke 的每条连接内部是**串行派发**的：同一连接上的消息按到达顺序进业务
 * 回调，不同连接之间才并行。本示例用序号 + 内容校验来证明这一点——
 * 任意一条回显错位或丢失都会让计数对不上。
 *
 * 这与 stress_client 正好互补：
 *   pingpong_client  一条连接，验证**顺序**
 *   stress_client    多条连接，验证**并发与隔离**
 *
 * ============================================================================
 * 运行方式
 * ============================================================================
 *   终端 A： tyke_echo_server -addr tyke_demo_echo
 *   终端 B： tyke_pingpong_client -addr tyke_demo_echo -count 1000
 */

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "tyke/ipc/ipc_client.h"
#include "tyke/ipc/ipc_def.h"
#include "args.h"

using namespace tyke;

int main(int const argc, char **argv)
{
    const tyke_example::Args args(argc, argv);
    const std::string addr = args.Get("-addr", "tyke_demo_echo");
    const int count        = args.GetInt("-count", 1000);

    IpcConnection conn;
    if (const auto connected = conn.Connect(addr, 10000); !connected)
    {
        std::printf("[pingpong] connect failed: %s\n", connected.error().message().c_str());
        return 1;
    }

    int passed = 0;
    for (int i = 0; i < count; ++i)
    {
        // 载荷 = [4B 大端序号][填充字节]，填充内容也依赖序号，双重校验。
        std::vector<uint8_t> payload(64);
        payload[0] = static_cast<uint8_t>((i >> 24) & 0xFF);
        payload[1] = static_cast<uint8_t>((i >> 16) & 0xFF);
        payload[2] = static_cast<uint8_t>((i >> 8) & 0xFF);
        payload[3] = static_cast<uint8_t>(i & 0xFF);
        for (size_t j = 4; j < payload.size(); ++j)
        {
            payload[j] = static_cast<uint8_t>(i + static_cast<int>(j));
        }

        if (const auto written = conn.Write(payload.data(), payload.size(), 5000); !written)
        {
            std::printf("[pingpong] write #%d failed: %s\n", i, written.error().message().c_str());
            break;
        }

        std::vector<uint8_t> received;
        const auto result = conn.ReadLoop(
            [&received](const std::vector<uint8_t> &data) -> bool {
                received = data;
                return true;
            },
            5000);
        if (result.status() != ReadLoopStatus::kStoppedByCallback)
        {
            std::printf("[pingpong] read #%d failed: %s (%s)\n", i, result.StatusName(), result.error().c_str());
            break;
        }
        if (received != payload)
        {
            std::printf("[pingpong] mismatch at #%d\n", i);
            break;
        }
        ++passed;
    }

    std::printf("[pingpong] verified %d/%d\n", passed, count);
    return passed == count ? 0 : 1;
}
