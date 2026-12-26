/**
 * @file thread_pool.cpp
 * @brief 单队列线程池实现。
 *
 * 本文件实现了 ThreadPool 类的所有成员函数，包括：
 * - 线程池的初始化与停止
 * - 工作线程的任务获取与执行（FIFO）
 * - 自动扩缩容机制
 * - 运行指标统计
 *
 * @see thread_pool.h
 * @author Nick
 * @date 2026/04/26
 * @version 2.0
 */

#include "tyke/component/thread_pool.h"

#include "tyke/common/log_def.h"
#include "tyke/common/transport_hook.h"

#include <algorithm>

namespace tyke
{
    /**
     * @brief 构造函数实现
     *
     * 创建一个未初始化的线程池实例。
     * 实际的线程创建在 Init() 或 InitWithConfig() 中进行。
     */
    ThreadPool::ThreadPool()
    {
    }

    /**
     * @brief 析构函数实现
     *
     * 自动调用 Stop(true) 确保线程池优雅停止，
     * 等待所有队列中的任务执行完成后再销毁。
     */
    ThreadPool::~ThreadPool()
    {
        Stop(true);
    }

    /**
     * @brief 使用默认配置初始化线程池
     *
     * 根据指定的线程数创建线程池，其他参数使用默认值。
     * 如果 threads 为 0，则自动检测 CPU 核心数。
     *
     * @param threads 工作线程数量
     */
    void ThreadPool::Init(size_t threads)
    {
        auto config = DefaultThreadPoolConfig();
        if (threads > 0)
        {
            config.initial_workers = threads;
            config.max_workers     = std::max(threads * 8, threads);
            config.min_workers     = threads;
        }
        InitWithConfig(config);
    }

    /**
     * @brief 使用自定义配置初始化线程池
     *
     * 根据配置参数创建工作线程，并可选地启动自动扩缩容线程。
     * 此方法只能调用一次，重复调用会被忽略。
     *
     * @param config 线程池配置参数
     */
    void ThreadPool::InitWithConfig(const ThreadPoolConfig &config)
    {
        {
            std::lock_guard<std::mutex> lock(workers_mutex_);
            if (!workers_.empty())
            {
                LOG_WARN("ThreadPool already initialized");
                return;
            }
        }

        config_ = config;
        // 指标开关固化。关闭后所有 Record*/UpdatePeakMetrics 直接返回，
        // 热路径不再取 metrics_mutex_；三个原子计数仍在维护。
        metrics_enabled_.store(config_.enable_metrics, std::memory_order_release);
        if (config_.initial_workers == 0)
        {
            const auto hw           = std::thread::hardware_concurrency();
            config_.initial_workers = hw > 0 ? hw : 4;
        }
        if (config_.max_workers == 0)
        {
            config_.max_workers = config_.initial_workers * 8;
        }
        if (config_.min_workers == 0)
        {
            config_.min_workers = 1;
        }

        // 允许 Stop() 之后重新 Init（框架 Start→Shutdown→Start 依赖它）。
        // 复位两个"运行态"标志；shutting_down_ 复位后才能再次走完整停机流程。
        stop_.store(false, std::memory_order_release);
        draining_.store(false, std::memory_order_release);
        shutting_down_.store(false, std::memory_order_release);

        StartWorkers(config_.initial_workers);

        if (config_.enable_auto_scale)
        {
            StartScalingLoop();
        }

        LOG_INFO("ThreadPool initialized with {} workers, queue capacity {}",
                 config_.initial_workers, config_.initial_queue_capacity);
    }

    /**
     * @brief 启动指定数量的工作线程
     *
     * 创建 count 个工作线程，每个线程执行 WorkerLoop()。
     *
     * @param count 要启动的线程数量
     */
    void ThreadPool::StartWorkers(size_t count)
    {
        // 扩缩容线程会并发调用本函数，必须持锁修改 workers_。
        std::lock_guard<std::mutex> lock(workers_mutex_);
        // 新线程入池时清掉可能残留的退出请求：否则刚建的线程会立刻退休，
        // 表现为"扩容无效"。
        retire_requests_.store(0, std::memory_order_release);
        for (size_t i = 0; i < count; ++i)
        {
            workers_.emplace_back(&ThreadPool::WorkerLoop, this);
        }
        // 用 fetch_add 而不是 store(workers_.size())：**已退休**的线程仍留在
        // workers_ 里（等 Stop 统一 join），用 size() 会把它们重新算进"运行中"。
        worker_count_.fetch_add(count, std::memory_order_acq_rel);
    }

