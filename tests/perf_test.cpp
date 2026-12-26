/**
 * @file perf_test.cpp
 * @brief 性能与压力测试。
 *
 * 这些用例不以"断言功能正确"为主，而是**产出可比较的数字**：吞吐、
 * 延迟分位数、以及长连接 vs 短连接的代价差。断言只用来拦"明显退化"。
 */

#include <algorithm>
#include <atomic>
#include <numeric>
#include <chrono>
#include <cstdio>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch.hpp>

#include "test_util.h"

#include "tyke/common/tyke_def.h"
#include "tyke/component/thread_pool.h"
#include "tyke/core/data_proc.h"
#include "tyke/core/request.h"
#include "tyke/ipc/ipc_client.h"
#include "tyke/ipc/ipc_def.h"
#include "tyke/protocol/frame.h"
#include "tyke/ipc/ipc_server.h"

using namespace tyke;
using namespace std::chrono;

namespace
{
    /// @brief 计时器，析构时把耗时打到 stdout。
    class Stopwatch
    {
    public:
        Stopwatch() : start_(steady_clock::now()) {}

        /// @brief 已耗时（毫秒）。用 double 而不是 int64_t：
        /// 单次操作只有几微秒时，整数毫秒会把整段耗时四舍五入成 0，
        /// 进而把吞吐算成 0
        double ElapsedMs() const
        {
            return std::chrono::duration<double, std::milli>(steady_clock::now() - start_).count();
        }

    private:
        steady_clock::time_point start_;
    };

    /// @brief 计算分位数（输入需已排序）。
    double Percentile(const std::vector<double> &sorted, const double p)
    {
        if (sorted.empty())
        {
            return 0.0;
        }
        const size_t idx = static_cast<size_t>(static_cast<double>(sorted.size() - 1) * p);
        return static_cast<double>(sorted[idx]);
    }

    /// @brief 启动一个只计数的服务端。
    std::string StartCountingServer(IpcServer &server, std::atomic<int> &counter)
    {
        const auto name = tyke_test_util::UniqueServerName("perf");
        REQUIRE(server
                    .Start(name,
                           [&counter](ClientId, const std::vector<uint8_t> &data,
                                      const ServerSendDataCallback &) -> ConsumeResult {
                               counter.fetch_add(1, std::memory_order_relaxed);
                               return ConsumeResult::Consumed(static_cast<uint32_t>(data.size()));
                           })
                    .has_value());
        return name;
    }
} // namespace

// =========================================================================
// 编解码吞吐（纯 CPU，不涉及 IPC）
// =========================================================================

TEST_CASE("perf: codec throughput", "[perf][codec]")
{
    constexpr int kIterations = 20000;

    auto request = Request::Acquire();
    request->SetRoute("/perf/codec").SetContent(ContentType::kJson, std::string(R"({"n":1,"s":"perf"})"));

    // 编码
    std::vector<uint8_t> bytes;
    {
        Stopwatch sw;
        for (int i = 0; i < kIterations; ++i)
        {
            bytes.clear();
            DataProc::EncodeRequest(*request, bytes);
        }
        const auto elapsed   = sw.ElapsedMs();
        const double per_sec = elapsed > 0 ? (kIterations * 1000.0 / static_cast<double>(elapsed))
                                           : 0.0;
        std::printf("[perf] codec encode: %d 次 / %.2f ms = %.0f ops/s (帧 %zu B)\n",
                    kIterations, elapsed, per_sec, bytes.size());
        CHECK(per_sec > 10000); // 明显退化的下界
    }

    // 解码
    {
        auto decoded  = Request::Acquire();
        uint32_t used = 0;
        Stopwatch sw;
        for (int i = 0; i < kIterations; ++i)
        {
            used = 0;
            (void) DataProc::DecodeRequest(bytes, *decoded);
        }
        const auto elapsed   = sw.ElapsedMs();
        const double per_sec = elapsed > 0 ? (kIterations * 1000.0 / static_cast<double>(elapsed))
                                           : 0.0;
        std::printf("[perf] codec decode: %d 次 / %.2f ms = %.0f ops/s\n",
                    kIterations, elapsed, per_sec);
        CHECK(per_sec > 10000);
    }
}

