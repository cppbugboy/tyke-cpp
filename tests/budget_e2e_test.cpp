/**
 * @file budget_e2e_test.cpp
 * @brief 服务端级 / 进程级容量预算 + 每连接限额 + 例外豁免 + 小配额集成测试。
 *
 * 与 Rust `tyke-rust/crates/transport/tests/budget_e2e.rs`、Go `ipc/budget_e2e_test.go`
 * 覆盖同一组场景（经公开 `IpcServer` / `IpcConnection` API）：
 * - 跨连接待派发预算拒绝前高水位符合配置，拒绝走 Overloaded 回包 + 优雅关闭；
 * - 跨连接待写预算拒绝只回 Overloaded（不误杀健康连接），对端读走后额度归还；
 * - 豁免连接跳过跨连接预算、仍受每连接限额；
 * - 进程级预算跨服务端实例共享；
 * - 小配额多租户（大小消息混合）下健康连接持续有吞吐，停止后资源回基线；
 * - 业务线程池被占满时已入队消息与额度保留，释放占位后无需新消息自动交付。
 *
 * 说明：C++ 全局线程池没有运行期队列上限设置，`SubmitCb` 仅在队列满时拒绝。
 * "Submit 被拒绝 → draining 复位 → 保留额度 → WakeDeferred 重投" 这条分支由
 * `dispatch_test.cpp` 的单元用例覆盖；本文件同时验证占满 worker 时的暂停与自动续跑。
 *
 * 注意：测试输出不包含业务载荷内容或身份敏感明细。
 */

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch.hpp>

#include "test_util.h"

#include "tyke/component/thread_pool.h"
#include "tyke/ipc/ipc_client.h"
#include "tyke/ipc/ipc_server.h"

using namespace tyke;
using namespace std::chrono;

namespace
{
    using tyke_test_util::MakePattern;
    using tyke_test_util::UniqueServerName;
    using tyke_test_util::WaitUntil;

    constexpr size_t kKiB = 1024;
    constexpr size_t kMiB = 1024 * 1024;

    /**
     * @brief 把全局业务线程池固定成指定大小（关闭自动扩缩容）。
     *
     * 必须在 `IpcServer::Start()` 之前调用：`Start()` 只在 `WorkerCount()==0`
     * 时才惰性初始化线程池。全局池是进程级单例，用例必须串行执行。
     */
    void FixGlobalPool(const size_t workers, const size_t queue_capacity = 4096)
    {
        auto &pool = GetGlobalThreadPool();
        (void) pool.Stop(false, std::chrono::milliseconds(0));
        ThreadPoolConfig cfg;
        cfg.initial_workers        = workers;
        cfg.min_workers            = workers;
        cfg.max_workers            = workers;
        cfg.enable_auto_scale      = false;
        cfg.initial_queue_capacity = queue_capacity;
        cfg.enable_metrics         = true;
        pool.InitWithConfig(cfg);
        REQUIRE(pool.WorkerCount() == workers);
    }

    /// @brief 占住全局业务线程池的全部 worker（受控阻塞），析构/显式释放时放行。
    class PoolBlock
    {
    public:
        PoolBlock() = default;
        ~PoolBlock() { Unblock(); }

        PoolBlock(const PoolBlock &)            = delete;
        PoolBlock &operator=(const PoolBlock &) = delete;

        /// @brief 提交与 worker 数相同的占位任务，并等到它们全部被取走。
        void engage()
        {
            workers_ = GetGlobalThreadPool().WorkerCount();
            REQUIRE(workers_ > 0);
            for (size_t i = 0; i < workers_; ++i)
            {
                REQUIRE(GetGlobalThreadPool().Submit([this]() {
                    std::unique_lock<std::mutex> lk(mu_);
                    cv_.wait(lk, [this]() { return open_; });
                    done_.fetch_add(1, std::memory_order_acq_rel);
                }));
            }
            REQUIRE(WaitUntil(
                [&]() {
                    return GetGlobalThreadPool().QueueSize() == 0 &&
                           GetGlobalThreadPool().ActiveTaskCount() >= workers_;
                },
                5000));
        }

        /// @brief 放行占位任务并等待它们全部退出。
        void release()
        {
            Unblock();
            REQUIRE(WaitUntil([&]() { return done_.load(std::memory_order_acquire) >= workers_; }, 5000));
        }

