/**
 * @file metrics.cpp
 * @brief 运行指标快照采集与回调式导出实现。
 * @author Nick
 * @date 2026/12/10
 */

#include "tyke/core/metrics.h"

#include <chrono>
#include <mutex>

#include "tyke/common/log_def.h"
#include "tyke/component/thread_pool.h"
#include "tyke/core/request_stub.h"
#include "tyke/common/transport_hook.h"

namespace tyke
{
    namespace
    {
        std::mutex g_metrics_sink_mutex;
        MetricsSink g_metrics_sink;

        uint64_t NowUnixMs()
        {
            return static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::system_clock::now().time_since_epoch())
                    .count());
        }
    } // namespace

    MetricsSnapshot CollectMetrics()
    {
        MetricsSnapshot snapshot;
        snapshot.timestamp_ms = NowUnixMs();

        // 每个子系统独立 try：某一个采集失败（例如宿主替换了实现）不应该
        // 让整份快照归零。指标是诊断手段，自身绝不能成为故障源。
        try
        {
            // 一次 GetMetrics() 同时取累计量与瞬时量。
            //
            // 池在未 Init 时 GetMetrics() 仍返回一份快照（metrics_ 是成员，
            // 不是空指针），因此这里无需判断"是否已启动"。
            const auto pool          = GetGlobalThreadPool().GetMetrics();
            snapshot.tasks_submitted = pool.total_tasks_submitted;
            snapshot.tasks_completed = pool.total_tasks_completed;
            snapshot.tasks_dropped   = pool.total_tasks_dropped;
            snapshot.tasks_timeout   = pool.total_tasks_timeout;
            snapshot.queue_size      = pool.current_queue_size;
            snapshot.active_workers  = pool.current_active_workers;
            snapshot.idle_workers    = pool.current_idle_workers;
            snapshot.peak_queue_size = pool.peak_queue_size;
        }
        catch (...)
        {
            // 指标快照是尽力而为：线程池指标拿不到时保留默认值，绝不能
            // 让指标采集把调用方拖进异常。
            (void) 0;
        }

        try
        {
            // 经 common 的传输钩子取值：指标层不引用 IpcServer 类型。
            snapshot.connected_clients = TransportConnectedClients();
        }
        catch (...)
        {
            snapshot.connected_clients = 0;
        }

        try
        {
            snapshot.pending_stubs = static_cast<int64_t>(stub::PendingCount());
        }
        catch (...)
        {
            snapshot.pending_stubs = 0;
        }

        return snapshot;
    }

    void SetMetricsSink(MetricsSink sink)
    {
        std::lock_guard<std::mutex> lock(g_metrics_sink_mutex);
        g_metrics_sink = std::move(sink);
    }

    MetricsSink GetMetricsSink()
    {
        std::lock_guard<std::mutex> lock(g_metrics_sink_mutex);
        return g_metrics_sink;
    }

    void EmitMetrics()
    {
        // 先在锁外拷贝回调：宿主在 sink 里反手调 SetMetricsSink 是合法用法，
        // 持锁调用会自死锁。拷贝代价是一个 std::function（通常只有一次分配）。
        MetricsSink sink;
        {
            std::lock_guard<std::mutex> lock(g_metrics_sink_mutex);
            sink = g_metrics_sink;
        }
        if (!sink)
        {
            return;
        }
        const auto snapshot = CollectMetrics();
        try
        {
            sink(snapshot);
        }
        catch (...)
        {
            // sink 是宿主代码：它抛异常不能把框架的后台任务打挂。
            LOG_ERROR("Metrics sink threw an exception; snapshot dropped");
        }
    }
} // namespace tyke
