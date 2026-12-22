/**
 * @file component_test.cpp
 *
 * 这三个组件是所有上层功能的地基（Request/Response 池化、回调派发、
 * 超时控制），它们的 bug 会以"偶发"的形式出现在离得很远的地方。因此
 * 这里既测正常路径，也测**边界与失败路径**：
 *   - 时间轮未 Init 时注册必须失败（而不是返回 0 假装成功）
 *   - 线程池拒绝任务时调用方必须能感知
 *   - 对象池容量上限必须真的生效
 */

#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch.hpp>

#include "test_util.h"

#include "tyke/component/object_pool.h"
#include "tyke/component/thread_pool.h"
#include "tyke/component/timing_wheel.h"

using namespace tyke;
using namespace std::chrono;

namespace
{
    /// @brief 一个可观测生命周期与重用的测试对象。
    struct Probe
    {
        static std::atomic<int> constructed;
        static std::atomic<int> destroyed;

        int value         = 0;
        bool reset_called = false;

        Probe() { constructed.fetch_add(1); }
        ~Probe() { destroyed.fetch_add(1); }

        void Reset()
        {
            value        = 0;
            reset_called = true;
        }
    };

    std::atomic<int> Probe::constructed{0};
    std::atomic<int> Probe::destroyed{0};

    /// @brief 把计数器归零（每个用例开头调用，避免互相污染）。
    void ResetProbeCounters()
    {
        Probe::constructed.store(0);
        Probe::destroyed.store(0);
    }
} // namespace

// =========================================================================
// ObjectPool
// =========================================================================

TEST_CASE("object_pool: acquire and release reuse the same object", "[component][pool]")
{
    ResetProbeCounters();

    {
        ObjectPool<Probe> pool{16};

        Probe *first = pool.Acquire();
        REQUIRE(first != nullptr);
        first->value = 42;
        pool.Release(first);

        // 归还后再取，必须是**同一个**对象（这就是池的意义）。
        Probe *second = pool.Acquire();
        CHECK(second == first);
        CHECK(second->value == 42); // 池不负责清零，由调用方 Reset

        pool.Release(second);
    }

    // 池析构时释放所有对象
    CHECK(Probe::destroyed.load() == Probe::constructed.load());
}

TEST_CASE("object_pool: max_capacity is an upper bound on retained objects", "[component][pool]")
{
    ResetProbeCounters();

    ObjectPool<Probe> pool{2};

    // 借出 5 个
    std::vector<Probe *> borrowed;
    for (int i = 0; i < 5; ++i)
    {
        borrowed.push_back(pool.Acquire());
    }
    CHECK(Probe::constructed.load() == 5);

    // 全部归还：池最多留 2 个，其余 3 个必须被销毁
    for (auto *p : borrowed)
    {
        pool.Release(p);
    }

    CHECK(Probe::constructed.load() == 5);
    CHECK(Probe::destroyed.load() == 3);

    // 再取 2 个应命中复用，不应新建
    auto *a = pool.Acquire();
    auto *b = pool.Acquire();
    CHECK(Probe::constructed.load() == 5);
    pool.Release(a);
    pool.Release(b);
}

TEST_CASE("object_pool: Clear destroys retained objects", "[component][pool]")
{
    ResetProbeCounters();

    ObjectPool<Probe> pool{8};
    auto *p = pool.Acquire();
    pool.Release(p);
    CHECK(Probe::destroyed.load() == 0);

    pool.Clear();
    CHECK(Probe::destroyed.load() == 1);
}

TEST_CASE("object_pool: releasing nullptr is a no-op", "[component][pool]")
{
    ResetProbeCounters();
    ObjectPool<Probe> pool{4};
    pool.Release(nullptr); // 不能崩
    CHECK(Probe::destroyed.load() == 0);
}

// =========================================================================
// ThreadPool
// =========================================================================

TEST_CASE("thread_pool: Init/Stop lifecycle", "[component][thread_pool]")
{
    ThreadPool pool;
    CHECK(pool.WorkerCount() == 0);

    pool.Init(4);
    CHECK(pool.WorkerCount() == 4);

    // 幂等：重复 Init 不应重复开线程（或至少不崩）
    pool.Init(4);
    CHECK(pool.WorkerCount() >= 4);

    CHECK(pool.Stop(true));
    CHECK(pool.WorkerCount() == 0);
}

