/**
 * @file io_worker_mode_test.cpp
 *
 * 覆盖以下语义在**两个平台**上的可观测行为：
 * 1. 启动只建 `io_worker_min_workers` 个，之后 worker 数 =
 *    `ceil(已建立连接数 / io_worker_threshold)`，夹到 `[min, max]`，
 *    且**只增不减**；
 * 2. `io_worker_threshold` 是"每个 worker 承载的连接数"，**不是连接上限**：
 *    连接是否被接受只由 `max_connections` 决定；
 * 3. 手动配置的 `io_worker_max_workers` 优先，不会被 CPU 核数改小；
 * 4. 扩容后的 worker 真的在干活；并发 accept 不超建；
 * 5. 有扩容的情况下 `Stop()` 也能在限定时间内正常退出（不死锁）。
 *
 * 线程数断言都按"CPU 核数"推导，因此在 4 核/8 核/16 核机器上都成立；
 * 测试本身把上限压到很小的值（<= 4），避免在核数很多的 CI 机器上开一堆
 * 无意义线程。
 */

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch.hpp>

#include "test_util.h"

#include "tyke/ipc/ipc_client.h"
#include "tyke/ipc/ipc_def.h"
#include "tyke/ipc/ipc_server.h"

// Windows SDK 的 <windows.h> 把 max/min 定义成宏（NOMINMAX 未必全局生效），
// 且 test_util.h / tyke 头文件会再次引入它。所以必须放在**全部 include 之后**
// 再取消宏，否则 std::max/std::min 的调用会被宏展开成语法错误。
#ifdef max
    #undef max
#endif
#ifdef min
    #undef min
#endif

using namespace std::chrono;
using tyke::ConsumeResult;
using tyke::IpcConnection;
using tyke::IpcServer;
using tyke::ServerOptions;
using tyke_test_util::UniqueServerName;
using tyke_test_util::WaitUntil;

namespace
{
    /// @brief 测试用的 CPU 核数（下限 2，与平台实现的 `hardware_concurrency()==0`
    ///        兜底一致）。
    uint32_t CpuCount()
    {
        const unsigned hw = std::thread::hardware_concurrency();
        return hw == 0 ? 2u : hw;
    }

    /// @brief 带连接计数与回显的最小服务端。
    ///
    /// 之所以单独写而不是复用 ipc_test.cpp 的 EchoServer：那边的 EchoServer
    /// 放在匿名命名空间里，跨 TU 不可见；而且这里是"扩容"用例，需要可控的
    /// 连接建立/断开计数。
    class CountingEchoServer
    {
    public:
        explicit CountingEchoServer(std::string name) : name_(std::move(name))
        {
            server_.SetConnectedCallback([this](tyke::ClientId) {
                connected_.fetch_add(1);
            });
            server_.SetDisconnectedCallback([this](tyke::ClientId) {
                disconnected_.fetch_add(1);
            });
        }

        ~CountingEchoServer() { ServeStop(); }

        /// @brief 应用参数并启动。返回 Start 是否成功。
        bool ServeStart(const ServerOptions &options)
        {
            server_.SetOptions(options);
            const auto started = server_.Start(
                name_,
                [this](tyke::ClientId cid, const std::vector<std::uint8_t> &data,
                       const tyke::ServerSendDataCallback &send) -> ConsumeResult {
                    received_.fetch_add(1);
                    if (send)
                    {
                        (void) send(cid, data);
                    }
                    return ConsumeResult::Consumed(static_cast<std::uint32_t>(data.size()));
                });
            return started.has_value();
        }

        void ServeStop() { server_.Stop(); }

        IpcServer &Server() { return server_; }
        const std::string &Name() const { return name_; }
        int Received() const { return received_.load(); }
        int Connected() const { return connected_.load(); }
        int Disconnected() const { return disconnected_.load(); }

    private:
        IpcServer server_;
        std::string name_;
        std::atomic<int> received_{0};
        std::atomic<int> connected_{0};
        std::atomic<int> disconnected_{0};
    };