    private:
        void Unblock()
        {
            {
                std::lock_guard<std::mutex> lk(mu_);
                open_ = true;
            }
            cv_.notify_all();
        }

        std::mutex mu_;
        std::condition_variable cv_;
        bool open_ = false;
        std::atomic<size_t> done_{0};
        size_t workers_ = 0;
    };

    /// @brief 设置进程级预算并在析构时恢复原值（只影响后续占用）。
    class ProcessBudgetGuard
    {
    public:
        explicit ProcessBudgetGuard(const size_t limit) : previous_(GetProcessBudgetSnapshot().limit)
        {
            SetProcessBudgetLimit(limit);
        }
        ~ProcessBudgetGuard() { SetProcessBudgetLimit(previous_); }
        ProcessBudgetGuard(const ProcessBudgetGuard &)            = delete;
        ProcessBudgetGuard &operator=(const ProcessBudgetGuard &) = delete;

    private:
        size_t previous_ = 0;
    };

    struct ReadOutcome
    {
        std::vector<size_t> lens;
        bool closed = false;
    };

    /**
     * @brief 读取至多 expect 条逻辑消息（只记录长度，不保留/输出载荷内容）。
     *
     * 回调始终返回 false：ReadLoop 在回调返回 true 时会丢弃同批剩余消息。
     * 读超时后再次进入 ReadLoop，协议重组状态跨调用保留。
     */
    ReadOutcome ReadMessages(IpcConnection &client, const size_t expect, const uint32_t total_ms)
    {
        ReadOutcome out;
        const auto deadline = steady_clock::now() + milliseconds(total_ms);
        while (out.lens.size() < expect && steady_clock::now() < deadline)
        {
            const auto r = client.ReadLoop(
                [&out](const std::vector<uint8_t> &msg) -> bool {
                    out.lens.push_back(msg.size());
                    return false;
                },
                100);
            if (r.IsPeerClosed() || r.IsClosedByLocal() || r.status() == ReadLoopStatus::kError)
            {
                out.closed = true;
                break;
            }
        }
        return out;
    }

    bool IsOverloaded(const Status &st)
    {
        return !st.ok() && st.error().code() == InternalErrorCode::kOverloaded;
    }

    bool MessageContains(const Status &st, const char *needle)
    {
        return !st.ok() && st.error().message().find(needle) != std::string::npos;
    }

    /// @brief 连接一条连接，等待服务端给出 ClientId（"hello" 触发已建立连接与首帧）。
    ClientId ConnectAndIdentify(IpcServer &server, IpcConnection &client, const std::string &name)
    {
        std::mutex mu;
        ClientId id = 0;
        bool has_id = false;
        server.SetConnectedCallback([&](const ClientId cid) {
            std::lock_guard<std::mutex> lk(mu);
            id     = cid;
            has_id = true;
        });
        REQUIRE(client.Connect(name, 5000).has_value());
        REQUIRE(client.Write("hello", 5, 3000).has_value());
        REQUIRE(WaitUntil(
            [&]() {
                std::lock_guard<std::mutex> lk(mu);
                return has_id;
            },
            5000));
        std::lock_guard<std::mutex> lk(mu);
        return id;
    }
} // namespace

