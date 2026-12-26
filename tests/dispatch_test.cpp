/**
 * @file batch1_regression_test.cpp
 */

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch.hpp>

#include "test_util.h"

#include "tyke/component/thread_pool.h"
#include "tyke/core/data_handler.h"
#include "tyke/core/data_proc.h"
#include "tyke/core/request.h"
#include "tyke/core/response.h"
#include <mutex>
#include <future>
#include "tyke/ipc/ipc_server.h"
#include "tyke/ipc/ipc_client.h"
#include "tyke/protocol/frame.h"
#include "tyke/protocol/frame_consumer.h"

// 内部头：派发器没有导出，测试需要直接构造单连接派发状态。
#include "tyke/ipc/ipc_dispatch_queue.h"
#include "tyke/ipc/ipc_budget.h"

using namespace tyke;
using namespace std::chrono;

namespace
{
    using tyke_test_util::WaitUntil;

    /// @brief 创建一个派发器实例（Push 依赖 enable_shared_from_this）。
    std::shared_ptr<PerConnectionDispatcher> MakeDispatcher()
    {
        return std::make_shared<PerConnectionDispatcher>();
    }

    /// @brief 所有消息一律"完整消费"的 handler。
    PerConnectionDispatcher::Handler ConsumeAll()
    {
        return [](const std::vector<uint8_t> &data) -> ConsumeResult {
            return ConsumeResult::Consumed(static_cast<uint32_t>(data.size()));
        };
    }

    /// @brief 所有消息都声明"数据不完整"。
    PerConnectionDispatcher::Handler ConsumeNothing()
    {
        return [](const std::vector<uint8_t> &) -> ConsumeResult {
            return ConsumeResult::Incomplete();
        };
    }

    /// @brief 立即执行任务的 scheduler。
    PerConnectionDispatcher::Scheduler RunInline()
    {
        return [](std::function<void()> task) {
            task();
            return true;
        };
    }

    /// @brief 取出并执行任务列表首项。
    ///
    /// 必须先移出再执行：drain 达到 quantum 时会通过 scheduler 向同一列表
    /// 追加后续任务，若直接调用 `tasks[0]()`，push_back 重分配会让正在执行
    /// 的 std::function 失效。
    void RunFirst(std::vector<std::function<void()>> &tasks)
    {
        REQUIRE(!tasks.empty());
        auto task = std::move(tasks.front());
        tasks.erase(tasks.begin());
        task();
    }

    /// @brief 构造任意消息类型的原始逻辑消息（用于未知类型负向测试）。
    std::vector<uint8_t> EncodeRawRequest(const MessageType msg_type, const std::string &msg_uuid)
    {
        auto request = Request::Acquire();
        request->SetMessageType(msg_type)
            .SetModule("m")
            .SetRoute("/unknown")
            .SetMsgUuid(msg_uuid)
            .SetContent(ContentType::kText, std::string("payload"));
        std::vector<uint8_t> encoded;
        REQUIRE(DataProc::EncodeRequest(*request, encoded).ok());
        return encoded;
    }

    std::vector<uint8_t> WrapTransportFrame(const uint8_t frame_type, const std::vector<uint8_t> &payload)
    {
        std::vector<uint8_t> frame;
        REQUIRE(frame::FrameParser::BuildFrameChecked(frame_type, payload, frame).ok());
        return frame;
    }

    std::vector<uint8_t> FragmentPayload(const std::vector<uint8_t> &message, const uint32_t offset,
                                         const uint32_t chunk_size)
    {
        std::vector<uint8_t> payload;
        frame::FrameParser::EncodeLe32(static_cast<uint32_t>(message.size()), payload);
        frame::FrameParser::EncodeLe32(offset, payload);
        payload.insert(payload.end(), message.begin() + offset, message.begin() + offset + chunk_size);
        return payload;
    }

    struct FrameDispatch final : IMessageDispatch
    {
        int messages = 0;
        int sends    = 0;

        bool OnMessage(ClientId, std::vector<uint8_t> &&message) override
        {
            ++messages;
            const auto result = data_handler::DataCallback(
                1, message, [this](ClientId, const std::vector<uint8_t> &) {
                    ++sends;
                    return true;
                });
            return result.state == ConsumeState::kConsumed;
        }

        bool OnBatch(ClientId, std::vector<uint8_t> &&batch_payload) override
        {
            std::vector<std::vector<uint8_t>> parts;
            if (!frame::FrameParser::ParseBatchPayload(batch_payload, parts))
            {
                return false;
            }
            for (auto &part : parts)
            {
                if (!OnMessage(1, std::move(part)))
                {
                    return false;
                }
            }
            return true;
        }
    };
} // namespace

// =========================================================================
// ThreadPool 锁序
// =========================================================================

TEST_CASE("thread_pool: concurrent Enqueue-at-capacity and GetMetrics do not deadlock",
          "[component][thread_pool]")
{
    ThreadPool pool;
    ThreadPoolConfig config;
    config.initial_workers        = 2;
    config.initial_queue_capacity = 8;
    config.enable_auto_scale      = false;
    config.enable_metrics         = true;
    config.drain_timeout          = seconds(1);
    pool.InitWithConfig(config);

    // 占住两个 worker，让队列快速填满。
    std::atomic<bool> release{false};
    for (int i = 0; i < 2; ++i)
    {
        const auto queued = pool.Enqueue([&release] {
            while (!release.load())
                std::this_thread::sleep_for(microseconds(100));
        });
        REQUIRE(queued.has_value());
    }

    const auto deadline = steady_clock::now() + seconds(1);
    std::atomic<int> done{0};
    constexpr int kThreads = 8;
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t)
    {
        threads.emplace_back(
            [&pool, &done, deadline] {
                while (steady_clock::now() < deadline)
                {
                    for (int i = 0; i < 50; ++i)
                    {
                        (void) pool.Enqueue([] {
                        });
                    }
                    (void) pool.GetMetrics();
                    (void) pool.EnqueueWithTimeout(milliseconds(0), [] {
                    });
                }
                done.fetch_add(1);
            });
    }

    const bool finished = WaitUntil([&done, kThreads] {
        return done.load() == kThreads;
    },
                                    3000);
    release.store(true);
    for (auto &th : threads)
    {
        th.join();
    }

    CHECK(finished);
    (void) pool.Stop(false);
}

// =========================================================================
// 协议版本不匹配端到端
// =========================================================================