// =========================================================================
// 帧层吞吐
// =========================================================================

TEST_CASE("perf: frame build/extract throughput", "[perf][frame]")
{
    constexpr int kIterations = 50000;
    const std::vector<uint8_t> payload(256, 0x5A);

    {
        Stopwatch sw;
        for (int i = 0; i < kIterations; ++i)
        {
            (void) frame::FrameParser::BuildFrame(frame::kMsgData, payload);
        }
        const auto elapsed   = sw.ElapsedMs();
        const double per_sec = elapsed > 0 ? (kIterations * 1000.0 / static_cast<double>(elapsed))
                                           : 0.0;
        std::printf("[perf] frame build:  %d 次 / %.2f ms = %.0f ops/s\n",
                    kIterations, elapsed, per_sec);
        CHECK(per_sec > 10000);
    }

    {
        const auto whole = frame::FrameParser::BuildFrame(frame::kMsgData, payload);
        uint8_t type     = 0;
        std::vector<uint8_t> out;
        out.reserve(payload.size());

        Stopwatch sw;
        for (int i = 0; i < kIterations; ++i)
        {
            size_t cursor = 0;
            (void) frame::FrameParser::ExtractFrameAt(whole, cursor, type, out);
        }
        const auto elapsed   = sw.ElapsedMs();
        const double per_sec = elapsed > 0 ? (kIterations * 1000.0 / static_cast<double>(elapsed))
                                           : 0.0;
        std::printf("[perf] frame extract: %d 次 / %.2f ms = %.0f ops/s（游标解析）\n",
                    kIterations, elapsed, per_sec);
        CHECK(per_sec > 5000);
    }
}

// =========================================================================
// 长连接吞吐
// =========================================================================

TEST_CASE("perf: long connection throughput", "[perf][ipc][long]")
{
    constexpr int kMessages       = 5000;
    constexpr size_t kPayloadSize = 256;

    IpcServer server;
    // 本用例测吞吐而非背压：5000 条会超过默认每连接待派发队列上限 4096 条；
    // 主机负载高、派发线程暂时调度不进来时，服务端会按背压契约关闭连接，
    // 导致 received 停在 4096 附近而误报。放宽该用例的队列条数上限。
    ServerOptions options;
    options.max_pending_per_client = 65536;
    server.SetOptions(options);
    std::atomic<int> received{0};
    const auto name = StartCountingServer(server, received);

    IpcConnection client;
    REQUIRE(client.Connect(name, 5000).has_value());

    const auto payload = tyke_test_util::MakePattern(kPayloadSize);
    Stopwatch sw;
    int ok = 0;
    for (int i = 0; i < kMessages; ++i)
    {
        if (client.Write(payload.data(), payload.size(), 5000).has_value())
        {
            ++ok;
        }
    }
    const auto write_elapsed = sw.ElapsedMs();

    CHECK(tyke_test_util::WaitUntil([&received, ok] {
        return received.load() == ok;
    },
                                    60000));
    const auto total_elapsed = sw.ElapsedMs();

    const double send_rate = write_elapsed > 0
                                 ? (ok * 1000.0 / static_cast<double>(write_elapsed))
                                 : 0.0;
    const double e2e_rate  = total_elapsed > 0
                                 ? (received.load() * 1000.0 / static_cast<double>(total_elapsed))
                                 : 0.0;

    std::printf("[perf] 长连接: %d 条 x %zu B\n", ok, kPayloadSize);
    std::printf("[perf]   写入耗时 %.2f ms = %.0f msg/s\n",
                write_elapsed, send_rate);
    std::printf("[perf]   端到端   %.2f ms = %.0f msg/s（含服务端派发）\n",
                total_elapsed, e2e_rate);

    CHECK(received.load() == ok);
    CHECK(e2e_rate > 500); // 宽松下界：低于这个说明派发链断了

    client.Close();
    server.Stop();
}

// =========================================================================
// 短连接代价
// =========================================================================