    namespace
    {
        /// @brief Submit() 的 std::function 生命周期载体：执行后自删。
        void RunOwnedVoidTask(void *ctx)
        {
            auto *task = static_cast<std::function<void()> *>(ctx);
            (*task)();
            delete task;
        }
    } // namespace

    /** @brief 提交无返回值任务，见头文件注释。 */
    bool ThreadPool::Submit(std::function<void()> task)
    {
        if (!task)
            return false;
        // 一次堆分配不可避免（std::function 生命周期必须延续到执行完），
        // 但相比 Enqueue 省掉了 packaged_task + future + 包装 lambda。
        // 分析器看不到 RunOwnedVoidTask 会 delete：那是一条通过函数指针
        // 转交所有权的路径，因此整段屏蔽它的 leak 判断。
        // NOLINTBEGIN(clang-analyzer-cplusplus.NewDeleteLeaks)
        auto *owned = new std::function<void()>(std::move(task));
        if (SubmitCb(&RunOwnedVoidTask, owned) != 0)
        {
            delete owned;
            return false;
        }
        return true;
        // NOLINTEND(clang-analyzer-cplusplus.NewDeleteLeaks)
    }

    /** @brief 提交 C 回调，见头文件注释。 */
    int32_t ThreadPool::SubmitCb(void (*fn)(void *), void *ctx)
    {
        if (fn == nullptr)
            return -1;

        if (stop_.load(std::memory_order_acquire) || draining_.load(std::memory_order_acquire))
        {
            RecordTaskDropped();
            return -1;
        }

        TaskWrapper wrapper;
        wrapper.task = [fn, ctx]() {
            fn(ctx);
        };
        wrapper.enqueue_time = std::chrono::steady_clock::now();

        // 与 Enqueue 相同的背压与锁序纪律：Record* 一律在
        // queue_mutex_ 之外调用，避免 queue → metrics 的 ABBA。
        bool queue_full = false;
        {
            std::lock_guard<std::mutex> lock(queue_mutex_);
            if (QueueSizeUnlocked() >= static_cast<int32_t>(config_.initial_queue_capacity))
                queue_full = true;
            else
                queue_.push(std::move(wrapper));
        }

        if (queue_full)
        {
            RecordQueueFull();
            return -1;
        }

        queue_cv_.notify_one();
        RecordTaskSubmitted();
        return 0;
    }

    /**
     * @brief 工作线程主循环
     *
     * 每个工作线程执行此循环，不断从队列中按 FIFO 顺序获取任务并执行。
     *
     * 流程：
     * 1. 等待队列有任务或停止信号
     * 2. 从队列取出一条任务
     * 3. 执行任务并更新统计指标
     *
     * @note 使用条件变量实现高效等待，避免忙等待
     */
    void ThreadPool::WorkerLoop()
    {
        while (!stop_.load(std::memory_order_acquire))
        {
            TaskWrapper wrapper;
            bool got_task = false;

            {
                std::unique_lock<std::mutex> lock(queue_mutex_);

                idle_workers_.fetch_add(1, std::memory_order_relaxed);

                queue_cv_.wait_for(lock, std::chrono::milliseconds(100),
                                   [this]() {
                                       return stop_.load(std::memory_order_acquire) || !queue_.empty();
                                   });

                idle_workers_.fetch_sub(1, std::memory_order_relaxed);

                if (stop_.load(std::memory_order_acquire))
                {
                    break;
                }

                // 缩容：本线程被"点名"退休。先把工作线程数减回去，再退出。
                // 队列里若还有任务，其余 worker 会继续消费（它们也被 notify 过）。
                //
                // 用 CAS 而不是 `load + fetch_sub`：两个 worker 同时醒来时，
                // fetch_sub 都会"成功"（返回旧值 > 0），结果多退一个线程。
                if (retire_requests_.load(std::memory_order_acquire) > 0)
                {
                    size_t expected = retire_requests_.load(std::memory_order_acquire);
                    while (expected > 0)
                    {
                        if (retire_requests_.compare_exchange_weak(expected, expected - 1,
                                                                   std::memory_order_acq_rel,
                                                                   std::memory_order_acquire))
                        {
                            worker_count_.fetch_sub(1, std::memory_order_acq_rel);
                            lock.unlock();
                            return;
                        }
                    }
                    // 竞争失败（别的线程已消费最后一个请求）：继续正常工作。
                }

                if (!queue_.empty())
                {
                    wrapper = std::move(queue_.front());
                    queue_.pop();
                    got_task = true;
                }

                if (got_task)
                {
                    queue_cv_.notify_one();
                }
            }

            if (!got_task)
            {
                continue;
            }

            queue_size_.fetch_sub(1, std::memory_order_relaxed);
            {
                std::lock_guard<std::mutex> lock(queue_mutex_);
                queue_cv_.notify_one();
            }
            ExecuteTask(wrapper);
        }
    }

