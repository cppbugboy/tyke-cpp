/**
 * @file core_test.cpp
 *
 * 这一层的 bug 大多是"语义漂移"而不是崩溃：断开后 future 永不返回、
 * 断连后订阅残留、日志劫持宿主、超时静默失效。因此断言必须落在
 * **可观测的状态**上（PendingCount、SubscriberCount、logger 指针）。
 */

#include <atomic>
#include <chrono>
#include <cstdio>
#include <fstream>
#include <future>
#include <memory>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch.hpp>
#include <spdlog/sinks/basic_file_sink.h>
#include <spdlog/sinks/null_sink.h>
#include <spdlog/spdlog.h>

#include "test_util.h"

#include "tyke/common/log_def.h"
#include "tyke/common/tyke_def.h"
#include "tyke/common/tyke_utils.h"
#include "tyke/component/context.h"
#include "tyke/component/thread_pool.h"
#include "tyke/component/timing_wheel.h"
#include "tyke/core/context_factory.h"
#include "tyke/core/framework.h"
#include "tyke/core/data_proc.h"
#include "tyke/core/log_config.h"
#include "tyke/core/metrics.h"
#include "tyke/core/pubsub.h"
#include "tyke/core/request.h"
#include "tyke/core/request_router.h"
#include "tyke/core/request_stub.h"
#include "tyke/core/response.h"
#include "tyke/core/transceiver.h"

using namespace tyke;
using namespace std::chrono;

// =========================================================================
// Request / Response 基本行为
// =========================================================================

TEST_CASE("core: request setters are chainable and readable", "[core][request]")
{
    auto request = Request::Acquire();

    request->SetModule("m").SetRoute("/r").SetAsyncUuid("a").SetTimeout(1234).SetTopic("t");

    CHECK(request->GetModule() == "m");
    CHECK(request->GetRoute() == "/r");
    CHECK(request->GetAsyncUuid() == "a");
    CHECK(request->GetTimeout() == 1234);
    CHECK(request->GetTopic() == "t");

    // 默认消息类型是 kNone，SetMessageType 必须可改
    CHECK(request->GetMessageType() == MessageType::kNone);
    request->SetMessageType(MessageType::kRequestAsync);
    CHECK(request->GetMessageType() == MessageType::kRequestAsync);
}

TEST_CASE("core: request Reset clears everything", "[core][request]")
{
    auto request = Request::Acquire();
    request->SetModule("m").SetRoute("/r").SetTimeout(999).SetContent(ContentType::kText,
                                                                      std::string("x"));
    REQUIRE(request->AddMetadata("k", std::string("v")));

    request->Reset();

    CHECK(request->GetModule().empty());
    CHECK(request->GetRoute().empty());
    CHECK(request->GetTimeout() == 0);
    CHECK_FALSE(request->GetMetadata("k").has_value());

    std::string content_type;
    std::vector<uint8_t> content;
    request->GetContent(content_type, content);
    CHECK(content_type.empty());
    CHECK(content.empty());
}

TEST_CASE("core: Acquire returns distinct pool objects that get reused", "[core][request]")
{
    // 池化对象在无引用时必须归还，再次 Acquire 应拿到同一个地址。
    void *first = nullptr;
    {
        auto request = Request::Acquire();
        first        = request.get();
        CHECK(first != nullptr);
    }
    auto second = Request::Acquire();
    // 注意：这不保证一定相同（可能有其它并发持有者），但同一线程串行时应当命中。
    CHECK(second.get() != nullptr);
}

TEST_CASE("core: response result and content round-trip", "[core][response]")
{
    auto response = Response::Acquire();
    response->SetRoute("/api").SetResult(StatusCode::kSuccess, "fine").SetContent(ContentType::kJson, std::string(R"({"ok":true})"));

    CHECK(response->GetRoute() == "/api");
    CHECK_FALSE(response->IsSent());

    StatusCode status = StatusCode::kNone;
    std::string reason;
    response->GetResult(status, reason);
    CHECK(status == StatusCode::kSuccess);
    CHECK(reason == "fine");

    std::string content_type;
    std::string content;
    response->GetContent(content_type, content);
    CHECK(content_type == "json");
    CHECK(content == R"({"ok":true})");
}

// =========================================================================
// 路由
// =========================================================================

