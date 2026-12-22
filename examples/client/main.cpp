/**
 * @file main.cpp
 * @brief 完整功能客户端示例：四种发送方式 + 发布/订阅 + 异步响应接收。
 *
 * ============================================================================
 * 这个示例想说明什么
 * ============================================================================
 * 1. 客户端为什么也要 "Start"：异步响应/事件是**投递到本地监听地址**的，
 *    所以客户端本身也要起一个 IPC 服务端（监听 `-listener`）。
 * 2. 四种发送方式各自的语义和适用场景：
 *      sync      同步发送，阻塞拿响应 —— 最常见的 RPC
 *      async     即发即弃，不关心响应（仍可填 async_uuid 收结果）
 *      callback  发送后注册回调，响应到达时在框架线程里执行
 *      future    发送后拿到 std::future，由调用方决定何时等待
 * 3. 请求超时的两种表现（客户端超时 vs 服务端回 kTimeout）。
 * 4. 发布/订阅：订阅 → 发布 → 退订，事件在本地按 topic 分发。
 *
 * ============================================================================
 * 运行方式
 * ============================================================================
 *   终端 A： tyke_server -addr tyke_demo_server
 *   终端 B： tyke_client -addr tyke_demo_server -listener tyke_demo_client all
 *
 * 也可以只跑某一项：`tyke_client <sync|json|missing|timeout|async|callback|future|pubsub>`
 */

#include <chrono>
#include <cstdio>
#include <future>
#include <string>
#include <thread>

#include "tyke/tyke.h"
#include "args.h"

using namespace tyke;
using namespace std::chrono;

namespace
{
    constexpr const char *kDefaultAddr     = "tyke_demo_server";
    constexpr const char *kDefaultListener = "tyke_demo_client";

    /// 发布/订阅演示使用的主题（与 Go 示例保持一致，便于跨语言对照）。
    constexpr const char *kDemoTopic = "/demo/orders";

    /// 统一把响应打成一行，方便对比不同发送方式拿到的结果是否一致。
    void PrintResponse(const char *label, const Response &response)
    {
        StatusCode status = StatusCode::kNone;
        std::string reason;
        response.GetResult(status, reason);

        std::string content_type;
        std::string content;
        response.GetContent(content_type, content);

        std::printf("[%s] status=%s(%d) reason=%s content_type=%s size=%zu body=%s\n", label,
                    StatusCodeName(status), static_cast<int>(status), reason.c_str(), content_type.c_str(),
                    content.size(), content.size() <= 128 ? content.c_str() : "<binary>");
        std::fflush(stdout);
    }

    // ========================================================================
    // 1. 同步发送：Send 阻塞直到拿到响应或超时
    // ========================================================================
    void DemoSync(const std::string &addr)
    {
        std::printf("\n---------- 1. 同步发送 ----------\n");

        // Request 来自对象池：用 Acquire() 拿到的 shared_ptr 归零时自动归还。
        auto request = Request::Acquire();
        request->SetModule("demo.client") // 调用方模块名（元数据）
            .SetRoute("/api/demo/echo")   // 服务端路由
            .SetContent(ContentType::kText, std::string("hello tyke"));

        // 自定义元数据：框架原样透传，业务可用于链路追踪等。
        (void) request->AddMetadata("trace_id", JsonValue{std::string("trace-001")});

        // 响应对象由调用方提供；Send 返回的是"发送/等待是否成功"，
        // 业务结果在 response 的 status 里。
        Response response;
        if (const auto sent = request->Send(addr, response); sent)
        {
            PrintResponse("sync", response);
        }
        else
        {
            // 传输层失败（连接失败、超时、对端关闭…）通过 Error::code() 分类。
            std::printf("[sync] send failed: code=%s detail=%s\n", InternalErrorCodeName(sent.error().code()),
                        sent.error().message().c_str());
        }
    }

    // ========================================================================
    // 2. JSON 内容
    // ========================================================================
    void DemoJson(const std::string &addr)
    {
        std::printf("\n---------- 2. JSON 请求 ----------\n");
        auto request = Request::Acquire();
        request->SetModule("demo.client")
            .SetRoute("/api/demo/json")
            .SetContent(ContentType::kJson, std::string(R"({"user":"nick","n":42})"));

        Response response;
        if (const auto sent = request->Send(addr, response); sent)
        {
            PrintResponse("json", response);
        }
        else
        {
            std::printf("[json] send failed: %s\n", sent.error().message().c_str());
        }
    }

    // ========================================================================
    // 3. 路由不存在：服务端处理器链找不到路由，回 kRouteError
    // ========================================================================
    void DemoMissing(const std::string &addr)
    {
        std::printf("\n---------- 3. 路由不存在 ----------\n");
        auto request = Request::Acquire();
        request->SetRoute("/api/demo/missing"); // 服务端没有注册这个路由

        Response response;
        if (const auto sent = request->Send(addr, response); sent)
        {
            // 注意：这里 sent 为 true —— "发送成功"并不等于"业务成功"。
            PrintResponse("missing", response);
        }
        else
        {
            std::printf("[missing] send failed: %s\n", sent.error().message().c_str());
        }
    }

