/**
 * @file batch1_regression_test.cpp
 */

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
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

// 内部头：派发器没有导出，测试需要直接构造单连接派发状态。
#include "tyke/ipc/ipc_dispatch_queue.h"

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
    // 对端"。服务端必须回一条 kVersionMismatch(14)、携带原 msg_uuid，并丢弃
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

        REQUIRE(dispatcher->Push(std::vector<uint8_t>{1, 2, 3}, handler, scheduler, 0, 0, false));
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
    REQUIRE(dispatcher->Push(std::vector<uint8_t>(10, 0xAA), ConsumeNothing(), RunInline(), 0, 1000, false));
    CHECK(dispatcher->PendingBytes() == 10);
    CHECK(dispatcher->PendingCount() == 0);

    // 再推 991 字节：10 + 991 > 1000，必须拒绝。
    CHECK_FALSE(dispatcher->Push(std::vector<uint8_t>(991, 0xBB), ConsumeAll(), RunInline(), 0, 1000, false));

    // 恰好 990：10 + 990 == 1000，接受；handler 完整消费并清账。
    REQUIRE(dispatcher->Push(std::vector<uint8_t>(990, 0xCC), ConsumeAll(), RunInline(), 0, 1000, false));
    CHECK(dispatcher->PendingBytes() == 0);

    // 连续 Incomplete 被上限截断后必须继续拒绝，而不是无限增长。
    auto dispatcher2 = MakeDispatcher();
    int accepted     = 0;
    for (int i = 0; i < 100; ++i)
    {
        if (dispatcher2->Push(std::vector<uint8_t>(128, 0x01), ConsumeNothing(), RunInline(), 0, 1000, false))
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
    REQUIRE(dispatcher3->Push(std::vector<uint8_t>(100, 0x02), partial, RunInline(), 0, 1000, false));
    CHECK(dispatcher3->PendingBytes() == 5);

    // consumed > size 的非法返回值按"整段丢弃"，不得写进 unconsumed_。
    auto dispatcher4 = MakeDispatcher();
    auto bogus       = [](const std::vector<uint8_t> &data) -> ConsumeResult {
        return ConsumeResult::Consumed(static_cast<uint32_t>(data.size() + 1));
    };
    REQUIRE(dispatcher4->Push(std::vector<uint8_t>(50, 0x03), bogus, RunInline(), 0, 1000, false));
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
    CHECK_FALSE(dispatcher->Push(std::vector<uint8_t>{'X'}, ConsumeAll(), [](std::function<void()>) {
        return false;
    },
                                 0, 0, false));
    CHECK(dispatcher->PendingCount() == 0);
    CHECK(dispatcher->PendingBytes() == 0);

    int ran      = 0;
    auto handler = [&ran](const std::vector<uint8_t> &data) -> ConsumeResult {
        ++ran;
        return ConsumeResult::Consumed(static_cast<uint32_t>(data.size()));
    };
    REQUIRE(dispatcher->Push(std::vector<uint8_t>{'Y'}, handler, RunInline(), 0, 0, false));
    CHECK(ran == 1);

    // 2) 并发追加：leader 的 schedule 尚未返回时，另一个 Push 看到 draining_=true
    //    并把 Z 追加在 X 之后；随后 schedule 返回 false，只能删 X、Z 必须保留。
    auto dispatcher2                               = MakeDispatcher();
    bool pushed_z                                  = false;
    PerConnectionDispatcher::Scheduler nested_fail = [&](std::function<void()>) {
        if (!pushed_z)
        {
            pushed_z      = true;
            const bool ok = dispatcher2->Push(std::vector<uint8_t>{'Z'}, ConsumeAll(), [](std::function<void()>) {
                return false;
            },
                                              0, 0, false);
            CHECK(ok);
        }
        return false;
    };
    CHECK_FALSE(dispatcher2->Push(std::vector<uint8_t>{'X'}, ConsumeAll(), nested_fail, 0, 0, false));
    CHECK(dispatcher2->PendingCount() == 1); // 只剩 Z
    CHECK(dispatcher2->PendingBytes() == 1);

    // 下一次 Push 成为新 leader，把 Z 一起排空。
    int z_ran     = 0;
    auto handler2 = [&z_ran](const std::vector<uint8_t> &data) -> ConsumeResult {
        z_ran += static_cast<int>(data.size());
        return ConsumeResult::Consumed(static_cast<uint32_t>(data.size()));
    };
    REQUIRE(dispatcher2->Push(std::vector<uint8_t>{'W'}, handler2, RunInline(), 0, 0, false));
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
    REQUIRE(dispatcher->Push(std::vector<uint8_t>(990, 0xAB), handler, defer_forever,
                             /*max_pending=*/0, /*max_pending_bytes=*/1000, /*batch=*/true));
    CHECK(dispatcher->PendingBytes() == 990);
    CHECK_FALSE(dispatcher->Push(std::vector<uint8_t>(991, 0xCD), handler, defer_forever,
                                 0, 1000, true));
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
// 按 topic 注册事件处理器（与 Go 侧同构）
// =========================================================================

namespace
{
    /// @brief 清空全局与按 topic 的处理器，避免用例间互相影响。
    void ResetEventHandlers()
    {
        data_handler::SetGlobalEventHandler({});
        data_handler::UnsubscribeEventHandler("/demo/orders");
        data_handler::UnsubscribeEventHandler("other");
    }

    /// @brief 构造一条 kEvent 帧（topic + 文本内容）。
    std::vector<uint8_t> EncodeEvent(const std::string &topic, const std::string &body)
    {
        Response event;
        event.SetMessageType(MessageType::kEvent)
            .SetTopic(topic)
            .SetContent(ContentType::kText, body);
        std::vector<uint8_t> payload;
        DataProc::EncodeResponse(event, payload);
        return payload;
    }
} // namespace

TEST_CASE("data_handler: topic handler wins over the global handler", "[core][event]")
{
    ResetEventHandlers();
    struct Restore
    {
        ~Restore() { ResetEventHandlers(); }
    } restore;

    std::atomic<int> global_calls{0};
    std::atomic<int> topic_calls{0};
    data_handler::SetGlobalEventHandler([&](const std::string &, const std::vector<uint8_t> &) {
        global_calls.fetch_add(1);
    });
    data_handler::SubscribeEventHandler("/demo/orders",
                                        [&](const std::string &, const std::vector<uint8_t> &) {
                                            topic_calls.fetch_add(1);
                                        });

    const auto topic_handler = data_handler::EventHandlerFor("/demo/orders");
    REQUIRE(static_cast<bool>(topic_handler));
    topic_handler("/demo/orders", {});
    CHECK(topic_calls.load() == 1);
    CHECK(global_calls.load() == 0);

    // 未注册的 topic 回落到全局处理器。
    const auto fallback = data_handler::EventHandlerFor("other");
    REQUIRE(static_cast<bool>(fallback));
    fallback("other", {});
    CHECK(global_calls.load() == 1);
}

TEST_CASE("data_handler: topic handlers can be overwritten and removed", "[core][event]")
{
    ResetEventHandlers();
    struct Restore
    {
        ~Restore() { ResetEventHandlers(); }
    } restore;

    std::atomic<int> first{0};
    std::atomic<int> second{0};
    data_handler::SubscribeEventHandler("/demo/orders",
                                        [&](const std::string &, const std::vector<uint8_t> &) {
                                            first.fetch_add(1);
                                        });
    data_handler::SubscribeEventHandler("/demo/orders",
                                        [&](const std::string &, const std::vector<uint8_t> &) {
                                            second.fetch_add(1);
                                        });

    auto handler = data_handler::EventHandlerFor("/demo/orders");
    REQUIRE(static_cast<bool>(handler));
    handler("/demo/orders", {});
    CHECK(first.load() == 0);
    CHECK(second.load() == 1);

    // 空函数等价于注销。
    data_handler::SubscribeEventHandler("/demo/orders", {});
    CHECK_FALSE(static_cast<bool>(data_handler::EventHandlerFor("/demo/orders")));

    // 重复注销是空操作；空 topic 被忽略。
    data_handler::UnsubscribeEventHandler("/demo/orders");
    data_handler::SubscribeEventHandler("", [&](const std::string &, const std::vector<uint8_t> &) {
        first.fetch_add(1);
    });
    CHECK_FALSE(static_cast<bool>(data_handler::EventHandlerFor("")));
    CHECK(first.load() == 0);
}

TEST_CASE("data_handler: event frames route to the topic handler end-to-end", "[core][event]")
{
    ResetEventHandlers();
    struct Restore
    {
        ~Restore() { ResetEventHandlers(); }
    } restore;

    std::mutex mu;
    std::string got_topic;
    std::vector<uint8_t> got_content;
    std::atomic<int> global_hits{0};

    data_handler::SetGlobalEventHandler([&](const std::string &, const std::vector<uint8_t> &) {
        global_hits.fetch_add(1);
    });
    data_handler::SubscribeEventHandler("/demo/orders",
                                        [&](const std::string &topic, const std::vector<uint8_t> &content) {
                                            std::lock_guard<std::mutex> lock(mu);
                                            got_topic   = topic;
                                            got_content = content;
                                        });

    const auto payload = EncodeEvent("/demo/orders", "hello");
    const auto used    = data_handler::DataCallback(static_cast<ClientId>(1), payload,
                                                    [](ClientId, const std::vector<uint8_t> &) {
                                                     return true;
                                                 });
    REQUIRE(used.state == ConsumeState::kConsumed);
    CHECK(used.consumed == payload.size());

    {
        std::lock_guard<std::mutex> lock(mu);
        CHECK(got_topic == "/demo/orders");
        CHECK(std::string(got_content.begin(), got_content.end()) == "hello");
    }
    CHECK(global_hits.load() == 0);
}

TEST_CASE("data_handler: unregistered topic events fall back to the global handler", "[core][event]")
{
    ResetEventHandlers();
    struct Restore
    {
        ~Restore() { ResetEventHandlers(); }
    } restore;

    std::mutex mu;
    std::string got_topic;
    std::atomic<int> other_hits{0};

    data_handler::SetGlobalEventHandler(
        [&](const std::string &topic, const std::vector<uint8_t> &) {
            std::lock_guard<std::mutex> lock(mu);
            got_topic = topic;
        });
    data_handler::SubscribeEventHandler("other", [&](const std::string &, const std::vector<uint8_t> &) {
        other_hits.fetch_add(1);
    });

    const auto payload = EncodeEvent("/demo/orders", "hello");
    const auto used    = data_handler::DataCallback(static_cast<ClientId>(1), payload,
                                                    [](ClientId, const std::vector<uint8_t> &) {
                                                     return true;
                                                 });
    REQUIRE(used.state == ConsumeState::kConsumed);

    {
        std::lock_guard<std::mutex> lock(mu);
        CHECK(got_topic == "/demo/orders");
    }
    CHECK(other_hits.load() == 0);
}