    /**
     * @brief 执行单个任务
     *
     * 执行任务函数，捕获所有异常并调用异常处理器。
     * 更新活跃任务计数和延迟统计。
     *
     * @param wrapper 任务包装器，包含任务函数和元数据
     */
    namespace
    {
        /// @brief 标记"当前线程正在执行线程池任务"。
        ///
        /// thread_local 保证每个工作线程独立计数；用计数器而不是 bool，
        /// 以便将来支持嵌套执行（例如任务里再同步执行一个任务）。
        thread_local int t_task_depth = 0;
    } // namespace

    bool ThreadPool::IsInsideTaskCallback() noexcept
    {
        return t_task_depth > 0;
    }

    void ThreadPool::ExecuteTask(TaskWrapper &wrapper)
    {
        active_tasks_.fetch_add(1, std::memory_order_relaxed);
        UpdatePeakMetrics();

        struct DepthGuard
        {
            DepthGuard() { ++t_task_depth; }
            ~DepthGuard() { --t_task_depth; }
        } depth_guard;

        try
        {
            wrapper.task();
        }
        catch (const std::exception &e)
        {
            LOG_ERROR("Task threw unhandled exception: {}", e.what());
            if (panic_handler_)
            {
                panic_handler_(e.what());
            }
        }
        catch (...)
        {
            LOG_ERROR("Task threw unknown unhandled exception");
            if (panic_handler_)
            {
                panic_handler_("unknown exception");
            }
        }

        active_tasks_.fetch_sub(1, std::memory_order_relaxed);
        RecordTaskCompleted(wrapper);
        // 每完成一个任务做一次 O(1) 的延迟排空唤醒尝试（不抛、不阻塞）。
        TransportWakeDeferredDispatch();
    }

    /**
     * @brief 启动自动扩缩容检查线程
     *
     * 创建一个后台线程，定期检查线程池负载并决定扩缩容。
     *
     * 缩容的做法：给 retire_requests_ 加 N 并唤醒 worker，被唤醒的线程
     * 在取任务前看到请求就自行退出（C++ 无法从外部终止线程）。因此缩容
     * 是**协作式**的：空闲线程会在 100ms 的轮询窗口内退出，忙线程要等
     * 当前任务结束。
     */
    void ThreadPool::StartScalingLoop()
    {
        // 扩缩容线程改为"可被立即唤醒"的等待，不再 sleep_for(scale_interval)。
        scale_thread_ = std::thread(
            [this]() {
                std::unique_lock<std::mutex> lock(scale_mutex_);
                while (!stop_.load(std::memory_order_acquire))
                {
                    scale_cv_.wait_for(lock, config_.scale_interval, [this]() {
                        return stop_.load(std::memory_order_acquire);
                    });
                    if (stop_.load(std::memory_order_acquire))
                    {
                        break;
                    }
                    lock.unlock();
                    CheckAndScale();
                    lock.lock();
                }
            });
    }