    // ========================================================================
    // 4. 处理器超时：用异步回调才能看到服务端回的 kTimeout
    // ========================================================================
    //
    // 为什么不用同步 Send：
    //   同步 Send 会把同一个超时写给"客户端等待"和"请求元数据"。客户端总是在
    //   自己超时的那一刻放弃等待，因此看不到服务端 300ms 后主动回的 kTimeout。
    //   异步回调 + 短元数据超时（300ms）+ 长客户端等待（3s）才能观察到它。
    void DemoTimeout(const std::string &addr, const std::string &listener)
    {
        std::printf("\n---------- 4. 处理器超时 ----------\n");
        auto request = Request::Acquire();
        request->SetRoute("/api/demo/slow") // 服务端 sleep 1500ms
            .SetAsyncUuid(listener)         // 响应投递到本进程监听地址
            .SetContent(ContentType::kText, std::string("timeout probe"));

        std::promise<void> done;
        auto future = done.get_future();

        // 第 3 个参数是**元数据里的超时**（300ms），决定服务端多久判定超时。
        const auto result = request->SendAsyncWithFunc(
            addr,
            [&done](const Response &response) {
                PrintResponse("timeout", response);
                done.set_value();
            },
            300);
        if (!result)
        {
            std::printf("[timeout] send failed: %s\n", result.error().message().c_str());
            return;
        }

        if (future.wait_for(seconds(3)) != std::future_status::ready)
        {
            std::printf("[timeout] no response within 3s\n");
        }
    }

    // ========================================================================
    // 5. 即发即弃：SendAsync 不等待响应
    // ========================================================================
    //
    // 仍然填 async_uuid：服务端处理完会把响应投递过来，由客户端的**响应路由器**
    // 接收（见 main 里的 `/api/demo/echo` 注册）。不填也能发，只是拿不到结果。
    void DemoFireAndForget(const std::string &addr, const std::string &listener)
    {
        std::printf("\n---------- 5. 即发即弃 ----------\n");
        auto request = Request::Acquire();
        request->SetRoute("/api/demo/echo")
            .SetAsyncUuid(listener)
            .SetContent(ContentType::kText, std::string("fire and forget"));

        if (const auto result = request->SendAsync(addr); result)
        {
            std::printf("[async] sent (响应稍后由响应路由器打印)\n");
        }
        else
        {
            std::printf("[async] send failed: %s\n", result.error().message().c_str());
        }
    }

    // ========================================================================
    // 6. 回调模式：响应到达时在框架线程里执行回调
    // ========================================================================
    void DemoCallback(const std::string &addr, const std::string &listener)
    {
        std::printf("\n---------- 6. 回调模式 ----------\n");
        auto request = Request::Acquire();
        request->SetRoute("/api/demo/async")
            .SetAsyncUuid(listener)
            .SetContent(ContentType::kText, std::string("callback payload"));

        std::promise<void> done;
        auto future = done.get_future();

        const auto result = request->SendAsyncWithFunc(
            addr,
            [&done](const Response &response) {
                PrintResponse("callback", response);
                // 回调在框架的工作线程里执行：只做轻量处理，不要长时间阻塞。
                done.set_value();
            });
        if (!result)
        {
            std::printf("[callback] send failed: %s\n", result.error().message().c_str());
            return;
        }

        if (future.wait_for(seconds(3)) != std::future_status::ready)
        {
            std::printf("[callback] no response within 3s\n");
        }
    }

    // ========================================================================
    // 7. Future 模式：由调用方决定何时等待
    // ========================================================================
    void DemoFuture(const std::string &addr, const std::string &listener)
    {
        std::printf("\n---------- 7. Future 模式 ----------\n");
        auto request = Request::Acquire();
        request->SetRoute("/api/demo/async")
            .SetAsyncUuid(listener)
            .SetContent(ContentType::kText, std::string("future payload"));

        auto future = request->SendAsyncWithFuture(addr);
        if (!future)
        {
            std::printf("[future] send failed: %s\n", future.error().message().c_str());
            return;
        }

        // 发出后可以先做别的事，需要结果时再 wait/get。
        if (future->wait_for(seconds(3)) != std::future_status::ready)
        {
            std::printf("[future] no response within 3s\n");
            return;
        }
        PrintResponse("future", future->get());
    }