TEST_CASE("data_handler: future-version request gets a correlated kVersionMismatch reply",
          "[core][version]")
{
    // 构造一条合法请求，把 reserved[0]（协议版本）改成 99，模拟"更新版本的
    // 对端"。服务端必须回一条 kVersionMismatch(10)、携带原 msg_uuid，并丢弃
    // 整帧（返回 0），而不是静默失步或等待更多数据。
    Request request;
    request.SetModule("m").SetRoute("/r").SetMsgUuid("version-mismatch-uuid");
    request.SetContent(ContentType::kBinary, std::vector<uint8_t>{'x'});

    std::vector<uint8_t> payload;
    DataProc::EncodeRequest(request, payload);
    REQUIRE(payload.size() > 9);
    // 偏移 8 = reserved[0]，见 PROTOCOL.md 头部布局；偏移 4 = msg_type。
    // EncodeRequest 不固定消息类型，这里显式写 kRequest(1)。
    const auto write_le32 = [&payload](const size_t offset, const uint32_t value) {
        payload[offset]     = static_cast<uint8_t>(value & 0xFF);
        payload[offset + 1] = static_cast<uint8_t>((value >> 8) & 0xFF);
        payload[offset + 2] = static_cast<uint8_t>((value >> 16) & 0xFF);
        payload[offset + 3] = static_cast<uint8_t>((value >> 24) & 0xFF);
    };
    write_le32(4, static_cast<uint32_t>(MessageType::kRequest));
    payload[8] = 99;

    struct Reply
    {
        bool called     = false;
        ClientId client = 0;
        std::vector<uint8_t> bytes;
    } reply;

    SendDataHandler send = [&reply](ClientId id, const std::vector<uint8_t> &bytes) {
        reply.called = true;
        reply.client = id;
        reply.bytes  = bytes;
        return true;
    };

    const auto used = data_handler::DataCallback(static_cast<ClientId>(7), payload, send);
    REQUIRE(used.state == ConsumeState::kDiscard); // 版本不兼容的帧整段丢弃

    REQUIRE(reply.called);
    CHECK(reply.client == 7);

    Response decoded;
    const auto decoded_result = DataProc::DecodeResponse(reply.bytes, decoded);
    REQUIRE(decoded_result.ok());
    CHECK(decoded_result.consumed == reply.bytes.size());
    CHECK(decoded.GetMessageType() == MessageType::kResponse);
    CHECK(decoded.GetMsgUuid() == "version-mismatch-uuid");
    StatusCode status = StatusCode::kSuccess;
    std::string reason;
    decoded.GetResult(status, reason);
    CHECK(status == StatusCode::kVersionMismatch);
}


TEST_CASE("ipc_dispatch_queue: async drain keeps the dispatcher alive", "[ipc]")
{
    // Push 返回后外部引用立即释放，而排空任务稍后才执行。
    // 任务若捕获裸 this，回调访问计数器就是 UAF；keep_alive 保证对象活到任务结束。
    constexpr int kRounds = 2000;
    for (int round = 0; round < kRounds; ++round)
    {
        auto dispatcher                             = MakeDispatcher();
        std::weak_ptr<PerConnectionDispatcher> weak = dispatcher;

        int executed = 0;
        auto handler = [&executed](const std::vector<uint8_t> &) -> ConsumeResult {
            ++executed;
            return ConsumeResult::Incomplete(); // 触发串行分支的残留账本路径，访问 this
        };

        // 延迟 scheduler：先暂存任务，等外部引用释放后再执行。
        std::function<void()> deferred;
        PerConnectionDispatcher::Scheduler scheduler = [&deferred](std::function<void()> task) {
            deferred = std::move(task);
            return true;
        };

        REQUIRE(dispatcher->PushBudgeted(std::vector<uint8_t>{1, 2, 3}, handler, scheduler, 0, 0, false, nullptr, nullptr, true));
        dispatcher.reset();
        // 唯一的外部 shared_ptr 已释放；任务持有的 keep_alive 是最后一个引用。
        CHECK_FALSE(weak.expired());
        REQUIRE(static_cast<bool>(deferred));
        deferred();
        CHECK(executed == 1);
        deferred = nullptr;
        CHECK(weak.expired()); // 任务结束后对象才析构
    }
}

// =========================================================================
// unconsumed_ 计入字节上限
// =========================================================================

TEST_CASE("ipc_dispatch_queue: unconsumed bytes count against the byte cap", "[ipc]")
{
    // 第一条 10 字节 → 回调返回 Incomplete → 全部进入 unconsumed_。
    auto dispatcher = MakeDispatcher();
    REQUIRE(dispatcher->PushBudgeted(std::vector<uint8_t>(10, 0xAA), ConsumeNothing(), RunInline(), 0, 1000, false, nullptr, nullptr, true));
    CHECK(dispatcher->PendingBytes() == 10);
    CHECK(dispatcher->PendingCount() == 0);

    // 再推 991 字节：10 + 991 > 1000，必须拒绝。
    CHECK_FALSE(dispatcher->PushBudgeted(std::vector<uint8_t>(991, 0xBB), ConsumeAll(), RunInline(), 0, 1000, false, nullptr, nullptr, true));

    // 恰好 990：10 + 990 == 1000，接受；handler 完整消费并清账。
    REQUIRE(dispatcher->PushBudgeted(std::vector<uint8_t>(990, 0xCC), ConsumeAll(), RunInline(), 0, 1000, false, nullptr, nullptr, true));
    CHECK(dispatcher->PendingBytes() == 0);

    // 连续 Incomplete 被上限截断后必须继续拒绝，而不是无限增长。
    auto dispatcher2 = MakeDispatcher();
    int accepted     = 0;
    for (int i = 0; i < 100; ++i)
    {
        if (dispatcher2->PushBudgeted(std::vector<uint8_t>(128, 0x01), ConsumeNothing(), RunInline(), 0, 1000, false, nullptr, nullptr, true))
        {
            ++accepted;
        }
    }
    CHECK(accepted <= 1000 / 128);
    CHECK(dispatcher2->PendingBytes() <= 1000);

    // 部分消费：残留同样计入。
    auto dispatcher3 = MakeDispatcher();
    auto partial     = [](const std::vector<uint8_t> &data) -> ConsumeResult {
        return ConsumeResult::Consumed(static_cast<uint32_t>(data.size() - 5));
    };
    REQUIRE(dispatcher3->PushBudgeted(std::vector<uint8_t>(100, 0x02), partial, RunInline(), 0, 1000, false,
                                      nullptr, nullptr, true));
    CHECK(dispatcher3->PendingBytes() == 5);

    // consumed > size 的非法返回值按"整段丢弃"，不得写进 unconsumed_。
    auto dispatcher4 = MakeDispatcher();
    auto bogus       = [](const std::vector<uint8_t> &data) -> ConsumeResult {
        return ConsumeResult::Consumed(static_cast<uint32_t>(data.size() + 1));
    };
    REQUIRE(dispatcher4->PushBudgeted(std::vector<uint8_t>(50, 0x03), bogus, RunInline(), 0, 1000, false,
                                      nullptr, nullptr, true));
    CHECK(dispatcher4->PendingBytes() == 0);
}

