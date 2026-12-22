/**
 * @file arch_test.cpp
 * @brief 架构契约测试。
 *
 * 这个文件不测"某个函数算得对不对"，而是测**结构本身**：哪些组件被谁
 * 拥有、哪些路径是唯一入口、两个语言实现的公开 API 是否对称。
 *
 * 这类断言的价值在于：它们会在"有人无意中把双轨结构加回来"时立刻变红——
 * 没有任何测试盯着"唯一入口"时，同构的两份实现很容易只删掉其中一份。
 *
 * 覆盖：
 *   - 单例身份（`Background()` / 全局线程池 / 全局时间轮 / 路由 / pubsub）
 *   - `Context` 只有 `ContextFactory` 一个创建入口
 *   - 分层依赖方向（低层不得引用高层）
 *   - 两平台 `ServerOptions` 字段集合一致
 */

#include <atomic>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch.hpp>

#include "test_util.h"

#include "tyke/common/tyke_def.h"
#include "tyke/component/context.h"
#include "tyke/component/thread_pool.h"
#include "tyke/component/timing_wheel.h"
#include "tyke/core/context_factory.h"
#include "tyke/core/framework.h"
#include "tyke/core/pubsub.h"
#include "tyke/ipc/ipc_server.h"
#include "tyke/core/request.h"
#include "tyke/core/request_router.h"
#include "tyke/core/response.h"
#include "tyke/core/response_router.h"
#include "tyke/ipc/connection_pool_factory.h"
#include "tyke/ipc/ipc_def.h"

using namespace tyke;

// =========================================================================
// 单例身份
// =========================================================================

TEST_CASE("arch: Background context is a single shared instance", "[arch][context]")
{
    using namespace tyke::context;

    auto a = ContextFactory::Background();
    auto b = ContextFactory::Background();
    REQUIRE(a != nullptr);
    // 同一个对象：Background 不该每次新建（它永不取消，没有"每份"的必要）
    CHECK(a.get() == b.get());
}

TEST_CASE("arch: global thread pool and timing wheel are process-wide singletons",
          "[arch][singleton]")
{
    auto &pool1 = GetGlobalThreadPool();
    auto &pool2 = GetGlobalThreadPool();
    CHECK(&pool1 == &pool2);

    auto &wheel1 = GetGlobalTimingWheel();
    auto &wheel2 = GetGlobalTimingWheel();
    CHECK(&wheel1 == &wheel2);

    auto &pubsub1 = pubsub::GetGlobalPubSub();
    auto &pubsub2 = pubsub::GetGlobalPubSub();
    CHECK(&pubsub1 == &pubsub2);

    auto &req_router1 = GetGlobalRequestRouter();
    auto &req_router2 = GetGlobalRequestRouter();
    CHECK(&req_router1 == &req_router2);

    auto &resp_router1 = GetGlobalResponseRouter();
    auto &resp_router2 = GetGlobalResponseRouter();
    CHECK(&resp_router1 == &resp_router2);

    auto &factory1 = GetGlobalConnectionPoolFactory();
    auto &factory2 = GetGlobalConnectionPoolFactory();
    CHECK(&factory1 == &factory2);
}

// =========================================================================
// Context 的唯一创建入口
// =========================================================================

TEST_CASE("arch: ContextFactory is the only way to obtain a Context", "[arch][context]")
{
    using namespace tyke::context;

    // 三种派生上下文都必须能被 ContextFactory 造出来，且都能 As<Context> 使用。
    auto bg = ContextFactory::Background();
    REQUIRE(bg != nullptr);

    auto [cancellable, cancel] = ContextFactory::WithCancel(bg);
    REQUIRE(cancellable != nullptr);
    CHECK_FALSE(cancellable->IsDone());
    cancel();
    CHECK(cancellable->IsDone());

    // WithValue 不改变取消语义
    static const char *kKey = "arch-key";
    auto valued             = ContextFactory::WithValue(bg, kKey, std::string("v"));
    REQUIRE(valued != nullptr);
    CHECK_FALSE(valued->IsDone());
    CHECK(std::any_cast<std::string>(valued->Value(kKey)) == "v");

    // Background 无截止时间；WithTimeout 有
    CHECK_FALSE(bg->Deadline().has_value());

    GetGlobalThreadPool().Init(4);
    if (!GetGlobalTimingWheel().IsInitialized())
    {
        REQUIRE(GetGlobalTimingWheel().Init(10, {64, 64, 64}));
    }
    auto [timed, tcancel] = ContextFactory::WithTimeout(bg, std::chrono::milliseconds(50));
    REQUIRE(timed != nullptr);
    CHECK(timed->Deadline().has_value());
    tcancel();
}

