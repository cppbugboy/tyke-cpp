/**
 * @file threading_knobs_test.cpp
 *
 * 覆盖：
 *  1. IpcServer 在没有手动初始化线程池时会惰性初始化，
 *     Framework::SetThreadPoolCount(N) 之后服务端回调确实由不超过 N 个线程执行
 *     （通过回调里采集 thread::id 去重计数）。
 *  2. 同一连接的消息严格按到达顺序派发（即使线程池有多个 worker）。
 *
 * 说明：服务端 I/O 线程数（Windows IOCP worker / Linux epoll worker）不在本测试
 * 范围内；它由 `io_worker_min_workers` / `io_worker_threshold` /
 * `io_worker_max_workers` 按需扩容（启动时只建 min 个，连接数按阈值增长后补齐），
 * 专项用例见 `io_worker_mode_test.cpp`。这里验证的是应用层“派发线程池”这一可配置项。
 */
#include <catch2/catch.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "tyke/component/thread_pool.h"
#include "tyke/core/framework.h"
#include "tyke/ipc/ipc_client.h"
#include "tyke/ipc/ipc_server.h"

using namespace tyke;
using namespace std::chrono_literals;

namespace
{
    /// @brief 每个用例结束后归还全局单例状态（线程池、时间轮、服务端）。
    struct FrameworkGuard
    {
        ~FrameworkGuard() { (void) App().Shutdown(); }
    };

    /// @brief 等待 predicate 成立，最多 timeout；返回是否成功。
    template<typename Pred>
    bool WaitUntil(Pred predicate, std::chrono::milliseconds timeout)
    {
        const auto deadline = std::chrono::steady_clock::now() + timeout;
        while (std::chrono::steady_clock::now() < deadline)
        {
            if (predicate())
                return true;
            std::this_thread::sleep_for(5ms);
        }
        return predicate();
    }

    /// @brief 构造 4 字节小端序号消息。
    std::vector<std::uint8_t> SeqMessage(int seq)
    {
        std::vector<std::uint8_t> msg(4);
        msg[0] = static_cast<std::uint8_t>(seq & 0xFF);
        msg[1] = static_cast<std::uint8_t>((seq >> 8) & 0xFF);
        msg[2] = static_cast<std::uint8_t>((seq >> 16) & 0xFF);
        msg[3] = static_cast<std::uint8_t>((seq >> 24) & 0xFF);
        return msg;
    }

    int ParseSeq(const std::vector<std::uint8_t> &payload)
    {
        if (payload.size() < 4)
            return -1;
        return static_cast<int>(payload[0]) | (static_cast<int>(payload[1]) << 8) |
               (static_cast<int>(payload[2]) << 16) | (static_cast<int>(payload[3]) << 24);
    }
} // namespace

TEST_CASE("ThreadingKnobs_SetThreadPoolCountBoundsCallbackThreads", "[threading]")
{
    constexpr std::size_t kWorkers = 3;
    FrameworkGuard guard;
    // SetThreadPoolCount 只在 Framework::Start() 初始化线程池时生效；先启动框架，
    // 再用独立的 IpcServer 观察回调线程（两者共用全局线程池）。
    App().SetThreadPoolCount(static_cast<uint32_t>(kWorkers));
    FrameworkOptions framework_options;
    framework_options.allow_non_uuid_name = true;
    App().SetOptions(framework_options);
    REQUIRE(App().Start("threading_bootstrap_test").has_value());
    REQUIRE(GetGlobalThreadPool().WorkerCount() == kWorkers);

    std::mutex mu;
    std::set<std::thread::id> callback_threads;
    std::atomic<std::size_t> received{0};
    constexpr std::size_t kPerClient = 40;
    constexpr std::uint16_t kClients = 4;

    IpcServer server;
    // 默认即同连接串行；不同连接仍会并行占用多个业务线程池 worker。
    server.SetOptions(ServerOptions{});
    const auto started = server.Start(
        "threading_knobs_test",
        [&](ClientId, const std::vector<std::uint8_t> &payload, const ServerSendDataCallback &) -> ConsumeResult {
            {
                std::lock_guard<std::mutex> lock(mu);
                callback_threads.insert(std::this_thread::get_id());
            }
            ++received;
            return ConsumeResult::Consumed(static_cast<std::uint32_t>(payload.size()));
        });
    REQUIRE(started.has_value());

    std::vector<std::thread> clients;
    for (std::uint16_t i = 0; i < kClients; ++i)
    {
        clients.emplace_back(
            [&]() {
                IpcConnection conn;
                if (!conn.Connect("threading_knobs_test", 5000, 5000))
                    return;
                std::vector<std::uint8_t> msg(16, 0x41);
                for (std::size_t n = 0; n < kPerClient; ++n)
                {
                    if (!conn.Write(msg.data(), msg.size(), 5000))
                        break;
                }
                conn.Close();
            });
    }
    for (auto &t : clients)
        t.join();

    REQUIRE(WaitUntil([&]() {
        return received.load() >= kClients * kPerClient;
    },
                      10s));
    std::size_t threads_used = 0;
    {
        std::lock_guard<std::mutex> lock(mu);
        threads_used = callback_threads.size();
    }
    INFO("callback threads used = " << threads_used);
    REQUIRE(threads_used >= 1);
    REQUIRE(threads_used <= kWorkers);
}

TEST_CASE("ThreadingKnobs_PerConnectionOrderIsKept", "[threading]")
{
    FrameworkGuard guard;
    // 先确保池至少 8 个 worker：即使已有池，也验证“多 worker + 同连接串行”的语义。
    if (GetGlobalThreadPool().WorkerCount() < 8)
    {
        GetGlobalThreadPool().Stop(true);
        GetGlobalThreadPool().Init(8);
    }

    std::mutex mu;
    std::atomic<bool> out_of_order{false};
    std::atomic<int> received{0};
    constexpr int kCount = 300;

    IpcServer server;
    server.SetOptions(ServerOptions{});
    const auto started = server.Start(
        "threading_order_test",
        [&](ClientId, const std::vector<std::uint8_t> &payload, const ServerSendDataCallback &) -> ConsumeResult {
            const int seq = ParseSeq(payload);
            std::lock_guard<std::mutex> lock(mu);
            if (seq != received.load())
                out_of_order = true;
            ++received;
            return ConsumeResult::Consumed(static_cast<std::uint32_t>(payload.size()));
        });
    REQUIRE(started.has_value());

    IpcConnection conn;
    REQUIRE(conn.Connect("threading_order_test", 5000, 5000).has_value());
    for (int i = 0; i < kCount; ++i)
    {
        const auto msg = SeqMessage(i);
        REQUIRE(conn.Write(msg.data(), msg.size(), 5000).has_value());
    }
    conn.Close();

    REQUIRE(WaitUntil([&]() {
        return received.load() >= kCount;
    },
                      10s));
    REQUIRE_FALSE(out_of_order.load());
}