TEST_CASE("thread_pool: enqueued tasks all run", "[component][thread_pool]")
{
    ThreadPool pool;
    pool.Init(4);

    const int kTasks = 500;
    std::atomic<int> ran{0};
    for (int i = 0; i < kTasks; ++i)
    {
        auto result = pool.Enqueue([&ran] {
            ran.fetch_add(1);
        });
        REQUIRE(result.has_value());
    }

    CHECK(tyke_test_util::WaitUntil([&ran, kTasks] {
        return ran.load() == kTasks;
    },
                                    10000));
    CHECK(pool.Stop(true));
}

TEST_CASE("thread_pool: Enqueue returns a usable future", "[component][thread_pool]")
{
    ThreadPool pool;
    pool.Init(2);

    auto result = pool.Enqueue([](int x) {
        return x * 2;
    },
                               21);
    REQUIRE(result.has_value());

    const int value = result->get();
    CHECK(value == 42);

    CHECK(pool.Stop(true));
}

TEST_CASE("thread_pool: single FIFO queue executes every task exactly once",
          "[component][thread_pool]")
{
    // 只有一条队列：所有任务按入队顺序执行，互不遗漏。
    // 固定单 worker，这样"入队顺序 == 执行顺序"可以被严格断言。
    ThreadPool pool;
    ThreadPoolConfig config;
    config.initial_workers   = 1;
    config.enable_auto_scale = false;
    pool.InitWithConfig(config);

    constexpr int kPerRound = 50;
    std::atomic<int> ran{0};
    std::mutex mu;
    std::vector<int> order;
    order.reserve(kPerRound * 3);

    for (int i = 0; i < kPerRound; ++i)
    {
        for (int r = 0; r < 3; ++r)
        {
            (void) pool.Enqueue(
                [&, i] {
                    ran.fetch_add(1);
                    std::lock_guard<std::mutex> lock(mu);
                    order.push_back(i);
                });
        }
    }

    CHECK(tyke_test_util::WaitUntil([&] {
        return ran.load() == kPerRound * 3;
    },
                                    10000));
    CHECK(pool.QueueSize() == 0);

    {
        std::lock_guard<std::mutex> lock(mu);
        REQUIRE(static_cast<int>(order.size()) == kPerRound * 3);
        for (int i = 0; i < kPerRound; ++i)
        {
            for (int r = 0; r < 3; ++r)
            {
                CHECK(order[static_cast<size_t>(i * 3 + r)] == i);
            }
        }
    }

    CHECK(pool.Stop(true));
}

TEST_CASE("thread_pool: Stop(false) does not hang on a busy queue", "[component][thread_pool]")
{
    ThreadPool pool;
    pool.Init(1);

    // 塞一堆慢任务，然后立刻 Stop(false)：必须快速返回，不能等它们跑完。
    std::atomic<bool> started{false};
    for (int i = 0; i < 200; ++i)
    {
        (void) pool.Enqueue([&started] {
            started.store(true);
            std::this_thread::sleep_for(milliseconds(5));
        });
    }

    const auto t0      = steady_clock::now();
    const bool drained = pool.Stop(false);
    const auto elapsed = duration_cast<milliseconds>(steady_clock::now() - t0).count();

    // 丢弃了任务就不该报告"已排空"
    CHECK_FALSE(drained);
    CHECK(elapsed < 3000); // 明显小于 200*5ms
}

TEST_CASE("thread_pool: Stop with explicit drain budget honors the budget",
          "[component][thread_pool]")
{
    ThreadPool pool;
    pool.Init(1);

    for (int i = 0; i < 100; ++i)
    {
        (void) pool.Enqueue([] {
            std::this_thread::sleep_for(milliseconds(20));
        });
    }

    const auto t0      = steady_clock::now();
    const bool drained = pool.Stop(true, milliseconds(100));
    const auto elapsed = duration_cast<milliseconds>(steady_clock::now() - t0).count();

    CHECK_FALSE(drained); // 100ms 排不空 2 秒的工作量
    CHECK(elapsed < 2000);
}

TEST_CASE("thread_pool: metrics are observable", "[component][thread_pool]")
{
    ThreadPool pool;
    ThreadPoolConfig config;
    config.initial_workers   = 2;
    config.enable_metrics    = true;
    config.enable_auto_scale = false;
    pool.InitWithConfig(config);
    CHECK(pool.WorkerCount() == 2);

    std::atomic<int> ran{0};
    for (int i = 0; i < 20; ++i)
    {
        (void) pool.Enqueue([&ran] {
            ran.fetch_add(1);
        });
    }
    CHECK(tyke_test_util::WaitUntil([&ran] {
        return ran.load() == 20;
    },
                                    5000));

    const auto metrics = pool.GetMetrics();
    CHECK(metrics.total_tasks_submitted >= 20);
    CHECK(metrics.total_tasks_completed >= 1);
    CHECK(metrics.current_queue_size >= 0);

    CHECK(pool.Stop(true));
}