TEST_CASE("budget e2e: dispatch budget rejects with overload and releases", "[budget][e2e]")
{
    FixGlobalPool(1);
    const auto name = UniqueServerName("bd_disp");

    IpcServer server;
    ServerOptions options;
    options.max_pending_per_client       = 4096;
    options.max_pending_bytes_per_client = 1 * kMiB;
    options.max_pending_bytes            = 3000; // 30 条 100 字节消息
    options.io_worker_min_workers        = 1;
    options.io_worker_max_workers        = 1;
    options.io_worker_threshold          = 16;
    server.SetOptions(options);

    const std::vector<uint8_t> overload_reply = {'O', 'V', 'E', 'R', 'L', 'O', 'A', 'D', 'E', 'D'};
    server.SetOverloadCallback([&server, &overload_reply](ClientId cid, const std::vector<uint8_t> &) {
        (void) server.SendToClient(cid, overload_reply);
    });

    std::atomic<size_t> seen{0};
    REQUIRE(server
                .Start(name,
                       [&seen](ClientId, const std::vector<uint8_t> &data, const ServerSendDataCallback &) -> ConsumeResult {
                           seen.fetch_add(1, std::memory_order_acq_rel);
                           return ConsumeResult::Consumed(static_cast<uint32_t>(data.size()));
                       })
                .has_value());

    PoolBlock block;
    block.engage();

    IpcConnection client;
    REQUIRE(client.Connect(name, 5000).has_value());
    // 握手占 2 字节预算，确保服务端已接纳连接。
    REQUIRE(client.Write("hi", 2, 3000).has_value());
    std::this_thread::sleep_for(milliseconds(100));

    const auto msg = MakePattern(100);
    size_t wrote   = 0;
    for (int i = 0; i < 60; ++i)
    {
        if (!client.Write(msg.data(), msg.size(), 3000).has_value())
        {
            break;
        }
        ++wrote;
    }
    CHECK(wrote >= 30);

    // 服务端回过载包后应有序关闭。命名管道关闭前没有半关闭语义（DisconnectNamedPipe
    // 直接丢弃未读字节），回包不一定送达；Linux / Windows AF_UNIX 上应先收到回包且以
    // FIN 关闭。两端都要求：连接最终关闭。
    bool seen_overload = false;
    bool closed        = false;
    const auto deadline = steady_clock::now() + seconds(5);
    while (steady_clock::now() < deadline && !closed)
    {
        const auto r = client.ReadLoop(
            [&](const std::vector<uint8_t> &m) -> bool {
                if (m == overload_reply)
                {
                    seen_overload = true;
                }
                return false;
            },
            100);
        if (r.IsPeerClosed() || r.IsClosedByLocal() || r.status() == ReadLoopStatus::kError)
        {
            closed = true;
        }
    }
    CHECK(closed);
#if defined(__linux__)
    CHECK(seen_overload);
#elif defined(_WIN32)
    if (AfUnixAvailable())
    {
        CHECK(seen_overload);
    }
#endif

    const auto snap = server.GetBudgetSnapshot();
    CHECK(snap.dispatch.limit == 3000);
    CHECK(snap.dispatch.high_water > 0);
    CHECK(snap.dispatch.high_water <= 3000);
    CHECK(snap.dispatch.rejected >= 1);
    CHECK(seen.load() == 0);

    block.release();
    REQUIRE(WaitUntil([&]() { return server.GetBudgetSnapshot().dispatch.used == 0; }, 5000));

    client.Close();
    server.Stop();
    const auto after = server.GetBudgetSnapshot();
    CHECK(after.dispatch.used == 0);
    CHECK(after.write.used == 0);
    CHECK(GetProcessBudgetSnapshot().used == 0);
}

TEST_CASE("budget e2e: write budget rejects without closing and recovers", "[budget][e2e]")
{
    FixGlobalPool(1);
    const auto name = UniqueServerName("bd_wr");

    IpcServer server;
    ServerOptions options;
    options.max_pending_write_bytes_per_client = 8 * kMiB;
    options.max_pending_write_bytes            = 2 * kMiB;
    options.io_worker_min_workers              = 1;
    options.io_worker_max_workers              = 1;
    options.io_worker_threshold                = 16;
    server.SetOptions(options);

    std::atomic<size_t> received{0};
    REQUIRE(server
                .Start(name,
                       [&received](ClientId, const std::vector<uint8_t> &data,
                                   const ServerSendDataCallback &) -> ConsumeResult {
                           received.fetch_add(1, std::memory_order_acq_rel);
                           return ConsumeResult::Consumed(static_cast<uint32_t>(data.size()));
                       })
                .has_value());

    IpcConnection client;
    const ClientId id = ConnectAndIdentify(server, client, name);

    const auto payload = MakePattern(1 * kMiB);
    size_t accepted    = 0;
    Status err;
    for (int i = 0; i < 32; ++i)
    {
        auto r = server.SendToClient(id, payload);
        if (r)
        {
            ++accepted;
            continue;
        }
        err = r;
        break;
    }
    CHECK(accepted >= 1);
    CHECK(IsOverloaded(err));
    CHECK(MessageContains(err, "server write budget exhausted"));

    const auto snap = server.GetBudgetSnapshot();
    CHECK(snap.write.limit == 2 * kMiB);
    CHECK(snap.write.high_water <= snap.write.limit);
    CHECK(snap.write.rejected >= 1);

    // 健康连接未被误杀：已接受的消息全部可达且尺寸一致。
    const auto lens = ReadMessages(client, accepted, 10000);
    REQUIRE(lens.lens.size() >= accepted);
    for (size_t i = 0; i < accepted; ++i)
    {
        CHECK(lens.lens[i] == 1 * kMiB);
    }
    REQUIRE(WaitUntil([&]() { return server.GetBudgetSnapshot().write.used == 0; }, 5000));

    // 额度归还后同一连接可继续收发。
    REQUIRE(server.SendToClient(id, {'a', 'f', 't', 'e', 'r'}).has_value());
    const auto after = ReadMessages(client, 1, 5000);
    REQUIRE(after.lens.size() >= 1);
    CHECK(after.lens[0] == 5);
    REQUIRE(WaitUntil([&]() { return server.GetBudgetSnapshot().write.used == 0; }, 5000));

    client.Close();
    server.Stop();
    CHECK(server.GetBudgetSnapshot().write.used == 0);
    CHECK(GetProcessBudgetSnapshot().used == 0);
}

