/**
 * @file framework.cpp
 * @brief Tyke 框架主入口实现。负责线程池、时间轮、IPC 服务端和日志系统的生命周期管理。
 * @author Nick
 * @date 2026/04/20
 */

#include "tyke/core/framework.h"

#include "tyke/common/log_def.h"
#include "tyke/common/tyke_def.h"
#include "tyke/common/tyke_utils.h"
#include "tyke/component/thread_pool.h"
#include "tyke/component/timing_wheel.h"
#include "tyke/core/data_handler.h"
#include "tyke/core/log_config.h"
#include "tyke/core/metrics.h"
#include "tyke/core/pubsub.h"
#include "tyke/core/request_stub.h"
#include "tyke/ipc/connection_pool_factory.h"

namespace tyke
{
    /** @brief 设置线程池数量，在 Start() 前调用。默认检测硬件并发数。 */
    Framework &Framework::SetThreadPoolCount(const uint32_t thread_pool_count)
    {
        thread_pool_count_ = thread_pool_count;
        return *this;
    }

    /** @brief 配置日志系统路径、级别、文件大小和数量，立即初始化日志。 */
    Framework &Framework::SetLogConfig(const std::string &log_path, const std::string &log_level,
                                       const uint32_t file_size_mb, const uint32_t file_count)
    {
        log_path_     = log_path;
        log_level_    = log_level;
        file_size_mb_ = file_size_mb;
        file_count_   = file_count;
        if (!GetGlobalLogConfig().InitWithOptions(log_path_, log_level_, file_size_mb_, file_count_,
                                                  LogInitOptions{}))
        {
            fmt::print("Tyke framework initialization failed: {}", log_path_);
        }
        return *this;
    }