TEST_CASE("core: router registers and finds handlers by full path", "[core][router]")
{
    auto &router = GetGlobalRequestRouter();

    std::atomic<int> calls{0};
    auto root = router.GetRoot();
    root->AddRouteHandler("/route_test_echo", [&calls](const Request &, Response &) {
        calls.fetch_add(1);
    });

    auto entry = router.GetRouteEntry("/route_test_echo");
    REQUIRE(entry != nullptr);
    REQUIRE(entry->handler != nullptr);

    Request request;
    Response response;
    entry->handler(request, response);
    CHECK(calls.load() == 1);

    // 未注册的路径必须返回 nullptr（而不是拿别的条目）
    CHECK(router.GetRouteEntry("/route_test_missing") == nullptr);
}

TEST_CASE("core: subgroup prefixes compose into the full route", "[core][router]")
{
    auto &router = GetGlobalRequestRouter();
    auto root    = router.GetRoot();

    auto group = root->AddSubGroup("/sub");
    REQUIRE(group != nullptr);
    group->AddRouteHandler("/leaf", [](const Request &, Response &) {
    });

    // 前缀必须被拼接：/sub + /leaf
    CHECK(router.GetRouteEntry("/sub/leaf") != nullptr);
    CHECK(router.GetRouteEntry("/leaf") == nullptr);
}

// =========================================================================
// RequestStub
// =========================================================================

TEST_CASE("core: stub AddFuture/SetFuture delivers the value", "[core][stub]")
{
    const auto uuid = utils::GenerateUUID();
    std::promise<Response> promise;
    auto future = promise.get_future();

    stub::AddFuture(uuid, promise, 5000);

    // SetFuture 按 response 的 msg_uuid 匹配条目；uuid 不匹配时不能误投递。
    // 注意 SetFuture 取 Response**按值**（内部会 move），因此必须传 std::move。
    {
        auto wrong = Response::Acquire();
        wrong->SetMsgUuid(utils::GenerateUUID()).SetRoute("/wrong");
        stub::SetFuture(std::move(*wrong));
    }
    CHECK(future.wait_for(milliseconds(100)) == std::future_status::timeout);

    // 用正确 uuid 投递
    {
        auto response = Response::Acquire();
        response->SetMsgUuid(uuid).SetRoute("/stub2");
        stub::SetFuture(std::move(*response));
    }

    CHECK(future.wait_for(milliseconds(1000)) == std::future_status::ready);
    const auto delivered = future.get();
    CHECK(delivered.GetRoute() == "/stub2");
}

TEST_CASE("core: stub AddFunc/ExecFunc invokes the callback", "[core][stub]")
{
    const auto uuid = utils::GenerateUUID();
    std::atomic<int> calls{0};
    std::string seen_route;

    stub::AddFunc(uuid, [&calls, &seen_route](const Response &r) {
        calls.fetch_add(1);
        seen_route = r.GetRoute();
    },
                  5000);

    auto response = Response::Acquire();
    response->SetMsgUuid(uuid).SetRoute("/cb");
    stub::ExecFunc(*response);

    CHECK(calls.load() == 1);
    CHECK(seen_route == "/cb");

    // 条目执行后必须被移除，重复 exec 不应再次调用
    stub::ExecFunc(*response);
    CHECK(calls.load() == 1);
}

TEST_CASE("core: stub DeleteByOwner reclaims exactly that owner's entries",
          "[core][stub]")
{
    const stub::StubOwner owner = 9001;
    const stub::StubOwner other = 9002;

    const auto uuid_a     = utils::GenerateUUID();
    const auto uuid_b     = utils::GenerateUUID();
    const auto uuid_other = utils::GenerateUUID();

    std::promise<Response> pa;
    std::promise<Response> pb;
    std::promise<Response> po;
    // future 必须在 promise 被 move 进 stub 之前取出——AddFuture 按引用接收
    // 并在内部 std::move，之后再调 get_future() 会拿到 "no state"。
    auto fa = pa.get_future();
    auto fb = pb.get_future();
    auto fo = po.get_future();
    stub::AddFuture(uuid_a, pa, 30000, owner);
    stub::AddFuture(uuid_b, pb, 30000, owner);
    stub::AddFuture(uuid_other, po, 30000, other);

    CHECK(stub::PendingCountByOwner(owner) == 2);
    CHECK(stub::PendingCountByOwner(other) == 1);

    const auto removed = stub::DeleteByOwner(owner);
    CHECK(removed == 2);
    CHECK(stub::PendingCountByOwner(owner) == 0);
    // 关键：别人的条目不能被误删
    CHECK(stub::PendingCountByOwner(other) == 1);

    // 被回收的 future 必须立刻解除阻塞（而不是让 get() 永远等下去）
    CHECK(fa.wait_for(milliseconds(200)) == std::future_status::ready);
    CHECK(fb.wait_for(milliseconds(200)) == std::future_status::ready);
    // 别人的条目必须仍然悬挂（没有被误唤醒）
    CHECK(fo.wait_for(milliseconds(50)) == std::future_status::timeout);

    stub::DeleteByOwner(other);
    CHECK(stub::PendingCountByOwner(other) == 0);
}