TEST_CASE("budget e2e: exempt connection bypasses cross-connection budget", "[budget][e2e]")
{
    FixGlobalPool(1);
    const auto name = UniqueServerName("bd_exempt");

    IpcServer server;
    ServerOptions options;
    options.max_pending_write_bytes_per_client = 1 * kMiB;
    options.max_pending_write_bytes            = 64; // 任何一条消息都超过服务端预算
    options.io_worker_min_workers              = 1;
    options.io_worker_max_workers              = 1;
    options.io_worker_threshold                = 16;
    server.SetOptions(options);

    std::atomic<size_t> received{0};
    REQUIRE(server
                .Start(name,
                       [&received](ClientId, const std::vector<uint8_t> &data,
                                   const ServerSendDataCallback &) -> ConsumeResult {
                           received.fetch_add(1, std::memory_order_acq_rel);
                           return ConsumeResult::Consumed(static_cast<uint32_t>(data.size()));
                       })
                .has_value());

    IpcConnection client;
    const ClientId id = ConnectAndIdentify(server, client, name);

    // 未豁免：被服务端写预算拒绝，但连接保持存活。
    const auto r1 = server.SendToClient(id, MakePattern(256 * kKiB));
    CHECK(IsOverloaded(r1));
    CHECK(MessageContains(r1, "server write budget exhausted"));
    CHECK(server.GetConnectedClientCount() == 1);

    REQUIRE(server.SetConnectionExempt(id, true));
    const auto rejected_before = server.GetBudgetSnapshot().write.rejected;
    for (int i = 0; i < 3; ++i)
    {
        REQUIRE(server.SendToClient(id, MakePattern(256 * kKiB)).has_value());
        const auto lens = ReadMessages(client, 1, 10000);
        REQUIRE(lens.lens.size() >= 1);
        CHECK(lens.lens[0] == 256 * kKiB);
    }
    REQUIRE(WaitUntil([&]() { return server.GetBudgetSnapshot().write.used == 0; }, 5000));
    CHECK(server.GetBudgetSnapshot().write.rejected == rejected_before);

    // 豁免仍受每连接待写字节上限约束：超限触发慢消费者关闭。
    const auto r2 = server.SendToClient(id, MakePattern(1 * kMiB));
    CHECK(IsOverloaded(r2));
    CHECK(MessageContains(r2, "write queue full"));
    REQUIRE(WaitUntil([&]() { return server.GetConnectedClientCount() == 0; }, 5000));
    CHECK(server.GetBudgetSnapshot().write.used == 0);

    client.Close();
    server.Stop();
    CHECK(GetProcessBudgetSnapshot().used == 0);
}