// =========================================================================
// TimingWheel —— 未初始化时的失败路径
// =========================================================================

TEST_CASE("timing_wheel: registration fails before Init", "[component][timing_wheel]")
{
    // 独立实例（不碰全局单例），未 Init 时任何注册都必须失败。
    // 返回 kInvalidTimerId 而不是 0 号任务，是让调用方能判错的前提。
    TimingWheel wheel;
    CHECK_FALSE(wheel.IsInitialized());

    const auto id1 = wheel.AddTaskAt(steady_clock::now() + milliseconds(100), [] {
    });
    CHECK(id1 == TimingWheel::kInvalidTimerId);

    const auto id2 = wheel.AddTaskAt(steady_clock::now() + milliseconds(100), [] {
    });
    CHECK(id2 == TimingWheel::kInvalidTimerId);

    const auto id3 = wheel.AddRepeatedTask(100, 100, [] {
    });
    CHECK(id3 == TimingWheel::kInvalidTimerId);

    CHECK(wheel.GetActiveTaskCount() == 0);
}

// =========================================================================
// TimingWheel —— 正常路径
// =========================================================================

TEST_CASE("timing_wheel: one-shot task fires roughly on time", "[component][timing_wheel]")
{
    GetGlobalThreadPool().Init(4);

    auto &wheel = GetGlobalTimingWheel();
    if (!wheel.IsInitialized())
    {
        REQUIRE(wheel.Init(10, {64, 64, 64}));
    }

    std::atomic<int> fired{0};
    const auto t0 = steady_clock::now();

    const auto id = wheel.AddTaskAt(steady_clock::now() + milliseconds(100), [&fired] {
        fired.fetch_add(1);
    });
    REQUIRE(id != TimingWheel::kInvalidTimerId);

    CHECK(tyke_test_util::WaitUntil([&fired] {
        return fired.load() == 1;
    },
                                    3000));

    const auto elapsed = duration_cast<milliseconds>(steady_clock::now() - t0).count();
    CHECK(elapsed >= 90);  // 不能提前太多
    CHECK(elapsed < 1500); // 也不能明显迟到

    // 一次性任务执行后不再活跃
    CHECK_FALSE(wheel.IsTaskActive(id));
}

TEST_CASE("timing_wheel: a timer shorter than one tick still fires", "[component][timing_wheel]")
{
    // 槽位至少前进一格：短于一个 tick 的任务不应落进"刚刚被清空"的那一格，
    // 否则必须等一整圈才触发。
    TimingWheel wheel;
    REQUIRE(wheel.Init(10, {64, 32}));

    std::atomic<int> fired{0};
    const auto id = wheel.AddTaskAt(steady_clock::now() + milliseconds(1), [&fired] {
        fired.fetch_add(1);
    });
    REQUIRE(id != TimingWheel::kInvalidTimerId);

    CHECK(tyke_test_util::WaitUntil([&fired] {
        return fired.load() == 1;
    },
                                    1000));
    wheel.Stop();
}

TEST_CASE("timing_wheel: cancelled task never fires", "[component][timing_wheel]")
{
    GetGlobalThreadPool().Init(4);
    auto &wheel = GetGlobalTimingWheel();
    if (!wheel.IsInitialized())
    {
        REQUIRE(wheel.Init(10, {64, 64, 64}));
    }

    std::atomic<int> fired{0};
    const auto id = wheel.AddTaskAt(steady_clock::now() + milliseconds(300), [&fired] {
        fired.fetch_add(1);
    });
    REQUIRE(id != TimingWheel::kInvalidTimerId);
    CHECK(wheel.IsTaskActive(id));

    CHECK(wheel.CancelTask(id));
    CHECK_FALSE(wheel.IsTaskActive(id));

    // 等到远超原定时间，确认真的没跑
    std::this_thread::sleep_for(milliseconds(600));
    CHECK(fired.load() == 0);

    // 重复取消是空操作
    CHECK_FALSE(wheel.CancelTask(id));
}

