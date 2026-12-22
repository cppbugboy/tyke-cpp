/**
 * @file metrics.h
 * @brief 运行指标快照与回调式导出接口。
 * @author Nick
 * @date 2026/12/10
 *
 * @section why 为什么要这一层
 *
 * 框架的指标原本分散在各子系统（`ThreadPool::GetMetrics()`、
 * `stub::PendingCount()`、`IpcServer::GetConnectedClientCount()`），宿主想接
 * Prometheus / OTLP 只能自己去各处拼装。本模块提供两件事：
 * 1. `CollectMetrics()`：把分散的指标收集成一份**平台无关、跨语言同构**的快照；
 * 2. `SetMetricsSink()`：注册回调，框架在后台按固定周期推送快照。
 *
 * 刻意**不绑定任何后端**：tyke 不知道 Prometheus / OTLP / 日志的存在，
 * 宿主在回调里决定怎么用。未注册 sink 时零开销（框架只做一个空函数判断）。
 *
 * @section symmetry 与 Go 侧对称
 *
 * 字段名与语义和 Go 侧 `core.MetricsSnapshot` 逐项对齐（见
 * `tyke-go/core/metrics.go`）。跨语言比较指标是这套框架的常规用法，
 * 字段名漂移会让对拍脚本失效。
 */

#pragma once

#include <cstdint>
#include <functional>
#include <string>

#include "tyke/common/tyke_export.h"

namespace tyke
{
    /**
     * @brief 一次运行指标快照（值语义，可安全跨线程传递）。
     *
     * 所有计数都是"自进程/本次启动以来的累计值"，只有 *QueueSize /
     * ActiveWorkers / IdleWorkers / ConnectedClients / PendingStubs 是瞬时值。
     */
    struct MetricsSnapshot
    {
        /// @brief 快照采集时刻（Unix 毫秒），便于宿主按时间序列落盘。
        uint64_t timestamp_ms = 0;

        // --- 线程池（累计） ---
        uint64_t tasks_submitted = 0; ///< 累计提交任务数
        uint64_t tasks_completed = 0; ///< 累计完成任务数
        uint64_t tasks_dropped   = 0; ///< 累计丢弃任务数（池停止时提交）
        uint64_t tasks_timeout   = 0; ///< 累计超时任务数

        // --- 线程池（瞬时） ---
        int32_t queue_size      = 0; ///< 当前队列大小
        int32_t active_workers  = 0; ///< 当前活跃工作线程数
        int32_t idle_workers    = 0; ///< 当前空闲工作线程数
        int32_t peak_queue_size = 0; ///< 队列大小峰值

        // --- IPC / 存根 ---
        int64_t connected_clients = 0; ///< 当前已建立连接数
        int64_t pending_stubs     = 0; ///< 当前等待响应的存根条目数
    };

    /** @brief 指标导出回调。宿主在其中把快照转成自家后端格式。 */
    using MetricsSink = std::function<void(const MetricsSnapshot &)>;

    /**
     * @brief 采集一份指标快照。
     *
     * 连接数通过 common 的传输钩子（`TransportConnectedClients()`）取，
     * 因此本函数**不依赖传输层类型**——core 的公开头不必知道 IpcServer 存在。
     *
     * @note 采集过程只读原子量与短临界区（线程池队列长度、存根表长度），
     *       不会阻塞业务路径；可以在任意线程调用。
     */
    TYKE_API MetricsSnapshot CollectMetrics();

    /**
     * @brief 注册指标导出回调；传入空函数取消注册。
     *
     * 注册后框架在 Start() 期间注册的后台任务会按固定周期（默认 5 秒）
     * 调用它。周期由 `kMetricsIntervalMs` 决定，不可在运行期调整——
     * 需要更细粒度时请改用 `CollectMetrics()` 自行轮询。
     */
    TYKE_API void SetMetricsSink(MetricsSink sink);

    /** @brief 返回当前注册的指标导出回调（可能为空函数）。 */
    TYKE_API MetricsSink GetMetricsSink();

    /// @brief 后台指标推送周期（毫秒）。
    constexpr uint32_t kMetricsIntervalMs = 5000;

    /**
     * @brief 把当前快照推送给已注册的 sink（未注册时是空操作）。
     *
     * 框架的后台任务调用它；宿主在自建调度器里也可以直接调用，
     * 用于"按需推送一次"（例如进程收到 SIGUSR1 时）。
     *
     */
    TYKE_API void EmitMetrics();
} // namespace tyke