TEST_CASE("budget e2e: process budget is shared across servers", "[budget][e2e]")
{
    FixGlobalPool(1);
    ProcessBudgetGuard guard(2 * kMiB);

    const auto make_server = [](const std::string &name, IpcServer &server, std::atomic<size_t> &received) {
        ServerOptions options;
        options.max_pending_write_bytes_per_client = 8 * kMiB;
        options.max_pending_write_bytes            = 0; // 仅进程预算生效
        options.io_worker_min_workers              = 1;
        options.io_worker_max_workers              = 1;
        options.io_worker_threshold                = 16;
        server.SetOptions(options);
        REQUIRE(server
                    .Start(name,
                           [&received](ClientId, const std::vector<uint8_t> &data,
                                       const ServerSendDataCallback &) -> ConsumeResult {
                               received.fetch_add(1, std::memory_order_acq_rel);
                               return ConsumeResult::Consumed(static_cast<uint32_t>(data.size()));
                           })
                    .has_value());
    };

    const auto name0 = UniqueServerName("bd_proc0");
    const auto name1 = UniqueServerName("bd_proc1");
    IpcServer server0;
    IpcServer server1;
    std::atomic<size_t> received0{0};
    std::atomic<size_t> received1{0};
    make_server(name0, server0, received0);
    make_server(name1, server1, received1);

    IpcConnection client0;
    IpcConnection client1;
    const ClientId id0 = ConnectAndIdentify(server0, client0, name0);
    const ClientId id1 = ConnectAndIdentify(server1, client1, name1);

    IpcServer *servers[2]    = {&server0, &server1};
    IpcConnection *clients[2] = {&client0, &client1};
    const ClientId ids[2]    = {id0, id1};
    size_t accepted[2]       = {0, 0};
    Status err;
    const auto payload = MakePattern(1 * kMiB);

    bool rejected = false;
    for (int round = 0; round < 32 && !rejected; ++round)
    {
        for (int i = 0; i < 2; ++i)
        {
            auto r = servers[i]->SendToClient(ids[i], payload);
            if (r)
            {
                ++accepted[i];
                continue;
            }
            err      = r;
            rejected = true;
            break;
        }
    }
    REQUIRE(rejected);
    CHECK(IsOverloaded(err));
    CHECK(MessageContains(err, "process write budget exhausted"));
    CHECK(accepted[0] + accepted[1] >= 1);

    const auto ps = GetProcessBudgetSnapshot();
    CHECK(ps.limit == 2 * kMiB);
    CHECK(ps.high_water <= ps.limit);
    CHECK(ps.rejected >= 1);

    for (int i = 0; i < 2; ++i)
    {
        const auto lens = ReadMessages(*clients[i], accepted[i], 10000);
        REQUIRE(lens.lens.size() >= accepted[i]);
        for (size_t j = 0; j < accepted[i]; ++j)
        {
            CHECK(lens.lens[j] == 1 * kMiB);
        }
    }
    REQUIRE(WaitUntil([&]() { return GetProcessBudgetSnapshot().used == 0; }, 5000));

    // 进程预算归还后两个服务端都可继续发送。
    for (int i = 0; i < 2; ++i)
    {
        REQUIRE(servers[i]->SendToClient(ids[i], {'o', 'k'}).has_value());
        const auto lens = ReadMessages(*clients[i], 1, 5000);
        REQUIRE(lens.lens.size() >= 1);
        CHECK(lens.lens[0] == 2);
    }

    client0.Close();
    client1.Close();
    server0.Stop();
    server1.Stop();
    CHECK(GetProcessBudgetSnapshot().used == 0);
}