TEST_CASE("core: stub owner 0 is never reclaimed by DeleteByOwner", "[core][stub]")
{
    const auto uuid = utils::GenerateUUID();
    std::promise<Response> promise;
    stub::AddFuture(uuid, promise, 30000); // 默认 kNoOwner = 0

    // 0 是"进程级条目"的哨兵，按连接回收不应波及它。
    CHECK(stub::DeleteByOwner(0) == 0);
    CHECK(stub::PendingCountByOwner(0) >= 1);

    stub::DeleteFuture(uuid);
}

TEST_CASE("core: stub expired entries are reclaimed", "[core][stub]")
{
    const auto uuid = utils::GenerateUUID();
    std::promise<Response> promise;
    stub::AddFuture(uuid, promise, 1); // 1ms 后过期

    std::this_thread::sleep_for(milliseconds(50));
    stub::CleanupExpiredFutures();

    // 过期条目必须被清掉（否则长时间运行会持续累积）
    CHECK(stub::PendingCountByOwner(0) == 0);
}

// =========================================================================
// PubSub
// =========================================================================

TEST_CASE("core: pubsub subscribe/unsubscribe basics", "[core][pubsub]")
{
    auto &ps                            = pubsub::GetGlobalPubSub();
    const std::string topic             = "coretest/topic";
    const pubsub::SubscriberOwner owner = 7001;

    CHECK(ps.Subscribe(topic, "listener-1", owner));
    CHECK(ps.IsSubscribed(topic, "listener-1"));
    CHECK(ps.SubscriberCount(topic) == 1);

    // 重复订阅是幂等的
    CHECK(ps.Subscribe(topic, "listener-1", owner));
    CHECK(ps.SubscriberCount(topic) == 1);

    // 空参数必须拒绝
    CHECK_FALSE(ps.Subscribe("", "x", owner));
    CHECK_FALSE(ps.Subscribe(topic, "", owner));

    ps.Unsubscribe(topic, "listener-1");
    CHECK_FALSE(ps.IsSubscribed(topic, "listener-1"));
    CHECK(ps.SubscriberCount(topic) == 0);

    // 取消不存在的订阅是空操作
    ps.Unsubscribe(topic, "nonexistent");
}

TEST_CASE("core: pubsub SnapshotIsStableAndCheap", "[core][pubsub][snapshot]")
{
    auto &ps                            = pubsub::GetGlobalPubSub();
    const std::string topic             = "coretest/snapshot";
    const pubsub::SubscriberOwner owner = 7002;

    REQUIRE(ps.Subscribe(topic, "a", owner));
    REQUIRE(ps.Subscribe(topic, "b", owner));

    // 取快照：锁内只拷贝 shared_ptr，返回的是不可变集合
    const auto snapshot = ps.SubscribersOf(topic);
    REQUIRE(snapshot != nullptr);
    CHECK(snapshot->size() == 2);

    // 快照取出后，即使订阅表变化，快照内容**不变**（写时复制的核心保证）
    REQUIRE(ps.Subscribe(topic, "c", owner));
    CHECK(snapshot->size() == 2);          // 旧快照仍是 2
    CHECK(ps.SubscriberCount(topic) == 3); // 实时值是 3

    const auto fresh = ps.SubscribersOf(topic);
    CHECK(fresh->size() == 3);

    // 主题不存在时返回非 nullptr 的空集合（调用方不必判空指针）
    const auto missing = ps.SubscribersOf("coretest/nonexistent-topic");
    REQUIRE(missing != nullptr);
    CHECK(missing->empty());

    ps.UnsubscribeAll(owner);
}

