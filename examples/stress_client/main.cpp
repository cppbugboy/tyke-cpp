/**
 * @file main.cpp
 * @brief 并发压测客户端：多连接同时往返，校验数据不串、不丢。
 *
 * ============================================================================
 * 这个示例想说明什么
 * ============================================================================
 * 每条连接用一个**互不相同的字节模式**（以 client_index 为种子），回显回来后
 * 逐字节比对。这样既能压出并发问题，也能发现"别的连接的数据串进来"这类
 * 串话（一个连接上的服务端派发错误就会立刻暴露）。
 *
 * 与 pingpong_client 互补：
 *   pingpong_client  一条连接，验证顺序
 *   stress_client    多条连接，验证并发与连接隔离
 *
 * ============================================================================
 * 运行方式
 * ============================================================================
 *   终端 A： tyke_echo_server -addr tyke_demo_echo
 *   终端 B： tyke_stress_client -addr tyke_demo_echo -clients 32 -messages 200
 */

#include <atomic>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

#include "tyke/ipc/ipc_client.h"
#include "tyke/ipc/ipc_def.h"
#include "args.h"

using namespace tyke;

namespace
{
    /// 一条连接的工作循环：连上后反复"发一条、收一条"并逐字节校验。
    void Worker(const std::string &addr, const int client_index, const int messages, std::atomic<int64_t> &ok,
                std::atomic<int64_t> &failed)
    {
        IpcConnection conn;
        if (const auto connected = conn.Connect(addr, 10000); !connected)
        {
            // 连不上把这条连接的全部消息记为失败，避免总数对不上时难以定位。
            failed.fetch_add(messages);
            return;
        }

        // 每条连接独有模式：第 i 字节 = client_index + i。
        std::vector<uint8_t> payload(256);
        for (size_t i = 0; i < payload.size(); ++i)
        {
            payload[i] = static_cast<uint8_t>(client_index + static_cast<int>(i));
        }

        for (int m = 0; m < messages; ++m)
        {
            if (const auto written = conn.Write(payload.data(), payload.size(), 10000); !written)
            {
                failed.fetch_add(1);
                continue;
            }

            std::vector<uint8_t> received;
            const auto result = conn.ReadLoop(
                [&received](const std::vector<uint8_t> &data) -> bool {
                    received = data;
                    return true;
                },
                10000);
            if (result.status() != ReadLoopStatus::kStoppedByCallback || received != payload)
            {
                failed.fetch_add(1);
                continue;
            }
            ok.fetch_add(1);
        }
    }
} // namespace

int main(int const argc, char **argv)
{
    const tyke_example::Args args(argc, argv);
    const std::string addr = args.Get("-addr", "tyke_demo_echo");
    const int clients      = args.GetInt("-clients", 32);
    const int messages     = args.GetInt("-messages", 200);

    std::atomic<int64_t> ok{0};
    std::atomic<int64_t> failed{0};

    std::vector<std::thread> threads;
    threads.reserve(static_cast<size_t>(clients));
    for (int i = 0; i < clients; ++i)
    {
        threads.emplace_back(Worker, std::cref(addr), i, messages, std::ref(ok), std::ref(failed));
    }
    for (auto &thread : threads)
    {
        thread.join();
    }

    const int64_t total = static_cast<int64_t>(clients) * messages;
    std::printf("[stress] clients=%d messages=%d ok=%lld failed=%lld\n", clients, messages,
                static_cast<long long>(ok.load()), static_cast<long long>(failed.load()));
    return (failed.load() == 0 && ok.load() == total) ? 0 : 1;
}