TEST_CASE("perf: short connection cost", "[perf][ipc][short]")
{
    constexpr int kIterations     = 200;
    constexpr size_t kPayloadSize = 256;

    IpcServer server;
    std::atomic<int> received{0};
    const auto name = StartCountingServer(server, received);

    const auto payload = tyke_test_util::MakePattern(kPayloadSize);
    std::vector<double> latencies;
    latencies.reserve(kIterations);

    int connect_fail = 0;
    int write_fail   = 0;
    for (int i = 0; i < kIterations; ++i)
    {
        Stopwatch sw;
        IpcConnection client;
        const auto cr = client.Connect(name, 5000);
        if (cr.has_value())
        {
            if (!client.Write(payload.data(), payload.size(), 5000).has_value())
            {
                ++write_fail;
            }
            client.Close();
        }
        else
        {
            ++connect_fail;
            if (connect_fail <= 5)
            {
                std::printf("[perf]   connect #%d 失败: %s\n", i, cr.error().message().c_str());
            }
        }
        latencies.push_back(sw.ElapsedMs());
    }
    std::printf("[perf]   建连失败 %d，写入失败 %d\n", connect_fail, write_fail);

    CHECK(tyke_test_util::WaitUntil(
        [&received, kIterations] {
            return received.load() == kIterations;
        },
        30000));

    std::sort(latencies.begin(), latencies.end());
    const double total = std::accumulate(latencies.begin(), latencies.end(), 0.0);
    std::printf("[perf] 短连接: %d 次（每次 建连+写+断开）\n", kIterations);
    std::printf("[perf]   总耗时 %.2f ms，平均 %.2f ms/次\n",
                total, total / kIterations);
    std::printf("[perf]   p50=%.0f ms  p90=%.0f ms  p99=%.0f ms  max=%.0f ms\n",
                Percentile(latencies, 0.50), Percentile(latencies, 0.90),
                Percentile(latencies, 0.99), Percentile(latencies, 1.0));

    CHECK(received.load() == kIterations);
    // 单次建连+写+断开不该慢到秒级
    CHECK(Percentile(latencies, 0.99) < 5000.0);

    server.Stop();
}

// =========================================================================
// 并发客户端
// =========================================================================

TEST_CASE("perf: concurrent clients throughput", "[perf][ipc][concurrency]")
{
    constexpr int kClients        = 8;
    constexpr int kPerClient      = 500;
    constexpr size_t kPayloadSize = 256;

    IpcServer server;
    std::atomic<int> received{0};
    const auto name = StartCountingServer(server, received);

    std::atomic<int> written{0};
    Stopwatch sw;
    std::vector<std::thread> threads;
    threads.reserve(kClients);

    for (int c = 0; c < kClients; ++c)
    {
        threads.emplace_back([&, c] {
            IpcConnection client;
            if (!client.Connect(name, 5000).has_value())
            {
                return;
            }
            const auto payload = tyke_test_util::MakePattern(kPayloadSize + static_cast<size_t>(c));
            for (int i = 0; i < kPerClient; ++i)
            {
                if (client.Write(payload.data(), payload.size(), 5000).has_value())
                {
                    written.fetch_add(1, std::memory_order_relaxed);
                }
            }
            std::this_thread::sleep_for(milliseconds(200));
            client.Close();
        });
    }

    for (auto &t : threads)
    {
        t.join();
    }

    const auto expected = kClients * kPerClient;
    CHECK(tyke_test_util::WaitUntil(
        [&received, expected] {
            return received.load() == expected;
        },
        60000));
    const auto elapsed = sw.ElapsedMs();

    const double rate = elapsed > 0
                            ? (received.load() * 1000.0 / static_cast<double>(elapsed))
                            : 0.0;
    std::printf("[perf] 并发: %d 客户端 x %d 条 = %d 条 x %zu B\n",
                kClients, kPerClient, expected, kPayloadSize);
    std::printf("[perf]   %.2f ms = %.0f msg/s（written=%d received=%d）\n",
                elapsed, rate, written.load(), received.load());

    CHECK(received.load() == expected);
    CHECK(rate > 500);

    server.Stop();
}

