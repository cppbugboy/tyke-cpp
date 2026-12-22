/**
 * @file main.cpp
 * @brief 完整功能服务端示例：Framework + 路由 + 过滤器 + 发布/订阅 + 主动推送。
 *
 * ============================================================================
 * 这个示例想说明什么
 * ============================================================================
 * 1. `Framework` 的启动/关闭顺序（线程池 → 时间轮 → 服务端 → 日志）。
 * 2. 请求路由：按前缀分组注册处理器，分组上的过滤器会作用到所有子路由。
 * 3. 过滤器链是"洋葱模型"：先按注册顺序执行 Before，处理器执行完后再按
 *    相反顺序执行 After。
 * 4. 处理器如何读请求、写响应（状态码 + 内容类型 + 内容）。
 * 5. 服务端主动向连接推送（`SendToClient`），以及连接/断开回调。
 * 6. 健康检查：`IsRunning()`（存活）与 `IsReady()`（就绪）的区别，以及
 *    把健康状态与指标一起输出的写法（见「5. 健康检查」一节）。
 *
 * ============================================================================
 * 运行方式
 * ============================================================================
 *   终端 A： tyke_server -addr tyke_demo_server
 *   终端 B： tyke_client -addr tyke_demo_server -listener tyke_demo_client
 *
 * 服务端本身没有交互逻辑，它只是监听并响应；Ctrl+C 退出。
 */

#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "tyke/tyke.h"
#include "args.h"

using namespace tyke;
using namespace std::chrono;

namespace
{
    constexpr const char *kDefaultAddr = "tyke_demo_server";

    // ========================================================================
    // 1. 过滤器：在处理器前后插入逻辑
    // ========================================================================
    //
    // 过滤器挂在分组上，对该分组及其所有子路由生效。
    // Before 返回 false 会中断整条链（处理器也不会执行）。

    /// 在处理器前后各打一行日志，便于在输出里看到洋葱模型的执行顺序。
    class LogFilter final : public RequestFilter
    {
    public:
        bool Before(const Request &request, Response &) override
        {
            std::printf("[filter:before] route=%s msg_uuid=%s\n", request.GetRoute().c_str(),
                        request.GetMsgUuid().c_str());
            return true;
        }

        bool After(const Request &request, Response &response) override
        {
            StatusCode status = StatusCode::kNone;
            std::string reason;
            response.GetResult(status, reason);
            std::printf("[filter:after]  route=%s status=%s reason=%s\n", request.GetRoute().c_str(),
                        StatusCodeName(status), reason.c_str());
            return true;
        }
    };

    /// 把请求里的自定义元数据 `trace_id` 带到响应里，演示元数据透传。
    ///
    /// 元数据是协议规定的 JSON 字段（headers），业务可以用它传递链路追踪 id、
    /// 租户、灰度标记等框架本身不关心的信息。
    class TraceIdFilter final : public RequestFilter
    {
    public:
        bool Before(const Request &request, Response &response) override
        {
            if (const auto trace = request.GetMetadata("trace_id"); trace.has_value())
            {
                (void) response.AddMetadata("trace_id", *trace);
            }
            return true;
        }

        bool After(const Request &, Response &) override { return true; }
    };

    /// 响应路由上的过滤器：对"异步响应"做统一记录。
    class ResponseLogFilter final : public ResponseFilter
    {
    public:
        bool Before(const Response &response) override
        {
            StatusCode status = StatusCode::kNone;
            std::string reason;
            response.GetResult(status, reason);
            std::printf("[response-filter] route=%s status=%s\n", response.GetRoute().c_str(),
                        StatusCodeName(status));
            return true;
        }

        bool After(const Response &) override { return true; }
    };

    // ========================================================================
    // 2. 处理器：读请求 → 写响应
    // ========================================================================

    /// 原样回显内容。最简单的处理器形态：`void (const Request&, Response&)`。
    void HandleEcho(const Request &request, Response &response)
    {
        std::string content_type;
        std::vector<uint8_t> content;
        request.GetContent(content_type, content);
        response.SetResult(StatusCode::kSuccess, "echo").SetContent(ContentType::kText, content);
    }