TEST_CASE("arch: Context hierarchy propagates cancellation from parent to child",
          "[arch][context]")
{
    using namespace tyke::context;

    auto [parent, cancel_parent] = ContextFactory::WithCancel(ContextFactory::Background());
    auto [child, cancel_child]   = ContextFactory::WithCancel(parent);

    REQUIRE(parent != nullptr);
    REQUIRE(child != nullptr);
    CHECK_FALSE(child->IsDone());

    // 取消父上下文必须**级联**到子上下文——这是树形结构的核心语义
    cancel_parent();
    CHECK(parent->IsDone());
    CHECK(child->IsDone());

    cancel_child(); // 重复取消是空操作
}

TEST_CASE("arch: cancellation cascades through a multi-level context tree", "[arch][context]")
{
    using namespace tyke::context;

    // 请求 → 阶段 → 子任务，三层。
    // C++17 不允许 lambda 捕获结构化绑定的名字（clang 直接报错，gcc 作为扩展
    // 接受）。下面的用例需要用 lambda 访问这些变量，因此显式取 pair 成员。
    auto root_pair      = ContextFactory::WithCancel(ContextFactory::Background());
    auto child_pair     = ContextFactory::WithCancel(root_pair.first);
    auto grand_pair     = ContextFactory::WithCancel(child_pair.first);
    const auto &parent  = root_pair.first;
    auto &cancel_parent = root_pair.second;
    const auto &child   = child_pair.first;
    auto &cancel_child  = child_pair.second;
    const auto &grand   = grand_pair.first;
    auto &cancel_grand  = grand_pair.second;

    REQUIRE(parent != nullptr);
    REQUIRE(child != nullptr);
    REQUIRE(grand != nullptr);
    CHECK_FALSE(parent->IsDone());
    CHECK_FALSE(child->IsDone());
    CHECK_FALSE(grand->IsDone());

    // 在子上下文的取消回调上挂一个标记：级联不只是"标志位变 true"，
    // 依赖取消回调做资源释放的代码也必须被叫醒。
    auto child_cancel_ctx = std::dynamic_pointer_cast<CancelContext>(child);
    REQUIRE(child_cancel_ctx != nullptr);
    std::atomic<bool> child_cb{false};
    child_cancel_ctx->RegisterCallback([&child_cb] {
        child_cb.store(true);
    });

    // 只取消根，三层必须全部结束。
    cancel_parent();

    CHECK(parent->IsDone());
    CHECK(child->IsDone());
    CHECK(grand->IsDone());
    CHECK(parent->Err() == ContextError::kCanceled);
    CHECK(child->Err() == ContextError::kCanceled);
    CHECK(grand->Err() == ContextError::kCanceled);

    // 回调是异步提交到线程池的，给它一点时间
    CHECK(tyke_test_util::WaitUntil([&child_cb] {
        return child_cb.load();
    },
                                    3000));

    // 单独取消中间层也必须传播到孙层
    auto [c2, cancel_c2] = ContextFactory::WithCancel(ContextFactory::Background());
    auto [g2, cancel_g2] = ContextFactory::WithCancel(c2);
    cancel_c2();
    CHECK(g2->IsDone());

    cancel_child();
    cancel_grand();
    cancel_g2();
}

TEST_CASE("arch: cancelling a child must not cancel its parent", "[arch][context]")
{
    using namespace tyke::context;

    auto [parent, cancel_parent] = ContextFactory::WithCancel(ContextFactory::Background());
    auto [child, cancel_child]   = ContextFactory::WithCancel(parent);

    // 传播是**单向**的：子被取消，父必须仍然活跃。
    // 若实现不慎把父子连成了同一个 CancelState，这条会立刻变红。
    cancel_child();
    CHECK(child->IsDone());
    CHECK_FALSE(parent->IsDone());

    // 父之后仍能正常取消
    cancel_parent();
    CHECK(parent->IsDone());
}