// =========================================================================
// metrics 门控 + Submit/SubmitCb
// =========================================================================

TEST_CASE("thread_pool: enable_metrics=false records nothing but keeps queue size accurate",
          "[component][thread_pool]")
{
    ThreadPool pool;
    ThreadPoolConfig config;
    config.initial_workers   = 2;
    config.enable_metrics    = false;
    config.enable_auto_scale = false;
    pool.InitWithConfig(config);

    std::atomic<int> ran{0};
    for (int i = 0; i < 50; ++i)
    {
        REQUIRE(pool.Submit([&ran] {
            ran.fetch_add(1);
        }));
    }
    REQUIRE(WaitUntil([&ran] {
        return ran.load() == 50;
    },
                      5000));

    const auto metrics = pool.GetMetrics();
    CHECK(metrics.total_tasks_submitted == 0);
    CHECK(metrics.total_tasks_completed == 0);
    CHECK(metrics.current_queue_size == 0);
    CHECK(pool.WorkerCount() == 2);

    CHECK(pool.Stop(true));
}

TEST_CASE("thread_pool: SubmitCb runs the callback and reports rejection", "[component][thread_pool]")
{
    ThreadPool pool;
    ThreadPoolConfig config;
    config.initial_workers   = 1;
    config.enable_auto_scale = false;
    pool.InitWithConfig(config);

    struct Counter
    {
        std::atomic<int> hits{0};
    } counter;
    CHECK(pool.SubmitCb([](void *ctx) {
        static_cast<Counter *>(ctx)->hits.fetch_add(1);
    },
                        &counter) == 0);
    REQUIRE(WaitUntil([&counter] {
        return counter.hits.load() == 1;
    },
                      5000));

    // 空回调必须被拒绝，而不是崩在 worker 线程里。
    CHECK(pool.SubmitCb(nullptr, nullptr) == -1);

    CHECK(pool.Stop(true));
    // 停止后与 Enqueue 一致：拒绝。
    CHECK(pool.SubmitCb([](void *) {
    },
                        nullptr) == -1);
    CHECK_FALSE(pool.Submit([] {
    }));
}

// =========================================================================
// 回滚按序号精确删除
// =========================================================================

TEST_CASE("ipc_dispatch_queue: failed schedule removes only its own message", "[ipc]")
{
    // 1) 直接失败：队列里只有自己那条，回滚后清空，且能重新入队。
    auto dispatcher = MakeDispatcher();
    CHECK_FALSE(dispatcher->PushBudgeted(std::vector<uint8_t>{'X'}, ConsumeAll(), [](std::function<void()>) {
        return false;
    },
                                 0, 0, false, nullptr, nullptr, true));
    CHECK(dispatcher->PendingCount() == 0);
    CHECK(dispatcher->PendingBytes() == 0);

    int ran      = 0;
    auto handler = [&ran](const std::vector<uint8_t> &data) -> ConsumeResult {
        ++ran;
        return ConsumeResult::Consumed(static_cast<uint32_t>(data.size()));
    };
    REQUIRE(dispatcher->PushBudgeted(std::vector<uint8_t>{'Y'}, handler, RunInline(), 0, 0, false, nullptr, nullptr, true));
    CHECK(ran == 1);

    // 2) 并发追加：leader 的 schedule 尚未返回时，另一个 Push 看到 draining_=true
    //    并把 Z 追加在 X 之后；随后 schedule 返回 false，只能删 X、Z 必须保留。
    auto dispatcher2                               = MakeDispatcher();
    bool pushed_z                                  = false;
    PerConnectionDispatcher::Scheduler nested_fail = [&](std::function<void()>) {
        if (!pushed_z)
        {
            pushed_z      = true;
            const bool ok = dispatcher2->PushBudgeted(std::vector<uint8_t>{'Z'}, ConsumeAll(), [](std::function<void()>) {
                return false;
            },
                                              0, 0, false, nullptr, nullptr, true);
            CHECK(ok);
        }
        return false;
    };
    CHECK_FALSE(dispatcher2->PushBudgeted(std::vector<uint8_t>{'X'}, ConsumeAll(), nested_fail, 0, 0, false, nullptr, nullptr, true));
    CHECK(dispatcher2->PendingCount() == 1); // 只剩 Z
    CHECK(dispatcher2->PendingBytes() == 1);

    // 下一次 Push 成为新 leader，把 Z 一起排空。
    int z_ran     = 0;
    auto handler2 = [&z_ran](const std::vector<uint8_t> &data) -> ConsumeResult {
        z_ran += static_cast<int>(data.size());
        return ConsumeResult::Consumed(static_cast<uint32_t>(data.size()));
    };
    REQUIRE(dispatcher2->PushBudgeted(std::vector<uint8_t>{'W'}, handler2, RunInline(), 0, 0, false, nullptr, nullptr, true));
    CHECK(z_ran == 2); // Z 与 W 各 1 字节
    CHECK(dispatcher2->PendingCount() == 0);
}

// =========================================================================
// 背压回复：队列超限时先回调上层（Core 层据此回 kOverloaded）
// =========================================================================

TEST_CASE("ipc_dispatch_queue: PushFrame rejects an over-limit batch as a whole",
          "[ipc][batch][backpressure]")
{
    auto dispatcher = MakeDispatcher();
    auto handler    = ConsumeAll();

    // 批量帧只按"整帧"判定一次上限：990 字节刚好通过，再入 991 字节则整帧拒绝。
    // 若拆成子消息逐条入队，前面几条会被接受、最后一条超限，对端收到半套消息。
    //
    // 注意必须用"不执行"的 scheduler：RunInline 会在 PushFrame 返回前就把
    // 队列排空（pending_bytes 归零），那样永远测不到超限。
    PerConnectionDispatcher::Scheduler defer_forever = [](std::function<void()>) {
        return true;
    };
    REQUIRE(dispatcher->PushBudgeted(std::vector<uint8_t>(990, 0xAB), handler, defer_forever,
                             /*max_pending=*/0, /*max_pending_bytes=*/1000, /*batch=*/true, nullptr, nullptr, true));
    CHECK(dispatcher->PendingBytes() == 990);
    CHECK_FALSE(dispatcher->PushBudgeted(std::vector<uint8_t>(991, 0xCD), handler, defer_forever,
                                 0, 1000, true, nullptr, nullptr, true));
}