    /// JSON 回显：校验内容类型，并把收到的 JSON 包一层结构返回。
    void HandleJson(const Request &request, Response &response)
    {
        std::string content_type;
        std::string content;
        request.GetContent(content_type, content);
        if (content_type != "json")
        {
            // 状态码是协议的一部分，客户端据此判断"该重试 / 该改参数 / 该放弃"。
            response.SetResult(StatusCode::kContentError, "content type must be json");
            return;
        }
        response.SetResult(StatusCode::kSuccess, "ok")
            .SetContent(ContentType::kJson, std::string(R"({"received":)") + content + "}");
    }

    /// 慢处理器：故意超过请求超时。
    ///
    /// 框架在请求超时后会**主动**回一条 kTimeout 响应（客户端因此不会干等）。
    /// 注意：客户端若用同步 Send，并用同一个超时值等待，会先于服务端超时返回，
    /// 所以演示超时要用异步+回调（见客户端示例的 timeout 模式）。
    void HandleSlow(const Request &, Response &response)
    {
        std::this_thread::sleep_for(milliseconds(1500));
        response.SetResult(StatusCode::kSuccess, "slow done").SetContent(ContentType::kText, std::string("slow done"));
    }

    /// 异步请求的处理器。响应由框架按 `async_uuid` 投递回调用方。
    void HandleAsync(const Request &request, Response &response)
    {
        std::string content_type;
        std::vector<uint8_t> content;
        request.GetContent(content_type, content);
        response.SetResult(StatusCode::kSuccess, "async ok").SetContent(ContentType::kText, content);
    }

    /// 演示 `kInvalidArgument`：内容非空但缺少必需的 JSON 字段。
    ///
    /// 这类失败是**调用方参数错误**，重试同样的请求只会得到同样的结果，
    /// 因此用不可重试的 `kInvalidArgument`，而不是 `kFailure` 或可重试类状态码。
    /// 客户端据此可以直接报错给用户，而不是盲目重试。
    void HandleValidate(const Request &request, Response &response)
    {
        std::string content_type;
        std::string content;
        request.GetContent(content_type, content);

        // 极简校验：内容必须是非空 JSON，且包含 "user" 字段。
        if (content.empty())
        {
            response.SetResult(StatusCode::kInvalidArgument, "empty body: user is required");
            return;
        }
        if (content.find("\"user\"") == std::string::npos)
        {
            response.SetResult(StatusCode::kInvalidArgument, "missing required field: user");
            return;
        }
        response.SetResult(StatusCode::kSuccess, "ok").SetContent(ContentType::kJson, std::string(R"({"ok":true})"));
    }

    /// 演示 `kAccessDenied`：缺少调用方身份凭据时拒绝。
    ///
    /// 权限判断属于**业务策略**（框架不做认证），因此这个状态码由业务处理器
    /// 产出。它不可重试——同样的请求再发一次仍然会被拒绝。
    void HandleSecure(const Request &request, Response &response)
    {
        if (const auto token = request.GetMetadata("auth_token");
            !token.has_value() || std::get_if<std::string>(&*token) == nullptr)
        {
            response.SetResult(StatusCode::kAccessDenied, "missing auth_token");
            return;
        }
        response.SetResult(StatusCode::kSuccess, "ok").SetContent(ContentType::kText, std::string("welcome"));
    }

    /// 演示 `kNotSupported`：当前部署未启用该能力。
    ///
    /// 与 `kRouteError` 的区别：路由存在、参数也合法，只是这个构建没有实现它。
    /// 客户端应据此走降级路径，不要重试。
    void HandleBeta(const Request &, Response &response)
    {
        response.SetResult(StatusCode::kNotSupported, "beta feature is not enabled in this build");
    }

    /// 订阅确认。
    ///
    /// 订阅表由框架维护（`kSubscribe` 由 data_handler 直接处理），业务侧通常
    /// 只需要在**自定义路由**上做额外记录；这里演示"订阅时打印出订阅者"。
    void HandleSubscribe(const Request &request, Response &response)
    {
        std::printf("[pubsub] subscriber=%s topic=%s\n", request.GetAsyncUuid().c_str(), request.GetTopic().c_str());
        response.SetResult(StatusCode::kSuccess, "ok");
    }

    // ========================================================================
    // 3. 路由注册
    // ========================================================================