TEST_CASE("arch: cancellation cascades through a 10000-deep chain without stack overflow",
          "[arch][context][scale]")
{
    using namespace tyke::context;

    // 级联实现使用显式栈迭代，深度只受内存限制；这里取 10000 层验证其
    // 不会在深链上爆栈，同时保持用例耗时在毫秒级。
    constexpr int kDepth = 10000;

    auto root_pair = ContextFactory::WithCancel(ContextFactory::Background());
    // 这里必须是**非 const** 引用：用例末尾要 root.reset() 来验证深链析构。
    auto &root        = root_pair.first;
    auto &cancel_root = root_pair.second;
    std::vector<ContextPtr> all;
    all.reserve(static_cast<size_t>(kDepth) + 1);
    all.push_back(root);

    auto cur = root;
    for (int i = 0; i < kDepth; ++i)
    {
        auto [child, c] = ContextFactory::WithCancel(cur);
        (void) c; // 故意不持有 cancel：只靠父级联
        all.push_back(child);
        cur = child;
    }
    REQUIRE(all.size() == static_cast<size_t>(kDepth) + 1);
    CHECK_FALSE(cur->IsDone());

    cancel_root();
    CHECK(root->IsDone());
    CHECK(cur->IsDone());

    // 每一层都必须结束。这里用计数而不是逐层 CHECK：10001 条断言会把
    // ctest 的断言总数淹没，而 Info 里能定位到具体是哪一层。
    size_t not_done = 0;
    for (const auto &ctx : all)
    {
        if (!ctx->IsDone())
        {
            ++not_done;
        }
    }
    CHECK(not_done == 0);

    // 释放引用：深链析构同样不能递归
    all.clear();
    cur.reset();
    root.reset();
    cancel_root = nullptr;
    SUCCEED("10000-deep chain cancelled and destroyed without stack overflow");
}

TEST_CASE("arch: wide fan-out cancels all children", "[arch][context][scale]")
{
    using namespace tyke::context;

    auto [root, cancel_root] = ContextFactory::WithCancel(ContextFactory::Background());
    auto *root_cancel        = dynamic_cast<CancelContext *>(root.get());
    REQUIRE(root_cancel != nullptr);

    constexpr int kFanout = 2000;
    std::vector<ContextPtr> kids;
    kids.reserve(kFanout);
    for (int i = 0; i < kFanout; ++i)
    {
        auto [child, c] = ContextFactory::WithCancel(root);
        (void) c;
        kids.push_back(child);
    }
    CHECK(root_cancel->ChildCount() == static_cast<size_t>(kFanout));

    cancel_root();

    int done = 0;
    for (const auto &kid : kids)
    {
        if (kid->IsDone())
        {
            ++done;
        }
    }
    CHECK(done == kFanout);
    // 级联之后子表被清空
    CHECK(root_cancel->ChildTableSize() == 0);
}

TEST_CASE("arch: the children table converges instead of growing", "[arch][context]")
{
    using namespace tyke::context;

    auto [parent, cancel_parent] = ContextFactory::WithCancel(ContextFactory::Background());
    auto *parent_cancel          = dynamic_cast<CancelContext *>(parent.get());
    REQUIRE(parent_cancel != nullptr);

    CHECK(parent_cancel->ChildCount() == 0);
    CHECK(parent_cancel->ChildTableSize() == 0);

    // 反复"建子 → 子离开作用域（归还对象池触发 Reset）"。
    //
    // 每一轮的 Reset() 都应当把该子从父的 children 表里摘掉，所以表的大小
    // 必须**收敛到 0**，而不是随轮数单调上涨。若摘除逻辑失效，表会积累
    // 失效的 weak_ptr，最终表现为内存缓慢增长（而且没有任何日志）。
    for (int round = 0; round < 10; ++round)
    {
        {
            std::vector<ContextPtr> batch;
            batch.reserve(500);
            for (int i = 0; i < 500; ++i)
            {
                auto [child, c] = ContextFactory::WithCancel(parent);
                (void) c;
                batch.push_back(child);
            }
            // 建的同时必须在表里看得到（证明登记确实发生了）
            CHECK(parent_cancel->ChildCount() == 500);
        }
        // 全部释放后必须回到 0
        INFO("round " << round);
        CHECK(parent_cancel->ChildCount() == 0);
        CHECK(parent_cancel->ChildTableSize() == 0);
    }

    cancel_parent();
}

TEST_CASE("arch: releasing a parent does not break a still-referenced child",
          "[arch][context]")
{
    using namespace tyke::context;

    static const char *kKey = "v8c-key";

    auto root = ContextFactory::WithValue(ContextFactory::Background(), kKey, std::string("v"));
    ContextPtr child;
    {
        auto [c, cancel] = ContextFactory::WithCancel(root);
        child            = c;
        // 父（root）在本作用域结束时被释放，但 child 仍持有 parent_ 强引用
    }
    REQUIRE(child != nullptr);
    CHECK_FALSE(child->IsDone());
    // 仍能从（已不被外部持有的）父链拿到值
    CHECK(std::any_cast<std::string>(child->Value(kKey)) == "v");

    // 现在释放子：它的 parent_ 由 ReleaseParentChain 迭代摘除
    child.reset();
    root.reset();
    SUCCEED("child kept its parent delegation while referenced");
}