    /**
     * @brief 检查并执行扩缩容
     *
     * 根据当前负载因子和队列占用率决定是否扩容。
     * 扩容条件：负载因子 >= scale_threshold 或 队列占用率 >= scale_threshold
     * 且当前线程数 < 最大线程数，且已过冷却时间。
     */
    void ThreadPool::CheckAndScale()
    {
        if (!config_.enable_auto_scale)
        {
            return;
        }

        const auto current_workers = worker_count_.load(std::memory_order_acquire);
        const auto current_active  = static_cast<size_t>(active_tasks_.load(std::memory_order_relaxed));
        const auto current_queue   = static_cast<size_t>(queue_size_.load(std::memory_order_relaxed));

        double load_factor = 0.0;
        if (current_workers > 0)
        {
            load_factor = static_cast<double>(current_active) / static_cast<double>(current_workers);
        }

        const double queue_factor = static_cast<double>(current_queue) / static_cast<double>(config_.initial_queue_capacity);

        const auto now = std::chrono::steady_clock::now();

        if ((load_factor >= config_.scale_threshold || queue_factor >= config_.scale_threshold) &&
            current_workers < config_.max_workers)
        {
            const auto since_last_scale = std::chrono::duration_cast<std::chrono::milliseconds>(now - last_scale_up_);
            if (since_last_scale >= config_.scale_up_cooldown)
            {
                const size_t to_add = std::min(config_.scale_up_step, config_.max_workers - current_workers);
                if (to_add > 0)
                {
                    StartWorkers(to_add);
                    last_scale_up_ = now;
                    {
                        std::lock_guard<std::mutex> lock(metrics_mutex_);
                        ++metrics_.scale_up_count;
                    }
                    LOG_INFO("ThreadPool scaling up: {} -> {} workers", current_workers, current_workers + to_add);
                }
            }
        }
        else if (load_factor <= config_.shrink_threshold && queue_factor <= config_.shrink_threshold &&
                 current_workers > config_.min_workers)
        {
            const auto since_last_scale = std::chrono::duration_cast<std::chrono::milliseconds>(now - last_scale_down_);
            if (since_last_scale >= config_.scale_down_cooldown)
            {
                // 真正执行缩容：给 retire_requests_ 加 N，再唤醒 worker 让它们
                // 看到计数后自行退出（C++ 无法从外部终止线程）。
                const size_t to_remove = std::min(config_.scale_down_step, current_workers - config_.min_workers);
                if (to_remove > 0)
                {
                    retire_requests_.fetch_add(to_remove, std::memory_order_acq_rel);
                    last_scale_down_ = now;
                    {
                        std::lock_guard<std::mutex> lock(metrics_mutex_);
                        ++metrics_.scale_down_count;
                    }
                    // notify_all 而不是 one：被唤醒的线程里可能已有别的线程在
                    // 取任务，需要多个候选者才有人看到 retire 请求。
                    {
                        std::lock_guard<std::mutex> lock(queue_mutex_);
                        queue_cv_.notify_all();
                    }
                    LOG_INFO("ThreadPool scaling down: {} -> {} workers", current_workers,
                             current_workers - to_remove);
                }
            }
        }
    }

    /**
     * @brief 停止线程池
     *
     * 执行优雅停止流程：
     * 1. 设置停止标志
     * 2. 唤醒所有等待的工作线程
     * 3. 等待扩缩容线程结束
     * 4. 可选：等待队列中的任务执行完成
     * 5. 清空队列
     * 6. 等待所有工作线程结束
     *
     * @param wait_for_tasks 是否等待队列中的任务执行完成
     */
    bool ThreadPool::Stop(bool wait_for_tasks)
    {
        // 默认重载读配置里的排空预算。
        return Stop(wait_for_tasks, config_.drain_timeout);
    }

    /**
     * @brief 带显式排空预算的停止
     *
     * @return 队列是否已完全排空；false 表示有任务被丢弃（数量见
     */
    bool ThreadPool::Stop(bool wait_for_tasks, std::chrono::milliseconds drain_timeout)
    {
        return StopImpl(wait_for_tasks, drain_timeout);
    }

    /**
     * @brief 非排空停机：立即让 worker 退出。
     *
     * drain_timeout 传 0 表示不等待。框架关闭路径（Framework::Shutdown /
     * Start 失败回滚）使用它，原因见 core/framework.cpp 中的说明。
     */
    bool ThreadPool::StopWithoutDrain()
    {
        return StopImpl(false, std::chrono::milliseconds(0));
    }