    /**
     * @brief 建立 count 条连接，并等待服务端看到同样数量的连接。
     *
     * 客户端对象必须保持存活，否则析构即断开，连接数会回落。
     */
    bool ConnectMany(const std::string &name, std::vector<std::unique_ptr<IpcConnection>> &clients,
                     const int count, const CountingEchoServer &server)
    {
        clients.reserve(static_cast<size_t>(count));
        for (int i = 0; i < count; ++i)
        {
            auto client = std::make_unique<IpcConnection>();
            if (!client->Connect(name, 5000).has_value())
            {
                return false;
            }
            clients.push_back(std::move(client));
        }
        return WaitUntil([&server, count] {
            return server.Connected() >= count;
        },
                         5000);
    }
} // namespace

TEST_CASE("io_worker_mode: defaults are adjustable workers, not a fixed pool",
          "[ipc][workers]")
{
    const ServerOptions options;
    // 默认必须是"可变化的 worker"
    CHECK(options.io_worker_threshold == tyke::kIpcDefaultIoWorkerThreshold);
    CHECK(options.io_worker_max_workers == 0); // 0 = CPU 核数
    CHECK(options.io_worker_min_workers == 1);

    // 默认配置下：启动只用 1 个 worker，连接数上来后按阈值增长。
    const std::string name = UniqueServerName("wdef");
    CountingEchoServer server(name);
    REQUIRE(server.ServeStart(options));
    CHECK(server.Server().GetIoWorkerCount() == 1);

    std::vector<std::unique_ptr<IpcConnection>> clients;
    REQUIRE(ConnectMany(name, clients, 20, server));
    // 20 条连接 / 阈值 16 → 需要 2 个；1 核机器上限为 1，只能停在 1 个。
    const uint32_t expected = std::min(2u, CpuCount());
    CHECK(WaitUntil([&server, expected] {
        return server.Server().GetIoWorkerCount() >= expected;
    },
                    3000));
    CHECK(server.Server().GetIoWorkerCount() <= std::min(4u, CpuCount()));
    server.ServeStop();
}

TEST_CASE("io_worker_mode: four initial workers survive concurrent send/close",
          "[ipc][workers][stress]")
{
    // 多个连接在 4 个 I/O worker 上并发发送并立刻关闭。
    // 守护点：关闭/发送交错时不会崩溃、连接不会卡在事件循环里，Stop 有界返回。
    const std::string name = UniqueServerName("w4");
    CountingEchoServer server(name);

    ServerOptions options;
    options.io_worker_min_workers = 4;
    options.io_worker_max_workers = 4; // 手动上限不受 CPU 核数限制，保证 4 个初始 worker
    REQUIRE(server.ServeStart(options));
    CHECK(server.Server().GetIoWorkerCount() == 4u);

    constexpr int kClients  = 8;
    constexpr int kMessages = 100;
    std::atomic<int> connected{0};
    std::vector<std::thread> threads;
    threads.reserve(kClients);
    for (int t = 0; t < kClients; ++t)
    {
        threads.emplace_back(
            [&name, &connected, kClients, kMessages] {
                IpcConnection conn;
                if (!conn.Connect(name, 5000).has_value())
                {
                    return;
                }
                connected.fetch_add(1);
                for (int i = 0; i < kMessages; ++i)
                {
                    if (!conn.Write("ping", 4, 1000).has_value())
                    {
                        break;
                    }
                }
                conn.Close();
            });
    }
    for (auto &th : threads)
    {
        th.join();
    }
    CHECK(connected.load() == kClients);
    CHECK(WaitUntil([&server, kClients] {
        return server.Connected() >= kClients;
    },
                    5000));

    const auto stop_start = steady_clock::now();
    server.ServeStop();
    CHECK(duration_cast<seconds>(steady_clock::now() - stop_start).count() < 10);
}