TEST_CASE("ipc: server fires the overload callback when the per-connection queue is full",
          "[ipc][backpressure][overload]")
{
    const auto name = tyke_test_util::UniqueServerName("ovl");

    std::atomic<int> overload_calls{0};
    std::atomic<ClientId> overload_client{0};
    std::mutex overload_mu;
    std::vector<uint8_t> overload_msg;

    IpcServer server;
    server.SetOverloadCallback(
        [&](const ClientId cid, const std::vector<uint8_t> &raw) {
            overload_calls.fetch_add(1);
            overload_client.store(cid);
            std::lock_guard<std::mutex> lock(overload_mu);
            overload_msg = raw;
        });

    ServerOptions options;
    // 把派发队列压到 1 条，配一个阻塞回调，确保第二条一定超限。
    options.max_pending_per_client             = 1;
    options.max_pending_bytes_per_client       = 16 * 1024 * 1024;
    options.max_pending_write_bytes_per_client = 16 * 1024 * 1024;
    server.SetOptions(options);

    std::promise<void> release_promise;
    auto release_future = release_promise.get_future();
    std::atomic<bool> first_entered{false};

    REQUIRE(server
                .Start(name,
                       [&](ClientId, const std::vector<uint8_t> &,
                           const ServerSendDataCallback &) -> ConsumeResult {
                           if (!first_entered.exchange(true))
                           {
                               // 第一条阻塞住，让队列一直有 1 条未排空消息。
                               (void) release_future.wait();
                           }
                           return ConsumeResult::Discard();
                       })
                .has_value());

    // 统计处理器依赖全局线程池派发：前面的用例可能已经 Stop 过它，
    // 这里显式确保池处于运行状态（Init 幂等，已运行则空操作）。
    if (GetGlobalThreadPool().WorkerCount() == 0)
    {
        GetGlobalThreadPool().Init(2);
    }

    IpcConnection client;
    REQUIRE(client.Connect(name, 3000).has_value());

    const std::vector<uint8_t> payload(64, 0x5A);

    // 第一条进入回调并阻塞（排队中为 0、draining=true）。
    REQUIRE(client.Write(payload.data(), payload.size(), 3000).has_value());
    REQUIRE(tyke_test_util::WaitUntil([&] {
        return first_entered.load();
    },
                                      5000));

    // 第二条进入队列（queue_.size()==1）；第三条才撞上 max_pending=1。
    REQUIRE(client.Write(payload.data(), payload.size(), 3000).has_value());
    REQUIRE(client.Write(payload.data(), payload.size(), 3000).has_value());
    CHECK(tyke_test_util::WaitUntil([&] {
        return overload_calls.load() >= 1;
    },
                                    5000));

    {
        std::lock_guard<std::mutex> lock(overload_mu);
        CHECK(overload_msg.size() == payload.size());
        CHECK(overload_client.load() != 0);
    }

    release_promise.set_value();
    client.Close();
    server.Stop();
}

// =========================================================================
// 跨连接容量预算（服务端级 + 进程级）与派发队列的计费 / 归还 / 延迟唤醒
// =========================================================================

namespace
{
    /// @brief 恢复进程级预算上限，避免用例之间互相污染。
    struct ProcessBudgetGuard
    {
        size_t previous = 0;
        explicit ProcessBudgetGuard(const size_t limit) : previous(GetProcessBudgetSnapshot().limit)
        {
            SetProcessBudgetLimit(limit);
        }
        ~ProcessBudgetGuard() { SetProcessBudgetLimit(previous); }
        ProcessBudgetGuard(const ProcessBudgetGuard &)            = delete;
        ProcessBudgetGuard &operator=(const ProcessBudgetGuard &) = delete;
    };

    /// @brief 清掉待唤醒表里的失效/遗留条目，保证本用例登记的队列能从队首被唤醒。
    void FlushDeferred()
    {
        for (int i = 0; i < 64 && PerConnectionDispatcher::HasDeferred(); ++i)
        {
            PerConnectionDispatcher::WakeDeferred();
        }
    }
} // namespace

TEST_CASE("ipc_budget: BudgetCounter reserve/release/high-water/rejected semantics", "[ipc][budget]")
{
    BudgetCounter counter;
    CHECK(counter.limit() == 0);

    // limit == 0：不限制，直接累加；release 为饱和减法（不会回绕）。
    REQUIRE(counter.try_reserve(100));
    REQUIRE(counter.try_reserve(50));
    auto snap = counter.snapshot();
    CHECK(snap.used == 150);
    CHECK(snap.high_water == 150);
    CHECK(snap.rejected == 0);
    counter.release(200);
    CHECK(counter.snapshot().used == 0);
    counter.release(10);
    CHECK(counter.snapshot().used == 0);
    CHECK(counter.snapshot().high_water == 150);

    // 配置上限：逐字节填满，拒绝不改变 used，但 rejected 与 high_water 如实记录。
    counter.set_limit(1000);
    CHECK(counter.snapshot().limit == 1000);
    REQUIRE(counter.try_reserve(600));
    CHECK_FALSE(counter.try_reserve(500));
    snap = counter.snapshot();
    CHECK(snap.used == 600);
    CHECK(snap.rejected == 1);
    REQUIRE(counter.try_reserve(400));
    CHECK(counter.snapshot().used == 1000);
    CHECK(counter.snapshot().high_water == 1000);
    CHECK_FALSE(counter.try_reserve(1));
    CHECK(counter.snapshot().rejected == 2);

    // 归还后可以再次占用；单次请求超过上限即使 used=0 也拒绝。
    counter.release(600);
    CHECK(counter.snapshot().used == 400);
    CHECK_FALSE(counter.try_reserve(601));
    REQUIRE(counter.try_reserve(600));

    // 上限调小到低于当前 used：已有占用保留，后续占用被拒。
    counter.set_limit(100);
    CHECK(counter.snapshot().used == 1000);
    CHECK_FALSE(counter.try_reserve(1));
    counter.set_limit(0);
    REQUIRE(counter.try_reserve(1));
    CHECK(counter.snapshot().used == 1001);
}

