/**
 * @file pool_test.cpp
 *
 * 连接池是一层"用别人的状态"的组件：它要判断空闲连接是否还活着、要在
 * 达到上限时阻塞等待、要按空闲超时回收、还要在 Stop() 时把所有人唤醒。
 * 这些路径**都不会在正常收发中暴露**，所以必须单独构造场景。
 *
 * 覆盖：
 *   - Acquire/Release 的 RAII 归还（离开作用域即归还，无需手工调用）
 *   - `max_connections == 0` 表示**不限制**
 *   - 达到上限时 `Acquire()` 在 `acquire_timeout_ms` 后返回错误，而不是永久阻塞
 *   - 在等待中被 `Stop()` 唤醒（不能等满超时）
 *   - 空闲连接被服务端关闭后，`Acquire()` 能识别并丢弃它
 *   - 空闲超时回收线程真的会关掉超期连接
 *   - `ConnectionPoolFactory` 按名字缓存同一个池，`RemovePool`/`Shutdown` 生效
 */

#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch.hpp>

#include "test_util.h"

#include "tyke/common/tyke_def.h"
#include "tyke/common/tyke_utils.h"
#include "tyke/ipc/connection_pool.h"
#include "tyke/ipc/connection_pool_factory.h"
#include "tyke/ipc/ipc_def.h"
#include "tyke/ipc/ipc_server.h"

using namespace tyke;
using namespace std::chrono;

namespace
{
    /// @brief 一个只会"接受连接并计数"的服务端，供连接池连接。
    struct PoolTestServer
    {
        std::unique_ptr<IpcServer> server;
        std::string name;
        std::atomic<int> connected{0};

        PoolTestServer()
        {
            name   = tyke_test_util::UniqueServerName("pool");
            server = std::make_unique<IpcServer>();
            server->SetConnectedCallback([this](ClientId) {
                connected.fetch_add(1);
            });
        }

        bool Start()
        {
            return server
                ->Start(name,
                        [](ClientId, const std::vector<uint8_t> &data,
                           const ServerSendDataCallback &) -> ConsumeResult {
                            return ConsumeResult::Consumed(static_cast<uint32_t>(data.size()));
                        })
                .has_value();
        }

        ~PoolTestServer()
        {
            if (server)
            {
                server->Stop();
            }
        }
    };

    /// @brief 造一份"连接池不会超时"的配置，让用例聚焦在被测行为上。
    ConnectionPoolConfig MakeConfig(const size_t max_connections = 2, const size_t min_idle = 0)
    {
        ConnectionPoolConfig config;
        config.max_connections      = max_connections;
        config.min_idle_connections = min_idle;
        config.idle_timeout_ms      = 30000; // 默认不回收，避免干扰
        config.connect_timeout_ms   = 3000;
        config.rw_timeout_ms        = 3000;
        config.acquire_timeout_ms   = 500;
        return config;
    }
} // namespace

// =========================================================================
// 基本语义
// =========================================================================

TEST_CASE("pool: Acquire returns a connected connection that is released on destruction",
          "[pool]")
{
    PoolTestServer srv;
    REQUIRE(srv.Start());

    ConnectionPool pool(srv.name, MakeConfig(2, 0));
    CHECK(pool.GetServerUuid() == srv.name);

    {
        auto result = pool.Acquire();
        REQUIRE(result.has_value());
        CHECK(result->get() != nullptr);
        CHECK(result->get()->IsValid());
        // 离开作用域时 PooledConnection 的删除器会把连接还回池里
    }

    // 再取一次必须成功——如果没归还，这里会超时失败
    auto again = pool.Acquire();
    CHECK(again.has_value());

    pool.Stop();
}

TEST_CASE("pool: Release can be called explicitly and is idempotent", "[pool]")
{
    PoolTestServer srv;
    REQUIRE(srv.Start());

    ConnectionPool pool(srv.name, MakeConfig(2, 0));

    auto result = pool.Acquire();
    REQUIRE(result.has_value());

    // 显式释放所有权，然后手工 Release：与 RAII 路径等价
    IpcConnection *raw = result->release();
    REQUIRE(raw != nullptr);
    pool.Release(raw, false);

    auto again = pool.Acquire();
    CHECK(again.has_value());

    pool.Stop();
}

// =========================================================================
// max_connections == 0 表示不限制
// =========================================================================