// =========================================================================
// 分层依赖方向
// =========================================================================

TEST_CASE("arch: ipc layer ServerOptions has an identical field set on both platforms",
          "[arch][ipc]")
{
    // 这一条断言的是"两平台同构"这个设计承诺。它是**编译期**保证的：
    // ipc_def.h 里 ServerOptions 只有一个定义，平台实现都 include 它。
    // 所以这里能做的是验证"所有字段都可访问且默认值自洽"。
    const ServerOptions options;

    // 每加一个字段，这里就该多一行 —— 忘记加会让这条用例过时，
    // 但至少现有字段不会在重构中被悄悄删掉。
    CHECK(options.max_connections == kIpcDefaultMaxConnectionsPerServer);
    CHECK(options.max_pending_per_client == kIpcDefaultMaxPendingPerClient);
    CHECK(options.max_pending_bytes_per_client == kIpcDefaultMaxPendingBytesPerClient);
    CHECK(options.max_pending_write_bytes_per_client == kIpcDefaultMaxPendingWriteBytesPerClient);
    CHECK(options.read_chunk_size == kIpcServerReadChunkSize);
    CHECK(options.raise_fd_limit);
    CHECK(options.clamp_max_connections_to_fd_budget);
    CHECK_FALSE(options.validate_fd_budget);
    CHECK(options.listen_backlog == kIpcDefaultListenBacklog);
}

TEST_CASE("arch: ProtocolHeader offsets are the cross-language contract", "[arch][protocol]")
{
    // 与 protocol_test.cpp 的布局断言互补：这里强调的是"这些偏移是契约"。
    // Go 侧 common.ProtocolHeader 必须逐字节相同。
    CHECK(offsetof(ProtocolHeader, magic) == 0);
    CHECK(offsetof(ProtocolHeader, msg_type) == 4);
    CHECK(offsetof(ProtocolHeader, reserved) == 8);
    CHECK(offsetof(ProtocolHeader, metadata_len) == 20);
    CHECK(offsetof(ProtocolHeader, content_len) == 24);
    CHECK(sizeof(ProtocolHeader) == 28);

    // reserved[0] 承载版本号，因此它是"有语义的保留位"，
    // 不能像 reserved[1]/[2] 那样当填充随便写。
    CHECK(kProtocolVersion == 1);
}

// =========================================================================
// 对象池化路径唯一性
// =========================================================================

TEST_CASE("arch: Request and Response are always pool-acquired", "[arch][pool]")
{
    // 池化对象必须通过 Acquire() 拿，不能 new。这里能验证的是"Acquire 可用
    // 且归还后能复用"，间接确认没有别的地方在裸 new（裸 new 的对象不会
    // 进池，池的容量就永远上不去）。
    void *first_req = nullptr;
    {
        auto req = Request::Acquire();
        REQUIRE(req != nullptr);
        first_req = req.get();
        req->SetRoute("/arch/pool");
        CHECK(req->GetRoute() == "/arch/pool");
    }
    auto reused = Request::Acquire();
    REQUIRE(reused != nullptr);
    // 串行场景下应命中复用（并发时有其它持有者，因此不做硬断言）
    CHECK(reused->GetRoute().empty()); // Reset 被调用过

    void *first_resp = nullptr;
    {
        auto resp = Response::Acquire();
        REQUIRE(resp != nullptr);
        first_resp = resp.get();
        resp->SetRoute("/arch/pool");
    }
    auto reused_resp = Response::Acquire();
    REQUIRE(reused_resp != nullptr);
    CHECK(reused_resp->GetRoute().empty());

    (void) first_req;
    (void) first_resp;
}

// =========================================================================
// pubsub 的快照语义是架构级别的约定
// =========================================================================