TEST_CASE("ipc_dispatch_queue: PushBudgeted charges server and process budgets, drain releases",
          "[ipc][budget]")
{
    ProcessBudgetGuard process_guard(2000);
    BudgetCounter server_budget;
    server_budget.set_limit(1000);

    auto dispatcher = MakeDispatcher();
    int ran         = 0;
    auto handler    = [&ran](const std::vector<uint8_t> &data) -> ConsumeResult {
        ran += static_cast<int>(data.size());
        return ConsumeResult::Consumed(static_cast<uint32_t>(data.size()));
    };
    std::vector<std::function<void()>> tasks;
    PerConnectionDispatcher::Scheduler defer = [&tasks](std::function<void()> task) {
        tasks.push_back(std::move(task));
        return true;
    };

    REQUIRE(dispatcher->PushBudgeted(std::vector<uint8_t>(300, 1), handler, defer, 0, 0, false,
                                     &server_budget, &ProcessBudget(), false));
    CHECK(server_budget.snapshot().used == 300);
    CHECK(ProcessBudget().snapshot().used == 300);
    CHECK(dispatcher->ReservedBytes() == 300);
    CHECK(dispatcher->PendingCount() == 1);
    CHECK(dispatcher->PendingBytes() == 300);
    REQUIRE(tasks.size() == 1);

    // 已有 leader 在排空：第二条只入队，不再提交任务，继续按字节计费。
    REQUIRE(dispatcher->PushBudgeted(std::vector<uint8_t>(200, 2), handler, defer, 0, 0, false,
                                     &server_budget, &ProcessBudget(), false));
    CHECK(tasks.size() == 1);
    CHECK(server_budget.snapshot().used == 500);
    CHECK(ProcessBudget().snapshot().used == 500);
    CHECK(dispatcher->PendingCount() == 2);
    CHECK(dispatcher->PendingBytes() == 500);

    // 执行排空任务：两条交付后额度全部归还。
    RunFirst(tasks);
    CHECK(ran == 500);
    CHECK(dispatcher->PendingCount() == 0);
    CHECK(dispatcher->PendingBytes() == 0);
    CHECK(dispatcher->ReservedBytes() == 0);
    CHECK(server_budget.snapshot().used == 0);
    CHECK(ProcessBudget().snapshot().used == 0);
    CHECK(server_budget.snapshot().high_water == 500);

    // 逃生路径（exempt=true）不接跨连接预算，即使限额只有 100 也能放入 200 字节。
    server_budget.set_limit(100);
    REQUIRE(dispatcher->PushBudgeted(std::vector<uint8_t>(200, 3), handler, RunInline(), 0, 0, false,
                                     &server_budget, &ProcessBudget(), /*exempt=*/true));
    CHECK(server_budget.snapshot().used == 0);
    CHECK(server_budget.snapshot().rejected == 0);
}

TEST_CASE("ipc_dispatch_queue: PushBudgeted rolls back on rejection and scheduler failure",
          "[ipc][budget]")
{
    ProcessBudgetGuard process_guard(500);
    BudgetCounter server_budget;
    server_budget.set_limit(1000);

    auto dispatcher = MakeDispatcher();
    auto handler    = ConsumeAll();
    std::vector<std::function<void()>> tasks;
    PerConnectionDispatcher::Scheduler defer = [&tasks](std::function<void()> task) {
        tasks.push_back(std::move(task));
        return true;
    };

    // 第一条 400 字节：服务端 400 / 进程 400。
    REQUIRE(dispatcher->PushBudgeted(std::vector<uint8_t>(400, 1), handler, defer, 0, 0, false,
                                     &server_budget, &ProcessBudget(), false));
    CHECK(server_budget.snapshot().used == 400);
    CHECK(ProcessBudget().snapshot().used == 400);

    // 第二条 400 字节：服务端可容纳（800 <= 1000），进程拒绝（800 > 500）→
    // 服务端已占用的 400 必须回滚，条目不保留。
    CHECK_FALSE(dispatcher->PushBudgeted(std::vector<uint8_t>(400, 2), handler, defer, 0, 0, false,
                                         &server_budget, &ProcessBudget(), false));
    CHECK(server_budget.snapshot().used == 400);
    CHECK(server_budget.snapshot().rejected == 0);
    CHECK(ProcessBudget().snapshot().used == 400);
    CHECK(ProcessBudget().snapshot().rejected == 1);
    CHECK(dispatcher->PendingCount() == 1);
    CHECK(dispatcher->ReservedBytes() == 400);

    // 服务端级拒绝：调小上限后单条超限，计入服务端 rejected，进程计数器不动。
    server_budget.set_limit(300);
    const auto process_rejected = ProcessBudget().snapshot().rejected;
    CHECK_FALSE(dispatcher->PushBudgeted(std::vector<uint8_t>(301, 3), handler, defer, 0, 0, false,
                                         &server_budget, &ProcessBudget(), false));
    CHECK(server_budget.snapshot().rejected == 1);
    CHECK(ProcessBudget().snapshot().rejected == process_rejected);
    CHECK(dispatcher->PendingCount() == 1);

    // 排空第一条：额度归还。
    REQUIRE(tasks.size() == 1);
    RunFirst(tasks);
    CHECK(server_budget.snapshot().used == 0);
    CHECK(ProcessBudget().snapshot().used == 0);
    CHECK(dispatcher->ReservedBytes() == 0);

    // 调度器立即拒绝：回滚条目并归还已占用的两路额度，draining 复位（下一次仍能入队）。
    auto dispatcher2 = MakeDispatcher();
    BudgetCounter server2;
    const auto process_rejected_before_sched = ProcessBudget().snapshot().rejected;
    REQUIRE(dispatcher2->PushBudgeted(std::vector<uint8_t>(120, 4), handler, [](std::function<void()>) {
        return false;
    },
                                      0, 0, false, &server2, &ProcessBudget(), false) == false);
    CHECK(dispatcher2->PendingCount() == 0);
    CHECK(dispatcher2->PendingBytes() == 0);
    CHECK(dispatcher2->ReservedBytes() == 0);
    CHECK(server2.snapshot().used == 0);
    CHECK(server2.snapshot().rejected == 0);
    CHECK(ProcessBudget().snapshot().used == 0);
    CHECK(ProcessBudget().snapshot().rejected == process_rejected_before_sched);
    // draining 已复位：换一个可用调度器后同一派发器仍能入队。
    std::vector<std::function<void()>> tasks2;
    REQUIRE(dispatcher2->PushBudgeted(std::vector<uint8_t>(10, 5), handler,
                                       [&tasks2](std::function<void()> task) {
                                           tasks2.push_back(std::move(task));
                                           return true;
                                       },
                                       0, 0, false, &server2, &ProcessBudget(), false));
    REQUIRE(tasks2.size() == 1);
    RunFirst(tasks2);
    CHECK(server2.snapshot().used == 0);
    CHECK(ProcessBudget().snapshot().used == 0);
}