    /**
     * @brief 启动框架：初始化线程池、时间轮、注册 stub 清理任务、启动 IPC 服务端。
     *
     * @param listen_uuid 服务端监听 UUID，格式必须为合法的 36 字符 UUID。
     * @note 若日志未初始化则使用默认配置（临时目录下的 tyke.log）。
     * @note 线程池数量为 0 时自动检测硬件并发数，检测失败则默认为 4。
     * @return 成功返回 true，失败返回错误信息。
     */
    BoolResult Framework::Start(std::string_view listen_uuid)
    {
        // 启动守卫：重复 Start 会二次注册清理定时器（旧 id 被覆盖、任务泄漏）、
        // 覆盖 IpcServer 回调，因此必须在任何副作用之前拒绝。
        // 用 CAS 保证并发 Start 只有一个成功。
        if (running_.exchange(true))
        {
            return Status::Err("framework already started");
        }
        struct RunningGuard
        {
            std::atomic<bool> &flag;
            bool committed = false;
            ~RunningGuard()
            {
                if (!committed)
                {
                    flag.store(false, std::memory_order_release);
                }
            }
        } running_guard{running_};

        // 支持 Start→Shutdown→Start。
        shutdown_.store(false, std::memory_order_release);

        // 默认仍要求 UUID显式允许时接受任意合法服务名。
        if (options_.allow_non_uuid_name)
        {
            if (std::string detail; utils::ValidateServerName(listen_uuid, &detail) !=
                                    utils::ServerNameError::kOk)
            {
                return Status::Err("listen name is invalid: " + detail);
            }
        }
        else if (!utils::IsValidUUID(listen_uuid))
        {
            return Status::Err(
                "uuid is invalid (set FrameworkOptions::allow_non_uuid_name to use a plain service name)");
        }

        if (!GetGlobalLogConfig().IsInitialized())
        {
            if (!GetGlobalLogConfig().InitWithOptions(
                    log_path_.empty() ? utils::GetTempDir() + "/tyke.log" : log_path_,
                    log_level_, file_size_mb_, file_count_, LogInitOptions{}))
            {
                fmt::print("Tyke framework start failed: {}", log_path_);
                // 注意：不能 return false —— BoolResult 为 expected<bool,string>，
                // `return false` 会构造 has_value()==true、value==false 的"成功"值，
                // 调用方 `if (auto r = Start(...))` 会误判启动成功。
                return Status::Err("log init failed: " + std::string(log_path_));
            }
        }

        LOG_INFO("Tyke framework starting, listen_uuid={}", listen_uuid);

        // 初始化线程池
        unsigned int thread_pool_count = thread_pool_count_;
        if (thread_pool_count == 0)
        {
            thread_pool_count = std::thread::hardware_concurrency();
        }
        if (thread_pool_count == 0)
        {
            thread_pool_count = 4;
        }
        GetGlobalThreadPool().Init(thread_pool_count);
        LOG_DEBUG("Thread pool initialized with {} threads", thread_pool_count);

        // 初始化时间轮
        GetGlobalTimingWheel().Init();

        // 注册周期性超时清理任务，间隔为默认 stub 超时的 1/4
        const uint32_t cleanup_interval_ms = kDefaultStubTimeoutMs / 4;
        const auto timer_id                = GetGlobalTimingWheel().AddRepeatedTask(cleanup_interval_ms, cleanup_interval_ms,
                                                                                    []() {
                                                                         stub::CleanupExpiredFuncs();
                                                                         stub::CleanupExpiredFutures();
                                                                     });
        cleanup_timer_id_.store(timer_id, std::memory_order_release);
        LOG_DEBUG("Stub cleanup task registered, interval={}ms, timer_id={}", cleanup_interval_ms, timer_id);

        // 指标推送：仅在宿主注册了 sink 时才挂后台任务，未注册时零开销。
        // 连接数经 common 的传输钩子读取，因此这里不需要捕获服务端指针。
        if (GetMetricsSink())
        {
            const auto metrics_timer = GetGlobalTimingWheel().AddRepeatedTask(
                kMetricsIntervalMs, kMetricsIntervalMs, []() {
                    EmitMetrics();
                });
            metrics_timer_id_.store(metrics_timer, std::memory_order_release);
            LOG_DEBUG("Metrics push task registered, interval={}ms, timer_id={}", kMetricsIntervalMs,
                      metrics_timer);
        }
        else
        {
            metrics_timer_id_.store(TimingWheel::kInvalidTimerId, std::memory_order_release);
        }

        // 启动IPC服务器
        auto &server = Server();
        server.SetOptions(options_.server_options);
        // 连接断开时回收该连接遗留的 stub 条目（promise/回调闭包）。
        server.SetDisconnectedCallback([](const ClientId client_id) {
            size_t reclaimed    = 0;
            size_t unsubscribed = 0;
            try
            {
                reclaimed = stub::DeleteByOwner(client_id);
            }
            catch (...)
            {
                LOG_WARN("Stub reclaim failed during disconnect, client_id={}", client_id);
            }
            try
            {
                unsubscribed = pubsub::GetGlobalPubSub().UnsubscribeAll(
                    static_cast<pubsub::SubscriberOwner>(client_id));
            }
            catch (...)
            {
                LOG_WARN("Subscription reclaim failed during disconnect, client_id={}", client_id);
            }
            if (reclaimed > 0 || unsubscribed > 0)
            {
                LOG_INFO("Client {} disconnected: reclaimed {} stub entries, {} subscriptions",
                         client_id, reclaimed, unsubscribed);
            }
        });
        // 背压回复：队列超限时由 ipc 层把原始消息交回来，这里回一条
        // StatusCode::kOverloaded，让对端知道"过载可重试"而非"服务端故障"。
        auto *server_for_overload = &server;
        server.SetOverloadCallback(
            [server_for_overload](const ClientId client_id, const std::vector<uint8_t> &raw_msg) {
                data_handler::ReplyOverloaded(
                    client_id, raw_msg,
                    [server_for_overload](const ClientId id, const std::vector<uint8_t> &bytes) -> bool {
                        return server_for_overload->SendToClient(id, bytes).ok();
                    });
            });

        if (auto start_result = server.Start(listen_uuid, data_handler::DataCallback); !start_result)
        {
            LOG_ERROR("IPC server start failed: {}", start_result.error());
            // 启动失败时必须回滚已经启动的子系统。
            const auto timer = cleanup_timer_id_.load(std::memory_order_acquire);
            if (timer != TimingWheel::kInvalidTimerId)
            {
                GetGlobalTimingWheel().CancelTask(timer);
                cleanup_timer_id_.store(TimingWheel::kInvalidTimerId, std::memory_order_release);
            }
            GetGlobalTimingWheel().Stop();
            // 启动失败回滚：此时还没有业务任务，直接停池即可，不必等排空。
            GetGlobalThreadPool().StopWithoutDrain();
            return Status::Err("ipc server start failed: " + start_result.error().message());
        }

        LOG_INFO("Tyke framework started successfully");
        running_guard.committed = true;
        return Status::Ok();
    }

    RequestRouter &Framework::GetRequestRouter()
    {
        return GetGlobalRequestRouter();
    }

    ResponseRouter &Framework::GetResponseRouter()
    {
        return GetGlobalResponseRouter();
    }

    Framework::Framework()
    {
    }

    Framework::~Framework()
    {
        (void) Shutdown();
    }