    void RegisterRoutes()
    {
        // 路由是"前缀树 + 处理器"：
        //   /api/demo/echo → 分组 /api → 子分组 /demo → 处理器 /echo
        auto root = Framework::GetRequestRouter().GetRoot();

        // /api 下所有路由都带 trace_id 透传。
        auto api = root->AddSubGroup("/api");
        api->AddFilter(std::make_shared<TraceIdFilter>());

        // /api/demo 下所有路由都打请求日志。
        auto demo = api->AddSubGroup("/demo");
        demo->AddFilter(std::make_shared<LogFilter>());
        demo->AddRouteHandler("/echo", HandleEcho);
        demo->AddRouteHandler("/json", HandleJson);
        demo->AddRouteHandler("/slow", HandleSlow);
        demo->AddRouteHandler("/async", HandleAsync);
        demo->AddRouteHandler("/validate", HandleValidate);
        demo->AddRouteHandler("/secure", HandleSecure);
        demo->AddRouteHandler("/beta", HandleBeta);

        // 发布/订阅相关的业务路由（框架也会直接处理 kSubscribe/kPublish；
        // 这里用路由处理器演示"业务想自己记录订阅/发布时该怎么做"）。
        auto topic = root->AddSubGroup("/topic");
        topic->AddRouteHandler("/subscribe", HandleSubscribe);
        topic->AddRouteHandler("/publish", HandleEcho);

        // 响应路由器：异步响应（kResponseAsync）按路由分发到业务处理器。
        auto response_root = Framework::GetResponseRouter().GetRoot();
        response_root->AddFilter(std::make_shared<ResponseLogFilter>());
        response_root->AddSubGroup("/api")->AddSubGroup("/demo")->AddRouteHandler("/echo",
                                                                                  [](const Response &response) {
                                                                                      StatusCode status = StatusCode::kNone;
                                                                                      std::string reason;
                                                                                      response.GetResult(status, reason);
                                                                                      std::printf("[response-handler] route=%s status=%s reason=%s\n",
                                                                                                  response.GetRoute().c_str(), StatusCodeName(status),
                                                                                                  reason.c_str());
                                                                                  });
    }

    // ========================================================================
    // 4. 连接回调与主动推送
    // ========================================================================

    /// 记录最近一个连上的 ClientId，供后台线程主动推送。
    ///
    /// `SendToClient` 只认 ClientId；真实业务里通常维护"会话 → ClientId"的映射，
    /// 这里用一个原子变量把示例压到最小。
    std::atomic<ClientId> g_last_client{0};

    void InstallConnectionCallbacks(Framework &framework)
    {
        framework.Server().SetConnectedCallback(
            [](const ClientId id) {
                g_last_client.store(id);
                std::printf("[conn] connected id=%llu\n", static_cast<unsigned long long>(id));
            });
        framework.Server().SetDisconnectedCallback(
            [](const ClientId id) {
                std::printf("[conn] disconnected id=%llu\n", static_cast<unsigned long long>(id));
                // 注意：断开回调在 IPC 线程上执行，不要在这里做长时间阻塞操作。
            });
    }

    // ========================================================================
    // 5. 健康检查：存活（liveness）与就绪（readiness）
    // ========================================================================
    //
    // 两者的区别在运维侧很关键：
    //   IsRunning()  进程没退出、框架没被关掉 → 存活探针失败时应"重启进程"
    //   IsReady()    框架在跑 **且** IPC 服务端确实在监听 → 就绪探针失败时
    //                应"暂时摘掉流量"，不要重启
    //
    // 典型坑：只暴露一个 "ok" 接口，把"服务端还没起来"也报成健康，
    // 结果发布时流量打到还没监听完的实例上。
    //
    // 判据本身由 Framework::IsRunning() / IsReady() 提供；这里把它与
    // 连接数、待处理存根数、业务队列深度一起打印，方便对照观察。

    /// 打印一行健康快照。生产环境里通常由一个 HTTP 端点调用它。
    void PrintHealth(Framework &framework)
    {
        // 连接数经 common 的传输钩子读取（进程内唯一服务端），无需再传实例。
        const auto snapshot = CollectMetrics();
        std::printf("[health] liveness=%s readiness=%s connected=%lld pending_stubs=%lld queue=%d\n",
                    framework.IsRunning() ? "UP" : "DOWN", framework.IsReady() ? "UP" : "DOWN",
                    static_cast<long long>(snapshot.connected_clients),
                    static_cast<long long>(snapshot.pending_stubs), snapshot.queue_size);
        std::fflush(stdout);
    }