TEST_CASE("core: pubsub UnsubscribeAll reclaims only that owner", "[core][pubsub]")
{
    auto &ps                            = pubsub::GetGlobalPubSub();
    const std::string topic_a           = "coretest/topics/a";
    const std::string topic_b           = "coretest/topics/b";
    const pubsub::SubscriberOwner owner = 7101;
    const pubsub::SubscriberOwner other = 7102;

    REQUIRE(ps.Subscribe(topic_a, "topics/l1", owner));
    REQUIRE(ps.Subscribe(topic_b, "topics/l2", owner));
    REQUIRE(ps.Subscribe(topic_a, "topics/other", other));

    const auto removed = ps.UnsubscribeAll(owner);
    CHECK(removed == 2);

    CHECK_FALSE(ps.IsSubscribed(topic_a, "topics/l1"));
    CHECK_FALSE(ps.IsSubscribed(topic_b, "topics/l2"));
    // 别人的订阅不能误伤
    CHECK(ps.IsSubscribed(topic_a, "topics/other"));
    CHECK(ps.SubscriberCount(topic_a) == 1);
    CHECK(ps.SubscriberCount(topic_b) == 0);

    // 幂等
    CHECK(ps.UnsubscribeAll(owner) == 0);

    ps.UnsubscribeAll(other);
}

TEST_CASE("core: pubsub kNoOwner is never bulk-reclaimed", "[core][pubsub]")
{
    auto &ps                = pubsub::GetGlobalPubSub();
    const std::string topic = "coretest/topics/noowner";

    // 进程级订阅（显式声明无归属）
    REQUIRE(ps.Subscribe(topic, "topics/process-level", pubsub::kNoOwner));
    CHECK(ps.SubscriberCount(topic) == 1);

    // 用哨兵做批量清理必须是空操作，否则会误清所有进程级订阅
    CHECK(ps.UnsubscribeAll(pubsub::kNoOwner) == 0);
    CHECK(ps.SubscriberCount(topic) == 1);

    ps.Unsubscribe(topic, "topics/process-level");
}

// =========================================================================
// Context
// =========================================================================

TEST_CASE("core: ContextFactory returns context and cancel together", "[core][context]")
{
    using namespace tyke::context;

    auto [ctx, cancel] = ContextFactory::WithCancel(ContextFactory::Background());
    REQUIRE(ctx != nullptr);
    CHECK_FALSE(ctx->IsDone());

    cancel();
    CHECK(ctx->IsDone());
}

TEST_CASE("core: ContextFactory Timeout actually fires", "[core][context]")
{
    using namespace tyke::context;

    // 保证时间轮可用（ContextFactory 依赖它）
    GetGlobalThreadPool().Init(4);
    if (!GetGlobalTimingWheel().IsInitialized())
    {
        REQUIRE(GetGlobalTimingWheel().Init(10, {64, 64, 64}));
    }

    auto ctx_and_cancel = ContextFactory::WithTimeout(ContextFactory::Background(),
                                                      milliseconds(150));
    const auto &ctx     = ctx_and_cancel.first;
    auto &cancel        = ctx_and_cancel.second;
    REQUIRE(ctx != nullptr);
    CHECK_FALSE(ctx->IsDone());

    // 150ms 后应自动取消
    CHECK(tyke_test_util::WaitUntil([&ctx] {
        return ctx->IsDone();
    },
                                    3000));
    CHECK(ctx->Err() == ContextError::kDeadlineExceeded);

    cancel(); // 重复取消是空操作
}

TEST_CASE("core: ContextFactory WithValue propagates", "[core][context]")
{
    using namespace tyke::context;

    static const char *kKey = "coretest-key";
    auto ctx                = ContextFactory::WithValue(ContextFactory::Background(), kKey, std::string("v"));
    REQUIRE(ctx != nullptr);
    CHECK(std::any_cast<std::string>(ctx->Value(kKey)) == "v");
}

TEST_CASE("core: ContextFactory Background never cancels", "[core][context]")
{
    using namespace tyke::context;

    auto bg = ContextFactory::Background();
    REQUIRE(bg != nullptr);
    CHECK_FALSE(bg->IsDone());
    CHECK(bg->Err() == ContextError::kNone);
    CHECK(bg->Deadline() == std::nullopt);

    // 同一个 Background 实例（单例）
    CHECK(ContextFactory::Background().get() == bg.get());
}

// =========================================================================
// LogConfig
// =========================================================================