    bool ThreadPool::StopImpl(bool wait_for_tasks, std::chrono::milliseconds drain_timeout)
    {
        // 幂等：第二次 Stop 只如实报告"当前是否还有残留任务"。
        if (shutting_down_.exchange(true, std::memory_order_acq_rel))
        {
            return queue_size_.load(std::memory_order_relaxed) == 0;
        }

        LOG_INFO("ThreadPool stopping, wait_for_tasks={}", wait_for_tasks);

        // 先进入"排空"阶段，而不是立刻置 stop_。
        //
        // 现在分两阶段：
        //   1) draining_ = true —— 拒绝新任务，worker 继续消费存量；
        //   2) 队列排空（或预算耗尽）后才置 stop_，唤醒 worker 退出。
        draining_.store(true, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lock(queue_mutex_);
            queue_cv_.notify_all();
        }

        bool drained = queue_size_.load(std::memory_order_relaxed) == 0;
        if (wait_for_tasks && drain_timeout.count() > 0 && !drained)
        {
            std::unique_lock<std::mutex> lock(queue_mutex_);
            drained = queue_cv_.wait_for(lock, drain_timeout, [this]() {
                return queue_size_.load(std::memory_order_relaxed) == 0;
            });
            if (!drained)
            {
                LOG_WARN("ThreadPool stop timed out waiting for queue drain ({}ms), remaining={}",
                         drain_timeout.count(), queue_size_.load(std::memory_order_relaxed));
            }
        }

        // 现在才让 worker 退出（连同扩缩容线程一起唤醒）。
        stop_.store(true, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lock(queue_mutex_);
            queue_cv_.notify_all();
        }
        // 唤醒扩缩容线程，避免它睡满整个 scale_interval。
        {
            std::lock_guard<std::mutex> lock(scale_mutex_);
            scale_cv_.notify_all();
        }

        if (scale_thread_.joinable())
        {
            scale_thread_.join();
        }

        {
            // join 与 clear 也在锁内，避免与（已 join 的）扩缩容线程以外的
            // 任何路径并发；worker_count_ 随之归零。
            std::lock_guard<std::mutex> workers_lock(workers_mutex_);
            for (auto &worker : workers_)
            {
                if (worker.joinable())
                {
                    worker.join();
                }
            }
            workers_.clear();
            retire_requests_.store(0, std::memory_order_release);
            worker_count_.store(0, std::memory_order_release);
        }

        // 所有 worker 已退出，队列此时是静止的：统计真正的丢弃数。
        //
        // 锁序：先 queue 后 metrics 会与 GetMetrics()（metrics→queue）
        // 相反，构成 ABBA。这里在 queue 锁内只做计数，出锁后再写指标。
        size_t dropped = 0;
        {
            std::lock_guard<std::mutex> lock(queue_mutex_);
            dropped = queue_.size();
            std::queue<TaskWrapper> empty;
            std::swap(queue_, empty);
            queue_size_.store(0, std::memory_order_relaxed);
        }
        if (dropped > 0)
        {
            std::lock_guard<std::mutex> metrics_lock(metrics_mutex_);
            metrics_.total_tasks_dropped += dropped;
            drained = false;
        }

        LOG_INFO("ThreadPool stopped, metrics: submitted={}, completed={}, dropped={}", metrics_.total_tasks_submitted,
                 metrics_.total_tasks_completed, metrics_.total_tasks_dropped);
        return drained;
    }

    /**
     * @brief 获取线程池运行指标
     *
     * 线程安全地获取当前线程池的运行指标快照。
     *
     * @return ThreadPoolMetrics 指标快照
     */
    ThreadPoolMetrics ThreadPool::GetMetrics() const
    {
        std::lock_guard<std::mutex> lock(metrics_mutex_);
        auto m                   = metrics_;
        m.current_queue_size     = queue_size_.load(std::memory_order_relaxed);
        m.current_active_workers = active_tasks_.load(std::memory_order_relaxed);
        m.current_idle_workers   = idle_workers_.load(std::memory_order_relaxed);

        return m;
    }