TEST_CASE("ipc_dispatch_queue: exempt skips cross-connection budget but keeps per-connection caps",
          "[ipc][budget]")
{
    ProcessBudgetGuard process_guard(100);
    // 进程级计数器是进程内累计值（前序用例的拒绝会保留），这里比较增量。
    const uint64_t process_rejected_before = ProcessBudget().snapshot().rejected;
    BudgetCounter server_budget;
    server_budget.set_limit(100);

    auto dispatcher = MakeDispatcher();
    int ran         = 0;
    auto handler    = [&ran](const std::vector<uint8_t> &data) -> ConsumeResult {
        ran += static_cast<int>(data.size());
        return ConsumeResult::Consumed(static_cast<uint32_t>(data.size()));
    };
    std::vector<std::function<void()>> tasks;
    PerConnectionDispatcher::Scheduler defer = [&tasks](std::function<void()> task) {
        tasks.push_back(std::move(task));
        return true;
    };

    // 豁免：跳过两路预算，但每连接条数上限（2 条）仍然生效。
    REQUIRE(dispatcher->PushBudgeted(std::vector<uint8_t>(80, 1), handler, defer, /*max_pending=*/2,
                                     /*max_pending_bytes=*/0, false, &server_budget, &ProcessBudget(),
                                     /*exempt=*/true));
    REQUIRE(dispatcher->PushBudgeted(std::vector<uint8_t>(80, 2), handler, defer, 2, 0, false, &server_budget,
                                     &ProcessBudget(), true));
    CHECK(server_budget.snapshot().used == 0);
    CHECK(ProcessBudget().snapshot().used == 0);
    CHECK(dispatcher->ReservedBytes() == 0);
    CHECK(dispatcher->PendingCount() == 2);
    CHECK_FALSE(dispatcher->PushBudgeted(std::vector<uint8_t>(80, 3), handler, defer, 2, 0, false,
                                         &server_budget, &ProcessBudget(), true));
    CHECK(dispatcher->PendingCount() == 2);

    RunFirst(tasks);
    CHECK(ran == 160);
    CHECK(dispatcher->PendingCount() == 0);
    CHECK(server_budget.snapshot().rejected == 0);
    CHECK(ProcessBudget().snapshot().rejected == process_rejected_before);
}

TEST_CASE("ipc_dispatch_queue: Close/Clear release budgets by the documented branch",
          "[ipc][budget]")
{
    ProcessBudgetGuard process_guard(10000);
    BudgetCounter server_budget;
    server_budget.set_limit(10000);

    // Close(false)：已完整收到的条目保留并由已有 drain 交付；新 Push 被拒。
    {
        auto dispatcher = MakeDispatcher();
        int ran         = 0;
        auto handler    = [&ran](const std::vector<uint8_t> &data) -> ConsumeResult {
            ran += static_cast<int>(data.size());
            return ConsumeResult::Consumed(static_cast<uint32_t>(data.size()));
        };
        std::vector<std::function<void()>> tasks;
        PerConnectionDispatcher::Scheduler defer = [&tasks](std::function<void()> task) {
            tasks.push_back(std::move(task));
            return true;
        };
        REQUIRE(dispatcher->PushBudgeted(std::vector<uint8_t>(100, 1), handler, defer, 0, 0, false,
                                         &server_budget, &ProcessBudget(), false));
        REQUIRE(dispatcher->PushBudgeted(std::vector<uint8_t>(50, 2), handler, defer, 0, 0, false,
                                         &server_budget, &ProcessBudget(), false));
        dispatcher->Close(/*drop_queued=*/false);
        CHECK_FALSE(dispatcher->PushBudgeted(std::vector<uint8_t>(1, 3), handler, defer, 0, 0, false,
                                             &server_budget, &ProcessBudget(), false));
        CHECK(dispatcher->PendingCount() == 2);
        CHECK(dispatcher->ReservedBytes() == 150);
        CHECK(server_budget.snapshot().used == 150);
        CHECK(ProcessBudget().snapshot().used == 150);
        REQUIRE(tasks.size() == 1);
        RunFirst(tasks);
        CHECK(ran == 150);
        CHECK(dispatcher->PendingCount() == 0);
        CHECK(dispatcher->ReservedBytes() == 0);
        CHECK(server_budget.snapshot().used == 0);
        CHECK(ProcessBudget().snapshot().used == 0);
    }

    // Close(true)：连同已入队条目一起丢弃并立即归还额度；残留 drain 任务执行时什么都不交付。
    {
        auto dispatcher = MakeDispatcher();
        int ran         = 0;
        auto handler    = [&ran](const std::vector<uint8_t> &data) -> ConsumeResult {
            ran += static_cast<int>(data.size());
            return ConsumeResult::Consumed(static_cast<uint32_t>(data.size()));
        };
        std::vector<std::function<void()>> tasks;
        PerConnectionDispatcher::Scheduler defer = [&tasks](std::function<void()> task) {
            tasks.push_back(std::move(task));
            return true;
        };
        REQUIRE(dispatcher->PushBudgeted(std::vector<uint8_t>(100, 1), handler, defer, 0, 0, false,
                                         &server_budget, &ProcessBudget(), false));
        REQUIRE(dispatcher->PushBudgeted(std::vector<uint8_t>(40, 2), handler, defer, 0, 0, false,
                                         &server_budget, &ProcessBudget(), false));
        dispatcher->Close(/*drop_queued=*/true);
        CHECK(dispatcher->PendingCount() == 0);
        CHECK(dispatcher->PendingBytes() == 0);
        CHECK(dispatcher->ReservedBytes() == 0);
        CHECK(server_budget.snapshot().used == 0);
        CHECK(ProcessBudget().snapshot().used == 0);
        REQUIRE(tasks.size() == 1);
        RunFirst(tasks);
        CHECK(ran == 0);
    }

    // Clear()：服务端停止路径，丢弃全部并归还；之后拒收新消息。
    {
        auto dispatcher = MakeDispatcher();
        auto handler    = ConsumeAll();
        PerConnectionDispatcher::Scheduler defer = [](std::function<void()>) {
            return true;
        };
        REQUIRE(dispatcher->PushBudgeted(std::vector<uint8_t>(100, 1), handler, defer, 0, 0, false,
                                         &server_budget, &ProcessBudget(), false));
        REQUIRE(dispatcher->PushBudgeted(std::vector<uint8_t>(40, 2), handler, defer, 0, 0, false,
                                         &server_budget, &ProcessBudget(), false));
        CHECK(server_budget.snapshot().used == 140);
        dispatcher->Clear();
        CHECK(dispatcher->PendingCount() == 0);
        CHECK(dispatcher->PendingBytes() == 0);
        CHECK(dispatcher->ReservedBytes() == 0);
        CHECK(server_budget.snapshot().used == 0);
        CHECK(ProcessBudget().snapshot().used == 0);
        CHECK_FALSE(dispatcher->PushBudgeted(std::vector<uint8_t>(10, 3), handler, defer, 0, 0, false,
                                             &server_budget, &ProcessBudget(), false));
    }

    // 未消费残留计入每连接字节上限；Close(false) 清掉残留并归还跨连接额度。
    {
        auto dispatcher = MakeDispatcher();
        REQUIRE(dispatcher->PushBudgeted(std::vector<uint8_t>(10, 1), ConsumeNothing(), RunInline(), 0, 1000, false,
                                         &server_budget, &ProcessBudget(), false));
        CHECK(dispatcher->PendingBytes() == 10);
        CHECK_FALSE(dispatcher->PushBudgeted(std::vector<uint8_t>(991, 2), ConsumeAll(), RunInline(), 0, 1000,
                                             false, &server_budget, &ProcessBudget(), false));
        dispatcher->Close(/*drop_queued=*/false);
        CHECK(dispatcher->PendingBytes() == 0);
        CHECK(server_budget.snapshot().used == 0);
        CHECK(ProcessBudget().snapshot().used == 0);
        CHECK_FALSE(dispatcher->PushBudgeted(std::vector<uint8_t>(1, 3), ConsumeAll(), RunInline(), 0, 1000,
                                             false, &server_budget, &ProcessBudget(), false));
    }
}