TEST_CASE("io_worker_mode: on-demand grows one worker per threshold connections",
          "[ipc][workers]")
{
    const std::string name = UniqueServerName("wgrow");
    CountingEchoServer server(name);

    // 阈值 3 = "每个 worker 承载 3 条连接"：4 条 → 2 个；7 条 → 3 个；
    // 10 条 → 4 个（封顶）。上限显式配 4，验证"手动 max 不会被 CPU 核数改小"。
    constexpr uint32_t cap = 4;
    ServerOptions options;
    options.io_worker_min_workers = 1;
    options.io_worker_threshold   = 3;
    options.io_worker_max_workers = cap;
    options.listen_backlog        = 32;

    REQUIRE(server.ServeStart(options));
    CHECK(server.Server().GetIoWorkerCount() == 1);

    std::vector<std::unique_ptr<IpcConnection>> clients;

    SECTION("worker count follows ceil(connections / threshold)")
    {
        // 3 条连接 = 恰好一个 worker 的阈值容量，不应扩容。
        REQUIRE(ConnectMany(name, clients, 3, server));
        std::this_thread::sleep_for(milliseconds(150));
        CHECK(server.Server().GetIoWorkerCount() == 1);

        // 第 4 条超过单 worker 阈值 → 2 个。
        std::vector<std::unique_ptr<IpcConnection>> extra;
        REQUIRE(ConnectMany(name, extra, 1, server));
        CHECK(WaitUntil([&server] {
            return server.Server().GetIoWorkerCount() == 2;
        },
                        3000));
        // 不会多建。
        std::this_thread::sleep_for(milliseconds(100));
        CHECK(server.Server().GetIoWorkerCount() == 2);
    }

    SECTION("growth is monotonic and capped")
    {
        REQUIRE(ConnectMany(name, clients, 4, server));
        REQUIRE(WaitUntil([&server] {
            return server.Server().GetIoWorkerCount() >= 2;
        },
                          3000));

        std::vector<std::unique_ptr<IpcConnection>> more;
        REQUIRE(ConnectMany(name, more, 6, server)); // 合计 10 条连接 → ceil(10/3)=4
        CHECK(WaitUntil([&server, cap] {
            return server.Server().GetIoWorkerCount() == cap;
        },
                        3000));

        // 只增不减：先把第二批连接全部断开，稍等后 worker 数不回落。
        more.clear();
        CHECK(WaitUntil([&server] {
            return server.Disconnected() >= 6;
        },
                        5000));
        std::this_thread::sleep_for(milliseconds(150));
        CHECK(server.Server().GetIoWorkerCount() == cap);
    }

    SECTION("workers created on demand still serve traffic")
    {
        REQUIRE(ConnectMany(name, clients, 7, server));
        CHECK(WaitUntil([&server] {
            return server.Server().GetIoWorkerCount() >= 2;
        },
                        3000));

        const size_t kMessages                  = 40;
        const std::vector<std::uint8_t> payload = tyke_test_util::MakePattern(128);
        for (auto &client : clients)
        {
            for (size_t i = 0; i < kMessages; ++i)
            {
                REQUIRE(client->Write(payload.data(), payload.size()).has_value());
            }
        }
        const int expected_msgs = static_cast<int>(kMessages * clients.size());
        CHECK(WaitUntil([&server, expected_msgs] {
            return server.Received() >= expected_msgs;
        },
                        10000));
    }

    SECTION("concurrent accepts grow the pool safely")
    {
        // 8 个线程同时建立连接，验证 MaybeGrowWorkers 的"目标判断 + 建线程"
        // 在并发 accept 下不会超建、漏建或崩溃。
        constexpr int kThreads   = 8;
        constexpr int kPerThread = 3;
        std::vector<std::vector<std::unique_ptr<IpcConnection>>> groups(kThreads);
        std::vector<std::thread> connectors;
        connectors.reserve(kThreads);
        for (int t = 0; t < kThreads; ++t)
        {
            connectors.emplace_back([&, t] {
                groups[t].reserve(kPerThread);
                for (int i = 0; i < kPerThread; ++i)
                {
                    auto client = std::make_unique<IpcConnection>();
                    if (client->Connect(name, 5000).has_value())
                    {
                        groups[t].push_back(std::move(client));
                    }
                }
            });
        }
        for (auto &t : connectors)
        {
            t.join();
        }

        const int connected = server.Connected();
        REQUIRE(connected >= 1);
        CHECK(WaitUntil([&server, cap] {
            return server.Server().GetIoWorkerCount() == cap;
        },
                        5000));
        // 上限意味着"不会超建"：即使连接更多，worker 数也不超过 cap。
        CHECK(server.Server().GetIoWorkerCount() <= cap);
        // groups 在 section 结束时先析构（连接关闭），随后 Stop 仍应正常。
        groups.clear();

        // 有扩容线程存在时 Stop 也必须能正常返回（不卡死在 join 上）。
        const auto stop_begin = std::chrono::steady_clock::now();
        server.ServeStop();
        const auto stop_ms = duration_cast<milliseconds>(std::chrono::steady_clock::now() - stop_begin).count();
        CHECK(stop_ms < 5000);
        CHECK(server.Server().GetIoWorkerCount() == 0);
    }

    // 兜底：SECTION 之外也 Stop 一次（幂等），确保任何分支退出时资源都释放。
    server.ServeStop();
    CHECK(server.Server().GetIoWorkerCount() == 0);
}