TEST_CASE("budget e2e: small quota multi-tenant mixed sizes and shutdown", "[budget][e2e]")
{
    FixGlobalPool(2);
    const auto name = UniqueServerName("bd_multi");

    IpcServer server;
    ServerOptions options;
    options.max_connections                     = 16;
    options.max_pending_per_client              = 64;
    options.max_pending_bytes_per_client        = 128 * kKiB;
    options.max_pending_bytes                   = 512 * kKiB;
    options.max_pending_write_bytes_per_client  = 256 * kKiB;
    options.max_pending_write_bytes             = 256 * kKiB;
    options.io_worker_min_workers               = 2;
    options.io_worker_max_workers               = 2;
    options.io_worker_threshold                 = 16;
    server.SetOptions(options);

    std::atomic<size_t> received{0};
    REQUIRE(server
                .Start(name,
                       [&received](ClientId, const std::vector<uint8_t> &data,
                                   const ServerSendDataCallback &) -> ConsumeResult {
                           received.fetch_add(1, std::memory_order_acq_rel);
                           return ConsumeResult::Consumed(static_cast<uint32_t>(data.size()));
                       })
                .has_value());

    constexpr int kHealthy    = 4;
    constexpr int kRounds     = 20;
    constexpr size_t kSent    = static_cast<size_t>(kHealthy) * kRounds;
    const auto small_msg      = MakePattern(64);
    const auto large_msg      = MakePattern(4096);

    std::vector<IpcConnection> clients(kHealthy);
    for (int i = 0; i < kHealthy; ++i)
    {
        REQUIRE(clients[static_cast<size_t>(i)].Connect(name, 5000).has_value());
    }
    // 慢消费者：连上后不读任何数据（验证服务端不因空闲/慢读者阻塞其它连接）。
    IpcConnection slow;
    REQUIRE(slow.Connect(name, 5000).has_value());

    const auto start = steady_clock::now();
    for (int r = 0; r < kRounds; ++r)
    {
        const auto &msg = (r % 2 == 0) ? small_msg : large_msg;
        for (int i = 0; i < kHealthy; ++i)
        {
            REQUIRE(clients[static_cast<size_t>(i)].Write(msg.data(), msg.size(), 3000).has_value());
        }
    }
    REQUIRE(WaitUntil([&]() { return received.load(std::memory_order_acquire) >= 16; }, 5000));
    CHECK(steady_clock::now() - start < seconds(5));
    REQUIRE(WaitUntil([&]() { return received.load(std::memory_order_acquire) == kSent; }, 10000));

    const auto snap = server.GetBudgetSnapshot();
    CHECK(snap.dispatch.high_water <= snap.dispatch.limit);
    CHECK(snap.write.high_water <= snap.write.limit);

    for (auto &c : clients)
    {
        c.Close();
    }
    slow.Close();
    server.Stop();

    CHECK(server.GetConnectedClientCount() == 0);
    const auto after = server.GetBudgetSnapshot();
    CHECK(after.dispatch.used == 0);
    CHECK(after.write.used == 0);
    CHECK(GetProcessBudgetSnapshot().used == 0);
}

TEST_CASE("budget e2e: occupied pool pauses dispatch and auto-delivers after release", "[budget][e2e]")
{
    FixGlobalPool(1);
    const auto name = UniqueServerName("bd_occ");

    IpcServer server;
    ServerOptions options;
    options.max_pending_bytes      = 64 * kKiB;
    options.io_worker_min_workers  = 1;
    options.io_worker_max_workers  = 1;
    options.io_worker_threshold    = 16;
    server.SetOptions(options);

    std::atomic<size_t> delivered{0};
    REQUIRE(server
                .Start(name,
                       [&delivered](ClientId, const std::vector<uint8_t> &data,
                                    const ServerSendDataCallback &) -> ConsumeResult {
                           delivered.fetch_add(1, std::memory_order_acq_rel);
                           return ConsumeResult::Consumed(static_cast<uint32_t>(data.size()));
                       })
                .has_value());

    IpcConnection client;
    REQUIRE(client.Connect(name, 5000).has_value());

    PoolBlock block;
    block.engage();

    // 业务 worker 全被占位任务占用：消息只能留在每连接派发队列中并占用预算。
    const auto queued_msg = MakePattern(6);
    for (int i = 0; i < 8; ++i)
    {
        REQUIRE(client.Write(queued_msg.data(), queued_msg.size(), 3000).has_value());
    }
    REQUIRE(WaitUntil([&]() { return server.GetBudgetSnapshot().dispatch.used > 0; }, 5000));
    CHECK(delivered.load(std::memory_order_acquire) == 0);
    const size_t held = server.GetBudgetSnapshot().dispatch.used;
    CHECK(held > 0);

    // 释放占位任务后，排队的 drain 任务自行续跑（无需新消息或显式唤醒）。
    block.release();
    REQUIRE(WaitUntil([&]() { return delivered.load(std::memory_order_acquire) == 8; }, 5000));
    REQUIRE(WaitUntil([&]() { return server.GetBudgetSnapshot().dispatch.used == 0; }, 5000));

    client.Close();
    server.Stop();
    CHECK(server.GetBudgetSnapshot().dispatch.used == 0);
    CHECK(server.GetBudgetSnapshot().write.used == 0);
    CHECK(GetProcessBudgetSnapshot().used == 0);
}