    /**
     * @brief 记录任务提交
     *
     * 增加队列大小计数和提交任务计数。
     */
    void ThreadPool::RecordTaskSubmitted()
    {
        queue_size_.fetch_add(1, std::memory_order_relaxed);
        if (!metrics_enabled_.load(std::memory_order_relaxed))
            return;
        std::lock_guard<std::mutex> lock(metrics_mutex_);
        ++metrics_.total_tasks_submitted;
    }

    /**
     * @brief 记录任务完成并更新延迟统计
     *
     * 计算任务从入队到完成的延迟，并更新平均延迟。
     *
     * @param wrapper 任务包装器，包含入队时间
     */
    void ThreadPool::RecordTaskCompleted(const TaskWrapper &wrapper)
    {
        // 指标关闭时不读时钟、不取锁（每个任务都走这里，是热路径）。
        if (!metrics_enabled_.load(std::memory_order_relaxed))
            return;

        const auto latency = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                 std::chrono::steady_clock::now() - wrapper.enqueue_time)
                                 .count();

        std::lock_guard<std::mutex> lock(metrics_mutex_);
        ++metrics_.total_tasks_completed;

        const auto total = metrics_.total_tasks_completed;
        const auto avg   = metrics_.average_task_latency_ns;
        metrics_.average_task_latency_ns =
            avg + static_cast<uint64_t>((static_cast<int64_t>(latency) - static_cast<int64_t>(avg)) /
                                        static_cast<int64_t>(total));
    }

    /**
     * @brief 记录任务丢弃
     *
     * 当任务因线程池停止而被拒绝时调用。
     */
    void ThreadPool::RecordTaskDropped()
    {
        if (!metrics_enabled_.load(std::memory_order_relaxed))
            return;
        std::lock_guard<std::mutex> lock(metrics_mutex_);
        ++metrics_.total_tasks_dropped;
    }

    /**
     * @brief 记录任务超时
     *
     * 当任务因超时而被拒绝时调用。
     */
    void ThreadPool::RecordTaskTimeout()
    {
        if (!metrics_enabled_.load(std::memory_order_relaxed))
            return;
        std::lock_guard<std::mutex> lock(metrics_mutex_);
        ++metrics_.total_tasks_timeout;
    }

    /**
     * @brief 记录队列满
     *
     * 当任务因队列满而被拒绝时调用。
     */
    void ThreadPool::RecordQueueFull()
    {
        if (!metrics_enabled_.load(std::memory_order_relaxed))
            return;
        std::lock_guard<std::mutex> lock(metrics_mutex_);
        ++metrics_.queue_full_reject_count;
        ++metrics_.total_tasks_dropped;
    }

    /**
     * @brief 更新峰值指标
     *
     * 比较并更新活跃线程数和队列大小的峰值记录。
     */
    void ThreadPool::UpdatePeakMetrics()
    {
        if (!metrics_enabled_.load(std::memory_order_relaxed))
            return;

        const auto active   = active_tasks_.load(std::memory_order_relaxed);
        const auto queue_sz = queue_size_.load(std::memory_order_relaxed);

        std::lock_guard<std::mutex> lock(metrics_mutex_);
        if (active > metrics_.peak_active_workers)
        {
            metrics_.peak_active_workers = active;
        }
        if (queue_sz > metrics_.peak_queue_size)
        {
            metrics_.peak_queue_size = queue_sz;
        }
    }

    /**
     * @brief 获取全局线程池单例
     *
     * 返回进程级别的线程池单例实例。
     * 使用静态局部变量实现线程安全的单例模式。
     *
     * @return ThreadPool& 全局线程池引用
     */
    ThreadPool &GetGlobalThreadPool()
    {
        // 故意泄漏，理由同 GetGlobalIpcServer()。
        // ~ThreadPool() 会 Stop(true) 并 join worker；若它比 TimingWheel /
        // IpcServer 更早析构，后两者退出时仍可能往池里 Enqueue。让池活到进程
        // 结束，避免退出阶段的 use-after-free。
        static ThreadPool *instance = new ThreadPool();
        return *instance;
    }
} // namespace tyke