// =========================================================================
// 大消息吞吐
// =========================================================================

TEST_CASE("perf: large message (fragmented) throughput", "[perf][ipc][large]")
{
    constexpr int kMessages       = 50;
    constexpr size_t kPayloadSize = 256 * 1024; // 4 片

    IpcServer server;
    std::atomic<int> received{0};
    const auto name = StartCountingServer(server, received);

    IpcConnection client;
    REQUIRE(client.Connect(name, 5000).has_value());

    const auto payload = tyke_test_util::MakePattern(kPayloadSize);
    Stopwatch sw;
    int ok = 0;
    for (int i = 0; i < kMessages; ++i)
    {
        if (client.Write(payload.data(), payload.size(), 10000).has_value())
        {
            ++ok;
        }
    }

    CHECK(tyke_test_util::WaitUntil(
        [&received, ok] {
            return received.load() == static_cast<int>(ok);
        },
        60000));
    const auto elapsed = sw.ElapsedMs();

    const double mb         = static_cast<double>(ok) * static_cast<double>(kPayloadSize) / (1024.0 * 1024.0);
    const double mb_per_sec = elapsed > 0 ? mb / (static_cast<double>(elapsed) / 1000.0) : 0.0;

    std::printf("[perf] 大消息: %d 条 x %zu KB = %.1f MB\n", ok, kPayloadSize / 1024, mb);
    std::printf("[perf]   %.2f ms = %.1f MB/s（%.0f msg/s，每条走 4 片分片）\n",
                elapsed, mb_per_sec,
                elapsed > 0 ? (ok * 1000.0 / static_cast<double>(elapsed)) : 0.0);

    CHECK(received.load() == static_cast<int>(ok));
    CHECK(mb_per_sec > 1.0); // 本机 IPC 不该慢到 1MB/s 以下

    client.Close();
    server.Stop();
}

// =========================================================================
// 派发队列压力
// =========================================================================

TEST_CASE("perf: slow consumer is bounded by the byte cap", "[perf][ipc][backpressure]")
{
    const auto name = tyke_test_util::UniqueServerName("bp");

    IpcServer server;
    ServerOptions options;
    // 把上限压小到"几条消息就能填满"，并配一个足够慢的回调。
    options.max_pending_bytes_per_client = 1024 * 1024;
    server.SetOptions(options);

    std::atomic<int> handled{0};
    REQUIRE(server
                .Start(name,
                       [&handled](ClientId, const std::vector<uint8_t> &data,
                                  const ServerSendDataCallback &) -> ConsumeResult {
                           // 慢回调：模拟"回调里有磁盘 I/O"，让队列堆积
                           std::this_thread::sleep_for(milliseconds(50));
                           handled.fetch_add(1, std::memory_order_relaxed);
                           return ConsumeResult::Consumed(static_cast<uint32_t>(data.size()));
                       })
                .has_value());

    IpcConnection client;
    REQUIRE(client.Connect(name, 5000).has_value());

    const auto payload = tyke_test_util::MakePattern(256 * 1024); // 256KB
    int sent           = 0;
    // 持续发送直到写失败（服务端因超限关闭该连接）或达到硬上限
    for (int i = 0; i < 400; ++i)
    {
        if (!client.Write(payload.data(), payload.size(), 2000).has_value())
        {
            break;
        }
        ++sent;
    }

    // 关键：写入必须在某个点停下来，而不是无限成功（那就是无上限）
    CHECK(sent < 400);
    // 注意这里必须等：回调是 10ms 的"慢消费者"，写循环结束时后台可能一条
    // 都还没跑完。直接断言 handled > 0 会变成"测回调速度"而不是"测背压生效"。
    CHECK(tyke_test_util::WaitUntil([&handled] {
        return handled.load() > 0;
    },
                                    15000));

    std::printf("[perf] 背压: 上限 4MB/连接，256KB x %d 条后写入停止，已处理 %d 条\n",
                sent, handled.load());

    client.Close();
    server.Stop();
}