    /**
     * @brief 关闭框架所有子系统。
     *
     * 关闭顺序至关重要：
     * 1. 先取消 stub 清理定时器
     * 2. 停时间轮（取消定时回调，停止 tick 线程）
     * 3. 停线程池（等待所有任务完成，确保不再有任务访问 IPC 服务端）
     * 4. 停 IPC 服务端（此时所有使用者已退出）
     * 5. 日志系统最后关闭（保证前面步骤的日志能正常输出）
     *
     * @warning 关闭顺序不可随意调整，否则可能产生 use-after-free 或日志丢失。
     */
    BoolResult Framework::Shutdown()
    {
        if (shutdown_.exchange(true))
        {
            // 幂等：已经关闭过。
            return Status::Err("framework already stopped");
        }

        // 在工作线程回调里同步关闭会 join 当前线程所属的线程池 → 自我死锁。
        // 拒绝并回滚 shutdown_，让调用方能在回调之外重试。
        if (GetGlobalThreadPool().IsInsideTaskCallback())
        {
            shutdown_.store(false, std::memory_order_release);
            LOG_ERROR("Framework::Shutdown called from a framework task callback; "
                      "refusing to deadlock. Call Shutdown() outside the callback.");
            return Status::Err("shutdown refused: called from a framework task callback");
        }

        LOG_INFO("Tyke framework shutting down");

        const auto cleanup_timer_id = cleanup_timer_id_.load(std::memory_order_acquire);
        if (cleanup_timer_id != TimingWheel::kInvalidTimerId)
        {
            GetGlobalTimingWheel().CancelTask(cleanup_timer_id);
            cleanup_timer_id_.store(TimingWheel::kInvalidTimerId, std::memory_order_release);
        }

        const auto metrics_timer_id = metrics_timer_id_.load(std::memory_order_acquire);
        if (metrics_timer_id != TimingWheel::kInvalidTimerId)
        {
            GetGlobalTimingWheel().CancelTask(metrics_timer_id);
            metrics_timer_id_.store(TimingWheel::kInvalidTimerId, std::memory_order_release);
        }

        GetGlobalTimingWheel().Stop();
        // 优雅停机：等在途任务跑完，预算与 Go 侧 `Stop(true)` 一致
        // （CoroutinePool 的 DrainTimeout 默认 5s）。
        //
        // 预算来自 ThreadPoolConfig::drain_timeout（默认 5000ms）。超时后
        // 仍未排空的任务会被丢弃并计入 total_tasks_dropped，Stop 返回 false
        // ——与 Go 侧"如实报告未排空"的语义一致。
        if (!GetGlobalThreadPool().Stop(true))
        {
            LOG_WARN("Thread pool did not drain within budget; remaining tasks were dropped");
        }
        // 一个进程只有一个 IPC 服务端：直接停全局实例。
        GetGlobalIpcServer().Stop();
        // 异步发送（SendAsync / SendBatch）按目标服务名惰性创建连接池，池里带
        // 清理线程与可能存活的空闲连接。不在这里关掉，它们会一直活到进程退出。
        // 必须放在 IPC 服务端之后：在途的 SendToClient 可能仍需池连接。
        GetGlobalConnectionPoolFactory().Shutdown();
        GetGlobalLogConfig().Stop();
        running_.store(false, std::memory_order_release);
        return Status::Ok();
    }

    /** @brief 设置启动选项，须在 Start() 之前调用。 */
    Framework &Framework::SetOptions(const FrameworkOptions &options)
    {
        options_ = options;
        return *this;
    }

    /**
     * @brief 获取进程级 IpcServer
     *
     * 一个进程只有一个 IPC 服务端（与 Go 侧 `App().Server()` 同一模型）。
     * 需要多个监听地址时用独立的 `IpcServer` 实例直接管理，不要经 Framework。
     */
    IpcServer &Framework::Server()
    {
        return GetGlobalIpcServer();
    }

    bool Framework::IsReady() const
    {
        return IsRunning() && GetGlobalIpcServer().IsListening();
    }

    /** @brief 获取全局 Framework 单例。 */
    Framework &App()
    {
        // 故意泄漏（同 GetGlobalIpcServer）。
        //
        // 函数局部 static 的析构会在进程退出阶段调用 ~Framework() → Shutdown()，
        // 而 Shutdown 会访问 TimingWheel / ThreadPool / IpcServer / LogConfig
        // 这些**其它**单例。C++ 不规定跨翻译单元的静态析构顺序，若它们先于
        // Framework 析构，Shutdown 会访问已销毁的对象。
        //
        // 让单例活到进程结束，从根上消除跨翻译单元的析构顺序依赖。
        static Framework *instance = new Framework();
        return *instance;
    }
} // namespace tyke