TEST_CASE("io_worker_mode: manual max_workers is honored even above CPU count",
          "[ipc][workers]")
{
    const std::string name = UniqueServerName("wmax");
    CountingEchoServer server(name);

    // 手动 max 不允许被 CPU 核数悄悄改小（cap 至少比 CPU 多 1）；硬上限 64。
    // 阈值 1 让每条连接都需要一个 worker，便于直接断言"worker 数 = 手动配置值"。
    const uint32_t cpu = CpuCount();
    const uint32_t cap = std::min(cpu + 1u, 64u);
    // 单核机器上 cap = 2、阈值 1 时 2 条连接需要 2 个 worker，仍可观测。
    ServerOptions options;
    options.io_worker_min_workers = 1;
    options.io_worker_threshold   = 1;
    options.io_worker_max_workers = cap;
    options.listen_backlog        = 255;

    REQUIRE(server.ServeStart(options));
    CHECK(server.Server().GetIoWorkerCount() == 1);

    std::vector<std::unique_ptr<IpcConnection>> clients;
    REQUIRE(ConnectMany(name, clients, static_cast<int>(cap), server));
    CHECK(WaitUntil([&server, cap] {
        return server.Server().GetIoWorkerCount() == cap;
    },
                    5000));
    // 连接本身不设阈值：cap 条连接全部建立成功（上面 ConnectMany 已断言）。
    CHECK(server.Server().GetIoWorkerCount() <= cap);
}

TEST_CASE("io_worker_mode: on-demand min_workers above cap is clamped", "[ipc][workers]")
{
    const std::string name = UniqueServerName("wclamp");
    CountingEchoServer server(name);

    ServerOptions options;
    options.io_worker_min_workers = 64; // 远高于上限
    options.io_worker_max_workers = 2;
    options.io_worker_threshold   = 0; // 0 归一化为默认阈值

    REQUIRE(server.ServeStart(options));
    // 初始值被夹到上限：不会出现 min > max 的非法状态。
    // 上限显式配 2，不受 CPU 核数影响（手动配置优先）。
    CHECK(server.Server().GetIoWorkerCount() == 2);

    // 阈值 0 被归一化成默认值（16）：2 条连接不会触发扩容，也不会除零。
    std::vector<std::unique_ptr<IpcConnection>> clients;
    REQUIRE(ConnectMany(name, clients, 2, server));
    std::this_thread::sleep_for(milliseconds(100));
    CHECK(server.Server().GetIoWorkerCount() == 2);
}