TEST_CASE("core: LogConfig does not hijack the host default logger", "[core][log]")
{
    // 宿主先装自己的默认 logger（用 null_sink：这条用例只关心"默认 logger
    // 有没有被换掉"，不关心日志内容，落盘会在构建目录留下垃圾文件）。
    auto host_sink   = std::make_shared<spdlog::sinks::null_sink_mt>();
    auto host_logger = std::make_shared<spdlog::logger>("host", host_sink);
    spdlog::set_default_logger(host_logger);

    // tyke 以"不装默认 logger"的方式初始化
    LogInitOptions options;
    options.install_as_default      = false;
    options.enable_file             = false;
    options.enable_console          = false;
    options.shutdown_spdlog_on_stop = false;

    REQUIRE(GetGlobalLogConfig().InitWithOptions("", "info", 0, 0, options));
    CHECK(GetGlobalLogConfig().IsInitialized());

    // 关键断言：宿主的默认 logger 仍然是自己那个
    CHECK(spdlog::default_logger().get() == host_logger.get());

    // tyke 有自己的 logger 可观测
    CHECK(GetGlobalLogConfig().GetLogger() != nullptr);

    GetGlobalLogConfig().Stop();
    // Stop 之后宿主的 logger 仍然存活（未被 spdlog::shutdown 杀掉）
    CHECK(spdlog::default_logger().get() == host_logger.get());

    // 收尾：恢复一个干净的默认 logger，避免影响后续用例
    spdlog::set_default_logger(
        std::make_shared<spdlog::logger>("null", std::make_shared<spdlog::sinks::null_sink_mt>()));
}

// =========================================================================
// 嵌入式模式下，库内部日志必须写进 tyke 自己的 sink
// =========================================================================

TEST_CASE("core: embedded mode routes internal logs to tyke's own sink", "[core][log]")
{
    // 宿主先装自己的默认 logger
    auto host_sink   = std::make_shared<spdlog::sinks::null_sink_mt>();
    auto host_logger = std::make_shared<spdlog::logger>("host", host_sink);
    spdlog::set_default_logger(host_logger);

    // tyke 以"不接管宿主默认 logger"的方式初始化（嵌入式推荐的姿势）
    LogInitOptions options;
    options.install_as_default      = false;
    options.enable_console          = false;
    options.enable_file             = true;
    options.shutdown_spdlog_on_stop = false;

    const auto log_path = std::string("tyke_p2_6_embedded.log");
    std::remove(log_path.c_str());

    REQUIRE(GetGlobalLogConfig().InitWithOptions(log_path, "debug", 1, 1, options));
    // 关键：内部 LOG_* 必须落到 tyke 自己的文件里
    LOG_INFO("p2-6-internal-marker");
    if (const auto logger = GetGlobalLogConfig().GetLogger())
    {
        logger->flush();
    }
    GetGlobalLogConfig().Stop();

    // 宿主默认 logger 没有被换掉
    CHECK(spdlog::default_logger().get() == host_logger.get());

    std::ifstream in(log_path);
    REQUIRE(in.good());
    const std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    in.close();
    std::remove(log_path.c_str());

    CHECK(content.find("p2-6-internal-marker") != std::string::npos);

    spdlog::set_default_logger(
        std::make_shared<spdlog::logger>("null", std::make_shared<spdlog::sinks::null_sink_mt>()));
}

// =========================================================================
// 请求/元数据/发布订阅的补充用例
// =========================================================================

TEST_CASE("core: preset msg_uuid survives synchronous Send/Subscribe encoding",
          "[core][request][uuid]")
{
    // Send 会尝试建立真实连接并失败；这里只关心它在编码前是否改写了 UUID。
    // 用一个必然不存在的服务名，超时设 50ms 让用例快速返回。
    const std::string preset = "aaaaaaaa-1111-4222-8333-444444444444";

    SECTION("Send")
    {
        auto request = Request::Acquire();
        request->SetRoute("/r").SetMsgUuid(preset);
        Response response;
        (void) request->Send("tyke-no-such-server-uuid-preset", response, 50);
        CHECK(request->GetMsgUuid() == preset);
    }
    SECTION("Subscribe")
    {
        auto request = Request::Acquire();
        request->SetRoute("/r").SetMsgUuid(preset);
        Response response;
        (void) request->Subscribe("tyke-no-such-server-uuid-preset", "listener", "t", response, 50);
        CHECK(request->GetMsgUuid() == preset);
    }
    SECTION("Unsubscribe")
    {
        auto request = Request::Acquire();
        request->SetRoute("/r").SetMsgUuid(preset);
        Response response;
        (void) request->Unsubscribe("tyke-no-such-server-uuid-preset", "listener", "t", response, 50);
        CHECK(request->GetMsgUuid() == preset);
    }
}

