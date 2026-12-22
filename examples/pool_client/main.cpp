/**
 * @file main.cpp
 * @brief 连接池示例：获取 → 使用 → 归还 → 复用。
 *
 * ============================================================================
 * 这个示例想说明什么
 * ============================================================================
 * 短连接每次都要建连（命名管道/Unix socket 的握手成本不低）。连接池把用过的
 * 连接留着，下次 `Acquire()` 直接复用。
 *
 * 关键语义：
 *   - `Acquire()` 返回 `PooledConnection`（unique_ptr + 自定义删除器）：
 *     **析构时自动归还**，不需要（也不能）手动归还；
 *   - 池满时 `Acquire()` 会阻塞等待，直到有连接归还或超时；
 *   - `idle_timeout_ms > 0` 时，后台会关闭超过阈值且超过 `min_idle` 的空闲连接。
 *
 * ============================================================================
 * 运行方式
 * ============================================================================
 *   终端 A： tyke_echo_server -addr tyke_demo_echo
 *   终端 B： tyke_pool_client -addr tyke_demo_echo -io 4 -min-idle 1 -idle-ms 30000
 */

#include <chrono>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

#include "tyke/ipc/connection_pool.h"
#include "tyke/ipc/ipc_client.h"
#include "tyke/ipc/ipc_def.h"
#include "args.h"

using namespace tyke;
using namespace std::chrono;

int main(int const argc, char **argv)
{
    const tyke_example::Args args(argc, argv);
    const std::string addr = args.Get("-addr", "tyke_demo_echo");
    const int max_conn     = args.GetInt("-io", 4);
    const int min_idle     = args.GetInt("-min-idle", 1);
    const int idle_ms      = args.GetInt("-idle-ms", 30000);

    // ========================================================================
    // 池配置
    // ========================================================================
    ConnectionPoolConfig config;
    config.max_connections      = static_cast<size_t>(max_conn);
    config.min_idle_connections = static_cast<size_t>(min_idle);
    config.idle_timeout_ms      = static_cast<uint32_t>(idle_ms);
    // connect_timeout_ms / rw_timeout_ms / acquire_timeout_ms 保持默认。

    ConnectionPool pool(addr, config);
    std::printf("[pool] max=%d min_idle=%d idle_timeout=%dms\n", max_conn, min_idle, idle_ms);

    // ========================================================================
    // 一次取多条：前几条会新建连接
    // ========================================================================
    constexpr int kRounds = 3;
    std::vector<PooledConnection> connections;
    connections.reserve(kRounds);
    for (int i = 0; i < kRounds; ++i)
    {
        auto acquired = pool.Acquire();
        if (!acquired.has_value())
        {
            std::printf("[pool] acquire #%d failed: %s\n", i, acquired.error().message().c_str());
            return 1;
        }
        connections.push_back(std::move(acquired.value()));
        std::printf("[pool] acquire #%d ok\n", i);
    }

    // ========================================================================
    // 用池里的连接收发（PooledConnection 支持 -> 访问 IpcConnection）
    // ========================================================================
    const std::string text = "pool message";
    const std::vector<uint8_t> payload(text.begin(), text.end());
    if (const auto written = connections[0]->Write(payload.data(), payload.size(), 5000); !written)
    {
        std::printf("[pool] write failed: %s\n", written.error().message().c_str());
    }

    std::vector<uint8_t> received;
    const auto result = connections[0]->ReadLoop(
        [&received](const std::vector<uint8_t> &data) -> bool {
            received = data;
            return true;
        },
        5000);
    if (result.status() == ReadLoopStatus::kStoppedByCallback)
    {
        std::printf("[pool] echo=%s\n", std::string(received.begin(), received.end()).c_str());
    }
    else
    {
        std::printf("[pool] read failed: %s\n", result.error().c_str());
    }

    // ========================================================================
    // 归还：直接 reset（或让它们离开作用域）即可
    // ========================================================================
    for (auto &connection : connections)
    {
        connection.reset();
        std::printf("[pool] released one connection\n");
    }

    // ========================================================================
    // 再取一次：应当命中刚归还的空闲连接，而不是新建
    // ========================================================================
    auto reused = pool.Acquire();
    if (!reused.has_value())
    {
        std::printf("[pool] re-acquire failed: %s\n", reused.error().message().c_str());
        return 1;
    }
    std::printf("[pool] re-acquire reused an idle connection\n");
    reused.value().reset();

    // ========================================================================
    // 等待空闲回收（仅当 idle-ms > 0）
    // ========================================================================
    if (idle_ms > 0)
    {
        const auto wait = milliseconds(idle_ms) + seconds(1);
        std::printf("[pool] waiting %lldms for idle reclamation...\n", static_cast<long long>(wait.count()));
        std::this_thread::sleep_for(wait);
    }

    // Stop 会关闭池里所有空闲连接；仍在使用的 PooledConnection 归还时会被丢弃。
    pool.Stop();
    return 0;
}