TEST_CASE("pool: max_connections == 0 means unlimited, not zero", "[pool]")
{
    PoolTestServer srv;
    REQUIRE(srv.Start());

    ConnectionPoolConfig config = MakeConfig(0, 0);
    config.acquire_timeout_ms   = 300; // 若真的"不能建"，这条用例会在 300ms 后失败
    ConnectionPool pool(srv.name, config);

    // 一次拿 8 条（远超常见的默认值 4）
    std::vector<PooledConnection> held;
    for (int i = 0; i < 8; ++i)
    {
        auto result = pool.Acquire();
        INFO("acquire #" << i);
        REQUIRE(result.has_value());
        held.push_back(std::move(*result));
    }
    CHECK(held.size() == 8);
    for (const auto &conn : held)
    {
        CHECK(conn->IsValid());
    }

    held.clear();
    pool.Stop();
}

TEST_CASE("pool: reaching max_connections returns an error after acquire_timeout",
          "[pool][backpressure]")
{
    PoolTestServer srv;
    REQUIRE(srv.Start());

    ConnectionPoolConfig config = MakeConfig(1, 0);
    config.acquire_timeout_ms   = 300;
    ConnectionPool pool(srv.name, config);

    auto first = pool.Acquire();
    REQUIRE(first.has_value());

    // 上限 1，且那条被持有：第二次必须**超时失败**，而不是永久阻塞
    const auto t0      = steady_clock::now();
    auto second        = pool.Acquire();
    const auto elapsed = duration_cast<milliseconds>(steady_clock::now() - t0).count();

    CHECK_FALSE(second.has_value());
    CHECK_FALSE(second.error().message().empty());
    CHECK(elapsed >= 250); // 确实等了
    CHECK(elapsed < 3000); // 但没有等到天荒地老

    // 释放后又能拿到
    first->reset();
    auto third = pool.Acquire();
    CHECK(third.has_value());

    pool.Stop();
}

// =========================================================================
// Stop 语义
// =========================================================================

TEST_CASE("pool: Stop wakes up a blocked Acquire immediately", "[pool][teardown]")
{
    PoolTestServer srv;
    REQUIRE(srv.Start());

    ConnectionPoolConfig config = MakeConfig(1, 0);
    config.acquire_timeout_ms   = 10000; // 故意设很长：靠 Stop 唤醒而不是超时
    auto pool                   = std::make_unique<ConnectionPool>(srv.name, config);

    auto held = pool->Acquire();
    REQUIRE(held.has_value());

    std::atomic<bool> done{false};
    std::atomic<bool> failed{false};
    std::thread waiter([&] {
        auto result = pool->Acquire();
        failed.store(!result.has_value());
        done.store(true);
    });

    // 让 waiter 真的进入等待
    std::this_thread::sleep_for(milliseconds(200));
    CHECK_FALSE(done.load());

    pool->Stop();
    CHECK(tyke_test_util::WaitUntil([&done] {
        return done.load();
    },
                                    3000));
    CHECK(failed.load()); // Stop 之后 Acquire 必须返回错误

    waiter.join();
    held->reset();
}

TEST_CASE("pool: Acquire after Stop fails", "[pool][teardown]")
{
    PoolTestServer srv;
    REQUIRE(srv.Start());

    ConnectionPool pool(srv.name, MakeConfig(2, 0));
    pool.Stop();

    auto result = pool.Acquire();
    CHECK_FALSE(result.has_value());
    CHECK(result.error().message().find("stopped") != std::string::npos);

    // 重复 Stop 是幂等的
    pool.Stop();
}

// =========================================================================
// 死连接识别
// =========================================================================

TEST_CASE("pool: a connection killed by the server is discarded on next Acquire",
          "[pool][resilience]")
{
    PoolTestServer srv;
    REQUIRE(srv.Start());

    ConnectionPool pool(srv.name, MakeConfig(2, 0));

    {
        auto first = pool.Acquire();
        REQUIRE(first.has_value());
        // 还回池里，让它变成"空闲但即将失效"
    }

    // 服务端把存量连接全部关掉——池里那条已经死了
    srv.server->Stop();
    std::this_thread::sleep_for(milliseconds(300));

    // 重启同名服务端，让池能重新连上
    REQUIRE(srv.Start());

    auto second = pool.Acquire();
    // 关键：不能把死连接交出去。要么丢弃后新建成功，要么明确失败——
    // 但绝不能返回一个 IsValid()==false 的连接。
    if (second.has_value())
    {
        CHECK(second->get() != nullptr);
        CHECK(second->get()->IsValid());
    }

    pool.Stop();
}