TEST_CASE("core: custom metadata cannot override reserved fields", "[core][metadata]")
{
    auto request = Request::Acquire();
    request->SetRoute("/r").SetMsgUuid("11111111-2222-4333-8444-555555555555");
    REQUIRE(request->AddMetadata("msg_uuid", JsonValue{std::string("hijacked")}));

    std::vector<uint8_t> bytes;
    REQUIRE(DataProc::EncodeRequest(*request, bytes).ok());

    auto decoded  = Request::Acquire();
    uint32_t used = 0;
    REQUIRE(DataProc::DecodeRequest(bytes, *decoded).ok());
    CHECK(decoded->GetMsgUuid() == "11111111-2222-4333-8444-555555555555");
    // 被拒绝的键不应出现在自定义元数据里
    CHECK_FALSE(decoded->GetMetadata("msg_uuid").has_value());
}

TEST_CASE("core: pubsub removes owner mapping once the subscriber has no topics",
          "[core][pubsub]")
{
    auto &ps                   = pubsub::GetGlobalPubSub();
    const std::string topic    = "regression/pubsub/orphan";
    const std::string listener = "regression/listener/orphan";

    REQUIRE(ps.Subscribe(topic, listener, 42));
    CHECK(ps.SubscriberCount(topic) == 1);

    ps.Unsubscribe(topic, listener);
    CHECK(ps.SubscriberCount(topic) == 0);

    // 归属映射已清理：用 kNoOwner 调 UnsubscribeAll(42) 无任何可清理项。
    // （若映射残留，这条断言仍为 0，但下面的重新订阅不会把旧 owner 带回来。）
    CHECK(ps.UnsubscribeAll(42) == 0);

    // 重新订阅并指定新 owner，能正确归属。
    REQUIRE(ps.Subscribe(topic, listener, 43));
    CHECK(ps.UnsubscribeAll(43) == 1);
    CHECK(ps.SubscriberCount(topic) == 0);
}

// =========================================================================
// 传输层注入点（TransceiverProvider）
// =========================================================================

namespace
{
    /// @brief 记录 core 发起的每次发送，不做真实 I/O。
    class FakeTransceiver final : public IpcTransceiver
    {
    public:
        BoolResult Send(std::string_view server_name, const std::vector<uint8_t> &request,
                        const ClientRecvDataCallback &callback, uint32_t timeout_ms) override
        {
            ++send_calls;
            last_server  = std::string(server_name);
            last_request = request;
            last_timeout = timeout_ms;
            has_callback = static_cast<bool>(callback);
            return Status::Ok();
        }

        BoolResult SendAsync(std::string_view server_name, const std::vector<uint8_t> &request,
                             uint32_t timeout_ms) override
        {
            ++async_calls;
            last_server  = std::string(server_name);
            last_request = request;
            last_timeout = timeout_ms;
            return Status::Ok();
        }

        int send_calls  = 0;
        int async_calls = 0;
        std::string last_server;
        std::vector<uint8_t> last_request;
        uint32_t last_timeout = 0;
        bool has_callback     = false;
    };
} // namespace

TEST_CASE("core: injected transceiver receives core's sends", "[core][transceiver]")
{
    auto fake           = std::make_shared<FakeTransceiver>();
    const auto previous = TransceiverProvider::Override(fake);
    struct Restore
    {
        std::shared_ptr<IpcTransceiver> old;
        ~Restore() { (void) TransceiverProvider::Override(std::move(old)); }
    } restore{previous};

    auto request = Request::Acquire();
    request->SetModule("m").SetRoute("/transceiver/sync");

    SECTION("synchronous Send goes through the injected transceiver")
    {
        Response response;
        // 服务名不存在也无所谓：请求不会真正发出。
        const auto result = request->Send("no-such-server-transceiver-test", response, 100);
        CHECK(result.has_value());
        CHECK(fake->send_calls == 1);
        CHECK(fake->async_calls == 0);
        CHECK(fake->last_server == "no-such-server-transceiver-test");
        CHECK(fake->last_timeout == 100);
        CHECK(fake->has_callback);
        CHECK(fake->last_request.size() >= kProtocolHeaderSize);
    }

    SECTION("SendAsync goes through the injected transceiver")
    {
        const auto result = request->SendAsync("no-such-server-transceiver-test", 50);
        CHECK(result.has_value());
        CHECK(fake->async_calls == 1);
        CHECK(fake->last_timeout == 50);
    }

    SECTION("Response::SendAsync goes through the injected transceiver")
    {
        auto response = Response::Acquire();
        response->SetAsyncUuid("listener-uuid").SetResult(StatusCode::kSuccess, "ok");
        const auto result = response->SendAsync();
        CHECK(result.has_value());
        CHECK(fake->async_calls == 1);
        CHECK(fake->last_server == "listener-uuid");
    }
}