    /// 后台线程：每 5 秒打印一次健康快照。
    ///
    /// 真实部署里这一步通常由 HTTP 端点或守护脚本完成（systemd 的
    /// ExecStartPost / k8s 的 readinessProbe）；示例用定时打印代替，
    /// 目的是让"有哪些状态可查、怎么判"一眼可见。
    void StartHealthPrinter(Framework &framework, std::atomic<bool> &stop)
    {
        std::thread(
            [&framework, &stop]() {
                while (!stop.load())
                {
                    std::this_thread::sleep_for(seconds(5));
                    if (!stop.load())
                    {
                        PrintHealth(framework);
                    }
                }
            })
            .detach();
    }

    /// 后台线程：每 2 秒向最近连上的客户端推一条消息。
    ///
    /// 推送是"服务端主动发"的典型场景（配置变更通知、进度上报等），
    /// 与请求-响应无关，客户端无需先发请求。
    void StartServerPush(Framework &framework, std::atomic<bool> &stop)
    {
        std::thread(
            [&framework, &stop]() {
                while (!stop.load())
                {
                    std::this_thread::sleep_for(seconds(2));
                    const ClientId id = g_last_client.load();
                    if (id == 0)
                    {
                        continue;
                    }
                    const std::vector<uint8_t> payload{'p', 'u', 's', 'h'};
                    // Framework::Server() 就是进程级 IPC 服务端（一个进程只有一个）。
                    if (const auto sent = framework.Server().SendToClient(id, payload); !sent)
                    {
                        std::printf("[push] failed: %s\n", sent.error().message().c_str());
                    }
                }
            })
            .detach();
    }
} // namespace

int main(int const argc, char **argv)
{
    const tyke_example::Args args(argc, argv);
    const std::string addr = args.Get("-addr", kDefaultAddr);

    // ========================================================================
    // 启动 Framework
    // ========================================================================
    auto &framework = App();

    FrameworkOptions options;
    // 默认只接受 36 字符 UUID 作为监听名；示例用可读名字，需要显式放开。
    options.allow_non_uuid_name = true;
    framework.SetOptions(options);

    framework.SetThreadPoolCount(4);                       // 业务处理器线程数
    framework.SetLogConfig("./server.log", "info", 16, 2); // 16MB × 2 个文件轮转

    if (const auto started = framework.Start(addr); !started)
    {
        std::fprintf(stderr, "start failed: %s\n", started.error().message().c_str());
        return 1;
    }

    // 路由必须在 Start 之后注册也可以，但建议放在启动前后尽早注册，
    // 避免第一条请求到达时路由表还是空的。
    RegisterRoutes();

    // 事件处理器（发布/订阅）。按 topic 注册的处理器优先，全局处理器兜底。
    data_handler::SetGlobalEventHandler(
        [](const std::string &topic, const std::vector<uint8_t> &content) {
            std::printf("[event:global] topic=%s size=%zu\n", topic.c_str(), content.size());
        });

    InstallConnectionCallbacks(framework);

    std::atomic<bool> push_stop{false};
    StartServerPush(framework, push_stop);
    StartHealthPrinter(framework, push_stop);

    // 启动完成后立刻打印一次，确认 readiness 已经为真。
    PrintHealth(framework);

    // 版本信息：排障时第一个要回答的问题就是"这个进程跑的是哪个版本"。
    std::printf("tyke %s (protocol v%u)\n", VersionString(), kProtocolVersion);
    std::printf("server listening on \"%s\"\n", addr.c_str());
    std::printf("Ctrl+C to stop\n");
    std::fflush(stdout);

    // ========================================================================
    // 等待退出，然后**按固定顺序**关闭
    // ========================================================================
    tyke_example::InstallStopHandler();
    tyke_example::WaitForStop();

    push_stop.store(true);
    // Shutdown 会依次：取消定时器 → 停时间轮 → 停线程池 → 停服务端 → 关连接池 → 停日志。
    //
    // 返回值是结果类型：成功为 true；"已经关闭过"与"在工作线程回调里被拒绝"
    // 都以错误形式返回，示例只把它们打印出来。
    if (const auto stopped = framework.Shutdown(); !stopped)
    {
        std::printf("shutdown returned: %s\n", stopped.error().message().c_str());
    }
    std::printf("server stopped\n");
    return 0;
}