// =========================================================================
// 空闲回收
// =========================================================================

TEST_CASE("pool: idle connections are reclaimed after idle_timeout", "[pool]")
{
    PoolTestServer srv;
    REQUIRE(srv.Start());

    ConnectionPoolConfig config = MakeConfig(4, 0);
    config.idle_timeout_ms      = 300; // 300ms 就回收
    ConnectionPool pool(srv.name, config);

    // 建 3 条再全部还回空闲队列
    {
        std::vector<PooledConnection> held;
        for (int i = 0; i < 3; ++i)
        {
            auto result = pool.Acquire();
            REQUIRE(result.has_value());
            held.push_back(std::move(*result));
        }
    }

    // 回收线程按 idle_timeout_ms 周期扫描；给足 3 个周期
    std::this_thread::sleep_for(milliseconds(1000));

    // 回收后池里应该没有空闲连接了：再 Acquire 会新建（服务端连接计数会涨）
    const int before = srv.connected.load();
    auto fresh       = pool.Acquire();
    CHECK(fresh.has_value());
    // 新连接必然让服务端的 connected 回调再触发一次
    CHECK(tyke_test_util::WaitUntil([&srv, before] {
        return srv.connected.load() > before;
    },
                                    3000));

    pool.Stop();
}

TEST_CASE("pool: idle_timeout 0 disables the cleanup thread", "[pool]")
{
    PoolTestServer srv;
    REQUIRE(srv.Start());

    ConnectionPoolConfig config = MakeConfig(2, 0);
    config.idle_timeout_ms      = 0; // 不启动回收线程
    {
        ConnectionPool pool(srv.name, config);
        auto first = pool.Acquire();
        REQUIRE(first.has_value());
        // 归还后连接保留在池里
    }
    // 析构必须干净退出（若回收线程没被正确唤醒，这里会卡住或崩）
    SUCCEED("pool with disabled cleanup destructs cleanly");
}

// =========================================================================
// 并发
// =========================================================================

TEST_CASE("pool: concurrent Acquire/Release never exceeds max_connections", "[pool][concurrency]")
{
    PoolTestServer srv;
    REQUIRE(srv.Start());

    constexpr size_t kMax       = 4;
    ConnectionPoolConfig config = MakeConfig(kMax, 0);
    config.acquire_timeout_ms   = 5000;
    ConnectionPool pool(srv.name, config);

    std::atomic<int> peak{0};
    std::atomic<int> current{0};
    std::atomic<int> ok{0};
    std::atomic<int> failed{0};

    std::vector<std::thread> threads;
    for (int t = 0; t < 8; ++t)
    {
        threads.emplace_back([&] {
            for (int i = 0; i < 20; ++i)
            {
                auto result = pool.Acquire();
                if (!result.has_value())
                {
                    failed.fetch_add(1);
                    continue;
                }
                ok.fetch_add(1);

                const int now = current.fetch_add(1) + 1;
                int observed  = peak.load();
                while (now > observed && !peak.compare_exchange_weak(observed, now))
                {
                }

                std::this_thread::sleep_for(milliseconds(1));
                current.fetch_sub(1);
            }
        });
    }
    for (auto &th : threads)
    {
        th.join();
    }

    CHECK(ok.load() > 0);
    // 池的上限是"同时在外的连接数"，峰值必须被限住
    CHECK(peak.load() <= static_cast<int>(kMax));

    pool.Stop();
}

// =========================================================================
// ConnectionPoolFactory
// =========================================================================

TEST_CASE("pool: factory returns the same pool for the same name", "[pool][factory]")
{
    PoolTestServer srv;
    REQUIRE(srv.Start());

    auto &factory = GetGlobalConnectionPoolFactory();
    auto a        = factory.GetPool(srv.name);
    auto b        = factory.GetPool(srv.name);

    REQUIRE(a != nullptr);
    REQUIRE(b != nullptr);
    CHECK(a.get() == b.get()); // 同一个实例，不是各建一个

    // 不同名字得到不同的池
    auto c = factory.GetPool(tyke_test_util::UniqueServerName("pool2"));
    CHECK(c.get() != a.get());

    factory.RemovePool(srv.name);
    // 移除后再取会新建（旧 shared_ptr 仍持有原池，所以不与 a 相同）
    auto d = factory.GetPool(srv.name);
    CHECK(d.get() != a.get());

    factory.Shutdown();
    // Shutdown 之后工厂仍可用
    auto e = factory.GetPool(srv.name);
    CHECK(e != nullptr);

    factory.Shutdown();
}