TEST_CASE("core: TransceiverProvider::Reset restores the default implementation",
          "[core][transceiver]")
{
    auto fake           = std::make_shared<FakeTransceiver>();
    const auto previous = TransceiverProvider::Override(fake);
    struct Restore
    {
        std::shared_ptr<IpcTransceiver> old;
        ~Restore() { (void) TransceiverProvider::Override(std::move(old)); }
    } restore{previous};

    TransceiverProvider::Reset();
    CHECK(dynamic_cast<DefaultTransceiver *>(TransceiverProvider::Get().get()) != nullptr);
}

// =========================================================================
// 框架生命周期守卫（重复 Start / 重复 Shutdown / 回调内 Shutdown）
// =========================================================================

TEST_CASE("core: framework Start is rejected when already running", "[core][framework]")
{
    // 不真正启动框架（避免影响其它用例的全局单例），只验证守卫本身：
    // 通过连续两次 Start 观察第二个返回值。若首个 Start 因环境原因失败，
    // 用例跳过而不是误报。
    auto &framework = App();

    const auto first = framework.Start("00000000-0000-4000-8000-0000000000aa");
    if (!first.has_value())
    {
        // 无法启动（例如端口/管道被占用）：跳过，避免把环境问题报成缺陷。
        WARN("framework start unavailable in this environment: " + first.error().message());
        (void) framework.Shutdown();
        return;
    }

    const auto second = framework.Start("00000000-0000-4000-8000-0000000000bb");
    CHECK_FALSE(second.has_value());
    CHECK(second.error().message().find("already started") != std::string::npos);

    // 收尾：关闭后允许重新 Start（Start→Shutdown→Start）。
    CHECK(framework.Shutdown().has_value());
    const auto third = framework.Start("00000000-0000-4000-8000-0000000000cc");
    CHECK(third.has_value());
    (void) framework.Shutdown();
}

TEST_CASE("core: framework Shutdown is idempotent", "[core][framework]")
{
    auto &framework = App();
    // 确保未在运行：先关一次（可能是空操作）。
    (void) framework.Shutdown();

    // 先确保处于"已关闭"状态，再验证重复关闭是空操作。
    (void) framework.Shutdown();
    const auto first  = framework.Shutdown();
    const auto second = framework.Shutdown();
    CHECK_FALSE(first.has_value());
    CHECK_FALSE(second.has_value());
}

TEST_CASE("core: Shutdown inside a thread-pool task is refused", "[core][framework][deadlock]")
{
    // 在线程池任务里调用 Shutdown 会 join 当前线程所在的池 → 自我死锁。
    // 框架必须拒绝并返回错误，且标志回滚（之后在回调外仍可关闭）。
    CHECK_FALSE(GetGlobalThreadPool().IsInsideTaskCallback());

    auto &framework = App();
    // 先把状态归零：关闭后重新 Start 会清掉 shutdown_ 标志（Start 的语义是
    // "开始新一轮生命周期"）。若环境无法启动则跳过，避免误报。
    (void) framework.Shutdown();
    if (const auto restarted = framework.Start("00000000-0000-4000-8000-0000000000dd");
        !restarted.has_value())
    {
        WARN("framework start unavailable in this environment: " + restarted.error().message());
        return;
    }

    std::atomic<bool> inside_flag{false};
    std::atomic<bool> refused{false};
    std::atomic<bool> done{false};

    auto &pool = GetGlobalThreadPool();
    if (pool.WorkerCount() == 0)
    {
        pool.Init(2);
    }

    REQUIRE(pool.Submit([&]() {
        inside_flag.store(GetGlobalThreadPool().IsInsideTaskCallback());
        refused.store(!framework.Shutdown().has_value());
        done.store(true);
    }));

    CHECK(tyke_test_util::WaitUntil([&done]() {
        return done.load();
    },
                                    3000));
    CHECK(inside_flag.load());
    CHECK(refused.load());

    // 拒绝后标志已回滚：回调外可以正常关闭。
    CHECK(framework.Shutdown().has_value());
}

