/**
 * @file framework.h
 * @brief 框架主类声明。提供框架初始化、启动、停止及路由获取等生命周期管理接口。
 * @author Nick
 * @date 2026/04/19
 */

#pragma once

#include "tyke/common/tyke_export.h"

#include <atomic>
#include <memory>
#include <string>

#include "tyke/component/timing_wheel.h"
#include "tyke/ipc/ipc_server.h"
#include "tyke/core/request_router.h"
#include "tyke/core/response_router.h"

namespace tyke
{
    /**
     * @brief 框架启动选项
     *
     * - `allow_non_uuid_name = true` 时接受任意合法服务名（规则同 IpcServer）。
     *
     * @note 本框架刻意**不支持**"一个进程多个监听地址"：`Framework::Server()`
     *       固定返回进程级 `GetGlobalIpcServer()`（与 Go 侧同一模型）。
     *       一个自持 IpcServer 的开关只隔离 IpcServer 而不隔离线程池/时间轮/
     *       日志，多实例时任一 `Shutdown()` 就会把其余实例的依赖停掉。
     *       需要多个地址时请用独立的 `IpcServer` 实例直接管理（不经 Framework）。
     */
    struct FrameworkOptions
    {
        /// @brief 允许非 UUID 的监听名
        bool allow_non_uuid_name = false;

        /// @brief 服务端参数，透传给全局 IpcServer。
        ServerOptions server_options;
    };

    /** @brief 框架主类。提供初始化、启动、停止和路由获取接口。 */
    class TYKE_API Framework
    {
    public:
        Framework();

        ~Framework();

        /** @brief 设置线程池工作线程数。 */
        Framework &SetThreadPoolCount(uint32_t thread_pool_count);

        /** @brief 配置日志输出路径、级别、文件大小和数量。 */
        Framework &SetLogConfig(const std::string &log_path, const std::string &log_level, uint32_t file_size_mb,
                                uint32_t file_count);

        /** @brief 设置启动选项，须在 Start() 之前调用。 */
        Framework &SetOptions(const FrameworkOptions &options);

        /** @brief 获取当前启动选项。 */
        [[nodiscard]] FrameworkOptions GetOptions() const { return options_; }

        /**
         * @brief 启动框架，绑定 IPC 监听名。
         *
         * @param listen_uuid 监听名。默认必须是合法 UUID；若
         *        `FrameworkOptions::allow_non_uuid_name` 为 true，则接受任意
         *        合法 IPC 服务名（`[A-Za-z0-9_-]{1,64}`）。
         */
        /// @note 重复调用（已启动）返回错误而不是静默成功；线程池/时间轮等
        ///       全局子系统不会被二次初始化。
        [[nodiscard]] BoolResult Start(std::string_view listen_uuid);

        /**
         * @brief 安全关闭框架，释放所有资源。
         *
         * @return 成功返回 true（本次完成了关闭）；失败携带错误信息：
         *         - "framework already stopped"：已经关闭过（幂等，可安全忽略）；
         *         - "shutdown refused: …"：在框架工作线程回调里调用，被拒绝。
         *
         * @note 在业务处理器 / 定时器回调 / 取消回调里**不能**同步关闭：
         *       关闭会 join 当前线程所属的线程池，形成自我死锁。这种调用
         *       会被拒绝并记一条 ERROR 日志。
         */
        [[nodiscard]] BoolResult Shutdown();

        /**
         * @brief 获取进程级 IpcServer
         *
         * 固定返回 `GetGlobalIpcServer()`——一个进程只有一个 IPC 服务端，
         * 多监听地址需要绕过 Framework 直接管理独立 `IpcServer`（见
         * `FrameworkOptions` 的说明）。
         */
        [[nodiscard]] IpcServer &Server();

        /**
         * @brief 存活状态：`Start()` 成功且尚未 `Shutdown()`
         *
         * 对应健康检查里的 **liveness**：进程没退出、框架没被关掉。
         * 它不保证 IPC 服务端一定可以接受连接（见 `IsReady()`）。
         */
        [[nodiscard]] bool IsRunning() const noexcept
        {
            return running_.load(std::memory_order_acquire);
        }

        /**
         * @brief 就绪状态：框架运行中且 IPC 服务端确实在监听
         *
         * 对应健康检查里的 **readiness**：此时可以对端发起请求。
         * `false` 的典型原因：尚未 `Start()`、已 `Shutdown()`、`Start()` 失败
         * 后回滚、或服务端被外部直接 `Stop()` 掉。
         *
         * @note 这是进程内自检，不发起真实请求。要确认端到端可用，请从客户端
         *       真发一条请求（例如 ping 一条固定路由）。
         */
        [[nodiscard]] bool IsReady() const;

        /** @brief 获取全局请求路由器单例。 */
        static RequestRouter &GetRequestRouter();

        /** @brief 获取全局响应路由器单例。 */
        static ResponseRouter &GetResponseRouter();

    private:
        uint32_t thread_pool_count_ = 0;
        std::string log_path_;
        std::string log_level_ = "info";
        uint32_t file_size_mb_ = 1024;
        uint32_t file_count_   = 5;
        FrameworkOptions options_;
        std::atomic<TimerId> cleanup_timer_id_{TimingWheel::kInvalidTimerId};
        /// @brief 指标推送定时器（仅在注册了 MetricsSink 时才存在）。
        std::atomic<TimerId> metrics_timer_id_{TimingWheel::kInvalidTimerId};
        std::atomic<bool> shutdown_{false}; ///< 防重入标志，避免静态析构期间二次调用导致崩溃
        /// @brief 是否已启动（防重复 Start）。
        std::atomic<bool> running_{false};
    };


    /**
     * @brief 获取进程级框架单例。
     *
     * 单例采用“故意泄漏”的静态存储，避免进程退出阶段静态析构顺序问题
     * 导致 IPC 服务端/线程池在日志系统之后析构（见 Shutdown 的注释）。
     */
    TYKE_API Framework &App();
} // namespace tyke