TEST_CASE("timing_wheel: repeating task fires multiple times until cancelled",
          "[component][timing_wheel]")
{
    GetGlobalThreadPool().Init(4);
    auto &wheel = GetGlobalTimingWheel();
    if (!wheel.IsInitialized())
    {
        REQUIRE(wheel.Init(10, {64, 64, 64}));
    }

    std::atomic<int> fired{0};
    const auto id = wheel.AddRepeatedTask(50, 50, [&fired] {
        fired.fetch_add(1);
    });
    REQUIRE(id != TimingWheel::kInvalidTimerId);

    CHECK(tyke_test_util::WaitUntil([&fired] {
        return fired.load() >= 3;
    },
                                    5000));
    CHECK(wheel.CancelTask(id));

    const int snapshot = fired.load();
    std::this_thread::sleep_for(milliseconds(300));
    // 取消后不该再增长（允许取消瞬间已在执行的那一次）
    CHECK(fired.load() <= snapshot + 1);
}

TEST_CASE("timing_wheel: many concurrent registrations all fire", "[component][timing_wheel]")
{
    GetGlobalThreadPool().Init(4);
    auto &wheel = GetGlobalTimingWheel();
    if (!wheel.IsInitialized())
    {
        REQUIRE(wheel.Init(10, {64, 64, 64}));
    }

    const int kCount = 200;
    std::atomic<int> fired{0};
    std::vector<TimerId> ids;
    ids.reserve(kCount);

    for (int i = 0; i < kCount; ++i)
    {
        const auto id = wheel.AddTaskAt(steady_clock::now() + milliseconds(50 + (i % 100)), [&fired] {
            fired.fetch_add(1);
        });
        REQUIRE(id != TimingWheel::kInvalidTimerId);
        ids.push_back(id);
    }

    CHECK(tyke_test_util::WaitUntil([&fired, kCount] {
        return fired.load() == kCount;
    },
                                    15000));
    CHECK(fired.load() == kCount);

    // 全部执行完，活跃数应归零
    CHECK(tyke_test_util::WaitUntil([&wheel] {
        return wheel.GetActiveTaskCount() == 0;
    },
                                    5000));
}


TEST_CASE("timing_wheel: cancellation flags are atomic", "[component][timing_wheel]")
{
    TimerTask task;

    // 能调用 .load() 就证明是 std::atomic<bool> 而不是普通 bool。
    // 若有人改回 bool，这个文件直接编译不过 —— 这正是我们要的失败方式。
    CHECK(task.cancelled.load() == false);
    CHECK(task.is_repeating.load() == false);

    task.cancelled.store(true);
    CHECK(task.cancelled.load() == true);

    task.is_repeating.store(true);
    CHECK(task.is_repeating.load() == true);

    CHECK(sizeof(task.cancelled) >= 1);
}

TEST_CASE("thread_pool: scale-down actually retires idle workers", "[component][thread_pool][scale]")
{
    // 直接触发缩容路径：初始 4 个 worker、下限 1，冷却期设 0 让检查立即可做。
    // 负载为空时 CheckAndScale 必须发 retire 请求，worker 在 100ms 轮询窗口
    // 内看到请求后自行退出——这是 C++ 里唯一可移植的"缩容"实现方式。
    ThreadPool pool;
    ThreadPoolConfig config;
    config.initial_workers = 4;
    config.min_workers     = 1;
    config.max_workers     = 8;
    // 挂上自动检查线程但把间隔拉长，让本用例完全手动驱动 CheckAndScale，
    // 避免后台线程在断言之间插一脚。
    config.enable_auto_scale   = true;
    config.scale_interval      = milliseconds(60000);
    config.scale_down_step     = 2;
    config.scale_down_cooldown = milliseconds(0);
    pool.InitWithConfig(config);
    REQUIRE(pool.WorkerCount() == 4);

    // 空闲负载下触发一次缩容。
    pool.CheckAndScale();
    CHECK(tyke_test_util::WaitUntil([&] {
        return pool.WorkerCount() == 2;
    },
                                    3000));

    // 再次缩容到下限（1）后不再下降。
    pool.CheckAndScale();
    CHECK(tyke_test_util::WaitUntil([&] {
        return pool.WorkerCount() == 1;
    },
                                    3000));
    pool.CheckAndScale();
    std::this_thread::sleep_for(milliseconds(250));
    CHECK(pool.WorkerCount() == 1);

    // 缩容后池仍然可用：剩余 worker 必须照常执行任务。
    std::atomic<int> ran{0};
    for (int i = 0; i < 5; ++i)
    {
        CHECK(pool.Submit([&ran] {
            ran.fetch_add(1);
        }));
    }
    CHECK(tyke_test_util::WaitUntil([&ran] {
        return ran.load() == 5;
    },
                                    5000));

    // scale_down_count 必须如实记账。
    CHECK(pool.GetMetrics().scale_down_count == 2);

    CHECK(pool.Stop(true));
}