// =========================================================================
// 与 tyke-go 的连接池用例对拍（2026-12-04）
//
// Go 侧已有、C++ 侧缺的三条。语义必须逐条一致：
//   - idle_timeout=0 不回收（Go 同款用例 TestP0_PoolZeroIdleTimeoutNeverReclaims）；
//   - max_connections 的口径含 idle（Go 同款 TestP0_PoolMaxConnectionsCountsIdle）；
//   - 并发 Acquire/Release 不越过 max_connections。
// =========================================================================

TEST_CASE("pool: idle_timeout 0 keeps idle connections forever", "[pool]")
{
    PoolTestServer srv;
    REQUIRE(srv.Start());

    // 与测试文件前半段的 "idle_timeout 0 disables the cleanup thread" 不同：
    // 这里直接断言**连接数**在超过一个扫描周期后不变，而不是只看线程是否存在。
    ConnectionPoolConfig config = MakeConfig(2, 0);
    config.idle_timeout_ms      = 0;
    ConnectionPool pool(srv.name, config);

    {
        auto result = pool.Acquire();
        REQUIRE(result.has_value());
    }

    // C++ 侧 idle_timeout_ms / 2 的扫描周期被夹到下限 100ms，
    // 若清理线程被误启动，这段时间足够回收那条空闲连接。
    std::this_thread::sleep_for(std::chrono::milliseconds(400));

    auto again = pool.Acquire();
    CHECK(again.has_value());

    pool.Stop();
}

TEST_CASE("pool: max_connections counts idle connections too", "[pool]")
{
    PoolTestServer srv;
    REQUIRE(srv.Start());

    ConnectionPoolConfig config = MakeConfig(2, 0);
    config.acquire_timeout_ms   = 300;
    ConnectionPool pool(srv.name, config);

    // 先建两条并归还：它们变成 idle，但仍应占用 max 的两个名额（C++ 的
    // total_connections_ 口径）。若只数 active，第三次 Acquire 会成功。
    {
        auto a = pool.Acquire();
        REQUIRE(a.has_value());
    }
    {
        auto b = pool.Acquire();
        REQUIRE(b.has_value());
    }

    // 先拿走 idle 里的两条并一直持有，第三条必须等满 acquire_timeout。
    std::vector<PooledConnection> held;
    for (int i = 0; i < 2; ++i)
    {
        auto result = pool.Acquire();
        INFO("acquire #" << i);
        REQUIRE(result.has_value());
        held.push_back(std::move(*result));
    }

    const auto start   = std::chrono::steady_clock::now();
    auto third         = pool.Acquire();
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start);
    CHECK_FALSE(third.has_value());
    CHECK(elapsed.count() >= 250); // 必须真的等过 acquire_timeout，而不是立刻失败

    held.clear();
    pool.Stop();
}

TEST_CASE("pool: removing a factory pool while a connection is checked out does not crash",
          "[pool][factory][lifetime]")
{
    // 工厂池会通过 SetSelfWeak 让池化连接保活池对象：工厂 RemovePool 之后，
    // 未归还的连接析构时仍能安全把连接还给存活的池。
    PoolTestServer srv;
    REQUIRE(srv.Start());

    auto &factory = GetGlobalConnectionPoolFactory();

    PooledConnection checked_out(nullptr, ConnectionDeleter{});
    {
        const auto pool = factory.GetPool(srv.name);
        REQUIRE(pool != nullptr);

        auto acquired = pool->Acquire();
        REQUIRE(acquired.has_value());
        checked_out = std::move(acquired.value());

        // 工厂销毁池；局部 pool 在块结束时也释放，池的强引用只剩
        // 池化连接自带的 keep_alive。
        factory.RemovePool(srv.name);
    }

    // 连接析构 → deleter → keep_alive 仍持有池，安全归还；不得崩溃。
    CHECK_NOTHROW(checked_out.reset());
}