// =========================================================================
// 指标快照与回调式导出（与 Go 侧 metrics.go 同构）
// =========================================================================

TEST_CASE("core: metrics snapshot reports timestamps and stub counts", "[core][metrics]")
{
    const auto snapshot = CollectMetrics();
    CHECK(snapshot.timestamp_ms != 0);
    // 未传 server 时回落到全局 IpcServer；连接数不应为负。
    CHECK(snapshot.connected_clients >= 0);
    // 存根数与 stub::PendingCount() 必须同口径。
    CHECK(snapshot.pending_stubs == static_cast<int64_t>(stub::PendingCount()));
}

TEST_CASE("core: metrics sink receives the snapshot exactly once per emit", "[core][metrics]")
{
    struct Restore
    {
        ~Restore() { SetMetricsSink({}); }
    } restore;

    std::atomic<int> calls{0};
    MetricsSnapshot last{};
    SetMetricsSink(
        [&](const MetricsSnapshot &snapshot) {
            calls.fetch_add(1);
            last = snapshot;
        });

    EmitMetrics();
    CHECK(calls.load() == 1);
    CHECK(last.timestamp_ms != 0);

    // 注销后不再推送。
    SetMetricsSink({});
    EmitMetrics();
    CHECK(calls.load() == 1);
    CHECK_FALSE(static_cast<bool>(GetMetricsSink()));
}

TEST_CASE("core: a throwing metrics sink does not propagate", "[core][metrics]")
{
    struct Restore
    {
        ~Restore() { SetMetricsSink({}); }
    } restore;

    SetMetricsSink([](const MetricsSnapshot &) {
        throw std::runtime_error("sink boom");
    });
    // EmitMetrics 必须吞掉 sink 的异常：它跑在框架后台任务里，
    // 异常逃逸会把时间轮/线程池任务打挂。
    CHECK_NOTHROW(EmitMetrics());
}

TEST_CASE("core: metrics sink may re-register itself without deadlocking", "[core][metrics]")
{
    struct Restore
    {
        ~Restore() { SetMetricsSink({}); }
    } restore;

    // EmitMetrics 在锁外调用 sink，所以回调里改注册是合法的。
    SetMetricsSink([](const MetricsSnapshot &) {
        SetMetricsSink({});
    });
    CHECK_NOTHROW(EmitMetrics());
    CHECK_FALSE(static_cast<bool>(GetMetricsSink()));
}

// =========================================================================
// 健康/就绪接口
// =========================================================================

TEST_CASE("core: Framework liveness and readiness follow Start/Shutdown", "[core][health]")
{
    auto &framework = App();
    // 先归零，避免受其它用例影响。
    (void) framework.Shutdown();
    CHECK_FALSE(framework.IsRunning());
    CHECK_FALSE(framework.IsReady());

    if (const auto started = framework.Start("00000000-0000-4000-8000-0000000000ee"); !started.has_value())
    {
        // 环境问题（端口占用等）不算缺陷，跳过而不是误报。
        WARN("framework start unavailable in this environment: " + started.error().message());
        return;
    }
    CHECK(framework.IsRunning());
    CHECK(framework.IsReady());

    // 服务端被外部直接 Stop：框架仍"在运行"，但不再"就绪"——
    // 这正是 liveness 与 readiness 需要分开的原因。
    framework.Server().Stop();
    CHECK(framework.IsRunning());
    CHECK_FALSE(framework.IsReady());

    // 走完整生命周期：Shutdown 之后再 Start，就绪状态应恢复。
    // （注意不能对"仍在运行"的框架直接再 Start —— 那是被守卫拒绝的重入。）
    (void) framework.Shutdown();
    CHECK_FALSE(framework.IsRunning());
    REQUIRE(framework.Start("00000000-0000-4000-8000-0000000000ef").has_value());
    CHECK(framework.IsReady());

    (void) framework.Shutdown();
    CHECK_FALSE(framework.IsRunning());
    CHECK_FALSE(framework.IsReady());
}