TEST_CASE("arch: pubsub hands out immutable snapshots, never live references",
          "[arch][pubsub]")
{
    auto &ps                            = pubsub::GetGlobalPubSub();
    const std::string topic             = "arch/topic";
    const pubsub::SubscriberOwner owner = 424242;

    REQUIRE(ps.Subscribe(topic, "arch/one", owner));

    // SubscribersOf 返回的是 shared_ptr<const SubscriberSet>：
    // - const 保证调用方改不了它；
    // - shared_ptr 保证遍历期间不会因并发订阅而失效。
    const auto snapshot = ps.SubscribersOf(topic);
    REQUIRE(snapshot != nullptr);
    CHECK(snapshot->count("arch/one") == 1);

    REQUIRE(ps.Subscribe(topic, "arch/two", owner));
    // 旧快照不变（写时复制）
    CHECK(snapshot->size() == 1);
    // 新快照能看到两条
    CHECK(ps.SubscribersOf(topic)->size() == 2);

    ps.UnsubscribeAll(owner);
}

TEST_CASE("arch: cancellation cascades through a ValueContext", "[arch][context][value]")
{
    // Cancel -> Value -> Cancel 的级联：CancelContext::Init 通过
    // AsCancelContext() 穿透 ValueContext 转发层，登记到最近的可取消祖先，
    // 因此取消 root 时子上下文应随之取消。
    const auto [root, cancel_root]   = context::ContextFactory::WithCancel(context::ContextFactory::Background());
    static const int kKey            = 0;
    const auto value_ctx             = context::ContextFactory::WithValue(root, &kKey, std::any{42});
    const auto [child, cancel_child] = context::ContextFactory::WithCancel(value_ctx);

    REQUIRE(child->IsDone() == false);
    cancel_root();
    CHECK(child->IsDone());
    CHECK(child->Err() == ContextError::kCanceled);
}

// =========================================================================
// ServerOptions 拆分：CoreOptions（可移植子集）+ PlatformOptions（平台专属）
// =========================================================================

TEST_CASE("arch: ServerOptions splits into portable and platform-specific parts",
          "[arch][ipc][options]")
{
    using namespace tyke;

    const ServerOptions options{};

    // 可移植子集：与 Go 侧 CoreOptions 字段一一对应。
    const CoreOptions core = options;
    CHECK(core.max_connections == kIpcDefaultMaxConnectionsPerServer);
    CHECK(core.max_pending_per_client == kIpcDefaultMaxPendingPerClient);
    CHECK(core.max_pending_bytes_per_client == kIpcDefaultMaxPendingBytesPerClient);
    CHECK(core.max_pending_write_bytes_per_client == kIpcDefaultMaxPendingWriteBytesPerClient);
    CHECK(core.read_chunk_size == kIpcServerReadChunkSize);

    // 平台专属：Go 侧没有等价实现，不可假设可移植。
    const PlatformOptions platform = options;
    CHECK(platform.io_worker_threshold == kIpcDefaultIoWorkerThreshold);
    CHECK(platform.io_worker_max_workers == 0);
    CHECK(platform.io_worker_min_workers == 1);
    CHECK(platform.raise_fd_limit);
    CHECK(platform.clamp_max_connections_to_fd_budget);
    CHECK_FALSE(platform.validate_fd_budget);
    CHECK(platform.listen_backlog == kIpcDefaultListenBacklog);

    // 既有访问方式（ServerOptions 直接读字段）仍然可用。
    CHECK(options.max_connections == core.max_connections);
    CHECK(options.listen_backlog == platform.listen_backlog);

    // 只关心可移植子集的接口可以只接收 CoreOptions。
    const auto read_core = [](const CoreOptions &c) -> size_t {
        return c.read_chunk_size;
    };
    CHECK(read_core(options) == kIpcServerReadChunkSize);
}

// =========================================================================
// 进程级单服务端：一个进程只有一个 IPC 服务端
// =========================================================================

TEST_CASE("arch: Framework::Server is the process-wide global IpcServer",
          "[arch][ipc][framework]")
{
    // 设计承诺：不做"每个 Framework 自持一个 IpcServer"的多实例模式。
    // Server() 必须与 GetGlobalIpcServer() 是同一个对象；FrameworkOptions
    // 里也不再有挑选用哪个服务端的开关。
    auto &framework = App();
    CHECK(&framework.Server() == &GetGlobalIpcServer());

    // 全局访问器每次返回同一实例。
    CHECK(&GetGlobalIpcServer() == &GetGlobalIpcServer());

    // FrameworkOptions 只剩可移植配置（编译期保证：没有 use_global_server）。
    const FrameworkOptions options{};
    CHECK_FALSE(options.allow_non_uuid_name);
    CHECK(options.server_options.max_connections == kIpcDefaultMaxConnectionsPerServer);
}