    // ========================================================================
    // 8. 发布/订阅
    // ========================================================================
    //
    // 订阅时声明的 listener 是**事件投递地址**，不是发起订阅的那条连接。
    // 服务端发布时会向该地址的监听者推送 kEvent，由本地事件处理器接收。
    void DemoPubSub(const std::string &addr, const std::string &listener)
    {
        std::printf("\n---------- 8. 发布/订阅 ----------\n");
        const std::string topic = kDemoTopic;

        auto request = Request::Acquire();
        Response ack;

        if (const auto subscribed = request->Subscribe(addr, listener, topic, ack); !subscribed)
        {
            std::printf("[pubsub] subscribe failed: %s\n", subscribed.error().message().c_str());
            return;
        }
        std::printf("[pubsub] subscribed topic=%s\n", topic.c_str());

        // 发布是即发即弃：服务端广播给该 topic 的所有订阅者。
        const std::string body = R"({"order":1})";
        if (const auto published = request->PublishContent(
                addr, topic, ContentType::kJson,
                std::vector<uint8_t>(body.begin(), body.end()));
            !published)
        {
            std::printf("[pubsub] publish failed: %s\n", published.error().message().c_str());
        }
        std::printf("[pubsub] published\n");

        // 事件是异步投递的，留一点时间让本地事件处理器打印出来（仅示例需要）。
        std::this_thread::sleep_for(milliseconds(500));

        if (const auto unsubscribed = request->Unsubscribe(addr, listener, topic, ack); !unsubscribed)
        {
            std::printf("[pubsub] unsubscribe failed: %s\n", unsubscribed.error().message().c_str());
            return;
        }
        std::printf("[pubsub] unsubscribed\n");
    }
} // namespace

int main(int const argc, char **argv)
{
    const tyke_example::Args args(argc, argv);
    const std::string addr     = args.Get("-addr", kDefaultAddr);
    const std::string listener = args.Get("-listener", kDefaultListener);
    const std::string mode     = args.Positional("all");

    // ========================================================================
    // 客户端也要起服务端：异步响应/事件都投递到 listener 地址
    // ========================================================================
    auto &framework = App();
    FrameworkOptions options;
    options.allow_non_uuid_name = true; // 允许可读服务名（默认只接受 UUID）
    framework.SetOptions(options);
    framework.SetLogConfig("./client.log", "info", 16, 2);

    if (const auto started = framework.Start(listener); !started)
    {
        std::fprintf(stderr, "client start failed: %s\n", started.error().message().c_str());
        return 1;
    }

    // 事件处理器：按 topic 注册的优先，全局处理器兜底。
    data_handler::SetGlobalEventHandler(
        [](const std::string &topic, const std::vector<uint8_t> &content) {
            std::printf("[event:global] topic=%s size=%zu\n", topic.c_str(), content.size());
        });
    data_handler::SubscribeEventHandler(
        kDemoTopic,
        [](const std::string &topic, const std::vector<uint8_t> &content) {
            std::printf("[event:topic] topic=%s body=%s\n", topic.c_str(),
                        std::string(content.begin(), content.end()).c_str());
        });

    // 响应路由器：即发即弃的 kResponseAsync 会按路由分发到这里。
    Framework::GetResponseRouter().GetRoot()->AddSubGroup("/api")->AddSubGroup("/demo")->AddRouteHandler(
        "/echo",
        [](const Response &response) {
            StatusCode status = StatusCode::kNone;
            std::string reason;
            response.GetResult(status, reason);
            std::printf("[response-router] status=%s reason=%s\n", StatusCodeName(status), reason.c_str());
        });

    // 等待服务端就绪（示例里用一个短 sleep；生产代码应做重试或健康检查）。
    std::this_thread::sleep_for(milliseconds(200));

    // ========================================================================
    // 依次运行选中的演示
    // ========================================================================
    const bool all = (mode == "all");
    if (all || mode == "sync")
    {
        DemoSync(addr);
    }
    if (all || mode == "json")
    {
        DemoJson(addr);
    }
    if (all || mode == "missing")
    {
        DemoMissing(addr);
    }
    if (all || mode == "timeout")
    {
        DemoTimeout(addr, listener);
    }
    if (all || mode == "async")
    {
        DemoFireAndForget(addr, listener);
    }
    if (all || mode == "callback")
    {
        DemoCallback(addr, listener);
    }
    if (all || mode == "future")
    {
        DemoFuture(addr, listener);
    }
    if (all || mode == "pubsub")
    {
        DemoPubSub(addr, listener);
    }
    if (!all && mode != "sync" && mode != "json" && mode != "missing" && mode != "timeout" &&
        mode != "async" && mode != "callback" && mode != "future" && mode != "pubsub")
    {
        std::fprintf(stderr, "unknown mode: %s\n", mode.c_str());
        (void) framework.Shutdown();
        return 2;
    }

    // 给异步投递（事件/即发即弃响应）留一点打印时间，然后正常关闭。
    std::this_thread::sleep_for(milliseconds(500));
    (void) framework.Shutdown();
    std::printf("\nclient done\n");
    return 0;
}