TEST_CASE("ipc_dispatch_queue: drain yields after quantum and re-submits remaining items",
          "[ipc][budget]")
{
    ProcessBudgetGuard process_guard(0);
    BudgetCounter server_budget;
    server_budget.set_limit(10000);

    auto dispatcher = MakeDispatcher();
    int delivered   = 0;
    auto handler    = [&delivered](const std::vector<uint8_t> &data) -> ConsumeResult {
        ++delivered;
        return ConsumeResult::Consumed(static_cast<uint32_t>(data.size()));
    };
    std::vector<std::function<void()>> tasks;
    PerConnectionDispatcher::Scheduler defer = [&tasks](std::function<void()> task) {
        tasks.push_back(std::move(task));
        return true;
    };

    // 20 条 10 字节：一次 drain 最多连续处理 16 条（kDrainQuantumMsgs），随后让出 worker。
    for (int i = 0; i < 20; ++i)
    {
        REQUIRE(dispatcher->PushBudgeted(std::vector<uint8_t>(10, 1), handler, defer, 0, 0, false,
                                         &server_budget, &ProcessBudget(), false));
    }
    CHECK(tasks.size() == 1);
    CHECK(server_budget.snapshot().used == 200);
    RunFirst(tasks);
    CHECK(delivered == static_cast<int>(PerConnectionDispatcher::kDrainQuantumMsgs));
    CHECK(tasks.size() == 1); // 剩余 4 条重新投递
    CHECK(dispatcher->PendingCount() == 4);
    CHECK(dispatcher->ReservedBytes() == 40);
    CHECK(server_budget.snapshot().used == 40);
    RunFirst(tasks);
    CHECK(delivered == 20);
    CHECK(dispatcher->PendingCount() == 0);
    CHECK(dispatcher->ReservedBytes() == 0);
    CHECK(server_budget.snapshot().used == 0);

    // 字节上限先到：4 条 100 KiB，处理 3 条后累计 300 KiB >= 256 KiB，让出 worker。
    auto dispatcher2 = MakeDispatcher();
    int delivered2   = 0;
    auto handler2    = [&delivered2](const std::vector<uint8_t> &data) -> ConsumeResult {
        ++delivered2;
        return ConsumeResult::Consumed(static_cast<uint32_t>(data.size()));
    };
    std::vector<std::function<void()>> tasks2;
    PerConnectionDispatcher::Scheduler defer2 = [&tasks2](std::function<void()> task) {
        tasks2.push_back(std::move(task));
        return true;
    };
    BudgetCounter server2;
    for (int i = 0; i < 4; ++i)
    {
        REQUIRE(dispatcher2->PushBudgeted(std::vector<uint8_t>(100 * 1024, 2), handler2, defer2, 0, 0, false,
                                          &server2, &ProcessBudget(), false));
    }
    RunFirst(tasks2);
    CHECK(delivered2 == 3);
    CHECK(tasks2.size() == 1);
    CHECK(dispatcher2->PendingCount() == 1);
    CHECK(server2.snapshot().used == 100 * 1024);
    RunFirst(tasks2);
    CHECK(delivered2 == 4);
    CHECK(server2.snapshot().used == 0);
}

TEST_CASE("ipc_dispatch_queue: rejected re-submit keeps reserved budget and WakeDeferred resumes",
          "[ipc][budget]")
{
    ProcessBudgetGuard process_guard(100 * 1024);
    BudgetCounter server_budget;
    server_budget.set_limit(100 * 1024);
    FlushDeferred();

    auto dispatcher = MakeDispatcher();
    int delivered   = 0;
    auto handler    = [&delivered](const std::vector<uint8_t> &data) -> ConsumeResult {
        ++delivered;
        return ConsumeResult::Consumed(static_cast<uint32_t>(data.size()));
    };

    // 第 1 次提交（初始入队）接受；第 2 次（达到 quantum 后重新投递）被拒绝；
    // 第 3 次（WakeDeferred 重新投递）接受。
    // 唤醒可能由其它线程触发（线程池在任务完成时调用 WakeDeferred），所以
    // 计数器与任务队列必须加锁访问。
    std::mutex mu;
    int submit_calls = 0;
    std::vector<std::function<void()>> tasks;
    PerConnectionDispatcher::Scheduler controlled = [&](std::function<void()> task) {
        std::lock_guard<std::mutex> lock(mu);
        ++submit_calls;
        if (submit_calls == 2)
        {
            return false;
        }
        tasks.push_back(std::move(task));
        return true;
    };
    auto take_all_tasks = [&]() {
        std::lock_guard<std::mutex> lock(mu);
        std::vector<std::function<void()>> moved;
        moved.swap(tasks);
        return moved;
    };
    auto submit_count = [&]() {
        std::lock_guard<std::mutex> lock(mu);
        return submit_calls;
    };
    auto task_count = [&]() {
        std::lock_guard<std::mutex> lock(mu);
        return tasks.size();
    };

    for (int i = 0; i < 20; ++i)
    {
        REQUIRE(dispatcher->PushBudgeted(std::vector<uint8_t>(10, 7), handler, controlled, 0, 0, false,
                                         &server_budget, &ProcessBudget(), false));
    }
    CHECK(submit_count() == 1);
    {
        auto pending = take_all_tasks();
        REQUIRE(pending.size() == 1);
        RunFirst(pending);
    }

    // 重新投递失败：已处理 16 条；剩余 4 条的条目、字节与两路额度都保留；
    // draining 已复位，队列登记到进程级待唤醒表。
    // 若全局线程池恰好有任务完成，可能在主线程检查前就唤醒了 deferred（计数变 3、任务已入 tasks），
    // 因此这里只断言“重新投递至少被尝试过一次”，其余状态仍由下两段检查。
    CHECK(submit_count() >= 2);
    CHECK(delivered == 16);
    CHECK(dispatcher->PendingCount() == 4);
    CHECK(dispatcher->PendingBytes() == 40);
    CHECK(dispatcher->ReservedBytes() == 40);
    CHECK(server_budget.snapshot().used == 40);
    CHECK(ProcessBudget().snapshot().used == 40);
    CHECK(PerConnectionDispatcher::HasDeferred());
    CHECK(task_count() == 0);

    // 由后台唤醒（线程池每完成一个任务调用）重新投递，无需新消息触发。
    for (int i = 0; i < 64 && task_count() == 0; ++i)
    {
        PerConnectionDispatcher::WakeDeferred();
    }
    CHECK(submit_count() == 3);
    {
        auto pending = take_all_tasks();
        REQUIRE(pending.size() == 1);
        RunFirst(pending);
    }
    CHECK(delivered == 20);
    CHECK(dispatcher->PendingCount() == 0);
    CHECK(dispatcher->ReservedBytes() == 0);
    CHECK(server_budget.snapshot().used == 0);
    CHECK(ProcessBudget().snapshot().used == 0);
    FlushDeferred();
    CHECK_FALSE(PerConnectionDispatcher::HasDeferred());
}

// =========================================================================
// 未知消息类型：稳定拒绝、无回包、不阻塞后续合法消息
// =========================================================================

TEST_CASE("data_handler: unknown message types are consumed without reply",
          "[core][unknown][protocol]")
{
    for (const uint32_t raw_type : {13u, 99u})
    {
        INFO("raw_type=" << raw_type);
        const auto message = EncodeRawRequest(static_cast<MessageType>(raw_type),
                                              "11111111-2222-4333-8444-555555555555");
        int sends = 0;
        const auto result = data_handler::DataCallback(
            1, message, [&sends](ClientId, const std::vector<uint8_t> &) {
                ++sends;
                return true;
            });
        CHECK(result.state == ConsumeState::kConsumed);
        CHECK(result.consumed == message.size());
        CHECK(sends == 0);
    }
}

TEST_CASE("data_handler: fragmented unknown message is rejected and following valid frame is processed",
          "[core][unknown][fragment]")
{
    const auto unknown = EncodeRawRequest(static_cast<MessageType>(99), "11111111-2222-4333-8444-555555555555");
    const size_t split = unknown.size() / 2;

    std::vector<uint8_t> wire;
    std::vector<uint8_t> first  = WrapTransportFrame(
        frame::kMsgDataFragment, FragmentPayload(unknown, 0, static_cast<uint32_t>(split)));
    std::vector<uint8_t> second = WrapTransportFrame(
        frame::kMsgDataFragment,
        FragmentPayload(unknown, static_cast<uint32_t>(split), static_cast<uint32_t>(unknown.size() - split)));
    wire.insert(wire.end(), first.begin(), first.end());
    wire.insert(wire.end(), second.begin(), second.end());

    const auto valid = EncodeRawRequest(MessageType::kRequest, "22222222-3333-4444-8555-666666666666");
    const auto data  = WrapTransportFrame(frame::kMsgData, valid);
    wire.insert(wire.end(), data.begin(), data.end());

    protocol::ServerFrameConsumer consumer;
    auto state = consumer.NewConnection();
    FrameDispatch dispatch;
    REQUIRE(consumer.ConsumeServer(*state, 1, wire, dispatch));
    CHECK(dispatch.messages == 2);
    CHECK(dispatch.sends == 1);
    CHECK(wire.empty());
}

TEST_CASE("data_handler: mixed batch dispatches unknown message and following valid request",
          "[core][unknown][batch]")
{
    auto dispatcher = MakeDispatcher();
    const auto unknown = EncodeRawRequest(static_cast<MessageType>(99), "11111111-2222-4333-8444-555555555555");
    const auto valid   = EncodeRawRequest(MessageType::kRequest, "22222222-3333-4444-8555-666666666666");
    std::vector<uint8_t> batch;
    REQUIRE(frame::FrameParser::BuildBatchPayload({unknown, valid}, batch));

    int handled = 0;
    int sends   = 0;
    auto handler = [&handled, &sends](const std::vector<uint8_t> &data) -> ConsumeResult {
        ++handled;
        return data_handler::DataCallback(1, data, [&sends](ClientId, const std::vector<uint8_t> &) {
            ++sends;
            return true;
        });
    };

    REQUIRE(dispatcher->PushBudgeted(batch, handler, RunInline(), 0, 0, /*batch=*/true, nullptr, nullptr, true));
    CHECK(handled == 2);
    CHECK(sends == 1);
    CHECK(dispatcher->PendingCount() == 0);
}
