/**
 * @file thread_pool.h
 * @brief 固定优先级的任务线程池（C++17）。
 *
 * 本模块实现一个**单队列**线程池：所有任务进入同一条 FIFO 队列，工作线程
 * 按入队顺序取任务执行。队列满时拒绝新任务（有明确的失败信号），并支持
 * 按负载自动扩缩容。
 *
 * @section why_single_queue 为什么只有一个队列
 *
 * 早期实现按 High/Medium/Low 分三条队列，但框架自身所有提交点都走同一级
 * 优先级，业务侧也没有使用高/低优先级；多队列带来的只有"低优先级可能被
 * 饿死"和"每个请求多一次分支判断"的代价，没有换来任何运行期收益。
 * 因此收敛为单队列 FIFO：语义更简单，也更容易与 Go 侧保持一致。
 *
 * @section features 主要特性
 * - 单队列 FIFO，提交顺序即执行顺序
 * - 队列满时拒绝（不阻塞、不静默丢弃）
 * - 支持动态线程数调整（自动扩缩容）
 * - 完善的指标统计
 *
 * @section usage 使用示例
 * @code
 * // 获取全局线程池
 * auto& pool = tyke::GetGlobalThreadPool();
 * pool.Init(4);
 *
 * // 提交任务（可选地拿 future）
 * auto future = pool.Enqueue([]() { return 42; });
 *
 * // 只要执行、不要结果
 * pool.Submit([]() { doSomething(); });
 *
 * // 优雅停止
 * pool.Stop(true);
 * @endcode
 *
 * @author Nick
 * @date 2026/04/26
 * @version 2.0
 */

#pragma once

#include "tyke/common/result.h"
#include "tyke/common/tyke_export.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <queue>
#include <thread>
#include <tuple>
#include <type_traits>
#include <vector>

namespace tyke
{
    /**
     * @brief 线程池运行指标
     *
     * 用于监控线程池的运行状态和性能指标，支持通过 GetMetrics() 获取。
     */
    struct ThreadPoolMetrics
    {
        uint64_t total_tasks_submitted   = 0; ///< 累计提交任务数
        uint64_t total_tasks_completed   = 0; ///< 累计完成任务数
        uint64_t total_tasks_dropped     = 0; ///< 累计丢弃任务数（池停止时提交）
        uint64_t total_tasks_timeout     = 0; ///< 累计超时任务数
        int32_t current_queue_size       = 0; ///< 当前队列大小
        int32_t current_active_workers   = 0; ///< 当前活跃工作线程数
        int32_t current_idle_workers     = 0; ///< 当前空闲工作线程数
        int32_t peak_queue_size          = 0; ///< 队列大小峰值
        int32_t peak_active_workers      = 0; ///< 活跃线程数峰值
        uint64_t average_task_latency_ns = 0; ///< 平均任务延迟（纳秒）
        uint64_t queue_full_reject_count = 0; ///< 队列满拒绝次数
        uint64_t scale_up_count          = 0; ///< 扩容次数
        uint64_t scale_down_count        = 0; ///< 缩容次数
    };

    /**
     * @brief 线程池配置参数
     *
     * 用于初始化线程池的各项参数，包括线程数、队列容量、自动扩缩容策略等。
     */
    struct ThreadPoolConfig
    {
        size_t initial_workers        = 0;                    ///< 初始工作线程数，0表示自动检测CPU核心数
        size_t initial_queue_capacity = 4096;                 ///< 初始队列容量
        size_t max_workers            = 0;                    ///< 最大工作线程数，0表示initial_workers*8
        size_t min_workers            = 1;                    ///< 最小工作线程数
        bool enable_auto_scale        = true;                 ///< 是否启用自动扩缩容
        double scale_threshold        = 0.8;                  ///< 扩容阈值（负载因子）
        double shrink_threshold       = 0.2;                  ///< 缩容阈值（负载因子）
        std::chrono::milliseconds scale_interval{5000};       ///< 扩缩容检查间隔
        std::chrono::milliseconds scale_up_cooldown{2000};    ///< 扩容冷却时间
        std::chrono::milliseconds scale_down_cooldown{10000}; ///< 缩容冷却时间
        size_t scale_up_step   = 2;                           ///< 每次扩容增加的线程数
        size_t scale_down_step = 1;                           ///< 每次缩容减少的线程数
        bool enable_metrics    = true;                        ///< 是否启用指标统计
        std::chrono::milliseconds task_timeout{30000};        ///< 任务超时时间

        /**
         * @brief 优雅停止时等待队列排空的最长时间
         *
         * 现在由调用方决定：默认 5 秒（绝大多数任务远快于此），需要更强的
         * 排空保证时可以显式调大；传 0 表示"立即返回，不等待排空"。
         */
        std::chrono::milliseconds drain_timeout{5000};
    };

    /**
     * @brief 生成默认线程池配置
     *
     * 根据系统CPU核心数自动设置合理的初始参数。
     *
     * @return ThreadPoolConfig 默认配置对象
     *
     * @code
     * auto config = tyke::DefaultThreadPoolConfig();
     * config.initial_workers = 8;  // 可根据需要覆盖
     * pool.InitWithConfig(config);
     * @endcode
     */
    inline ThreadPoolConfig DefaultThreadPoolConfig()
    {
        ThreadPoolConfig config;
        const auto hw_threads  = std::thread::hardware_concurrency();
        config.initial_workers = hw_threads > 0 ? hw_threads : 4;
        config.max_workers     = config.initial_workers * 8;
        config.min_workers     = config.initial_workers;
        return config;
    }

    /**
     * @brief 单队列线程池类
     *
     * 所有任务进入同一条 FIFO 队列，工作线程按入队顺序取任务执行；
     * 线程安全，支持动态扩缩容。
     *
     * @note 线程池不可复制，建议通过 GetGlobalThreadPool() 使用全局单例。
     */
    class TYKE_API ThreadPool
    {
    public:
        /**
         * @brief 构造函数
         *
         * 构造一个未初始化的线程池实例，需要调用 Init() 或 InitWithConfig() 启动。
         */
        explicit ThreadPool();

        /**
         * @brief 析构函数
         *
         * 自动调用 Stop(true) 优雅停止线程池。
         */
        ~ThreadPool();

        ThreadPool(const ThreadPool &)            = delete;
        ThreadPool &operator=(const ThreadPool &) = delete;

        /**
         * @brief 使用默认配置初始化线程池
         *
         * @param threads 工作线程数量，0表示自动检测CPU核心数
         *
         * @code
         * ThreadPool pool;
         * pool.Init(4);
         * @endcode
         */
        void Init(size_t threads);

        /**
         * @brief 使用自定义配置初始化线程池
         *
         * @param config 线程池配置参数
         *
         * @code
         * ThreadPool pool;
         * auto config = DefaultThreadPoolConfig();
         * config.enable_auto_scale = false;
         * pool.InitWithConfig(config);
         * @endcode
         */
        void InitWithConfig(const ThreadPoolConfig &config);

        /**
         * @brief 停止线程池
         *
         * @param wait_for_tasks 是否等待队列中的任务执行完成
         *                        true: 优雅停止，等待所有任务完成
         *                        false: 立即停止，丢弃队列中的任务
         * @return 队列是否已完全排空（true 表示没有任务被丢弃）。
         *
         * @note 返回 true 只表示"没有任务被丢弃"；返回 false 时具体丢了几个，
         *       由 Stop 内部记入 WARN 日志。宿主若需要按自己的退出预算排空，
         *       用下面带 drain_timeout 的重载。
         */
        bool Stop(bool wait_for_tasks);

        /**
         * @brief 带显式排空预算的停止重载。
         *
         * 上面那个重载使用 `ThreadPoolConfig::drain_timeout`；本重载让宿主
         * 按自己的退出预算传值（例如服务管理器只给 2 秒，就传 2000ms），
         * 不必为改一个超时值去重建线程池。
         *
         * @param wait_for_tasks 是否等待队列排空。
         * @param drain_timeout 排空等待上限；0 表示立即返回不等待。
         * @return 队列是否已完全排空（true 表示没有任务被丢弃）。
         */
        bool Stop(bool wait_for_tasks, std::chrono::milliseconds drain_timeout);

        /**
         * @brief 停止线程池但不排空队列（非阻塞停机路径使用）。
         *
         * 先置 draining_ 并放弃“线程池停止时仍投递并内联执行”的兜底分支，
         * 让已经在执行的任务自行退出（不再有线程池任务里链式执行新任务导致
         * 的“排空后又有新任务”问题），然后再走正常的两阶段停机。
         */
        bool StopWithoutDrain();

        /**
         * @brief 提交任务并返回 future
         *
         * 任务进入单条 FIFO 队列；队列满时返回 `kOverloaded` 错误（不阻塞）。
         *
         * @tparam F 可调用对象类型
         * @tparam Args 参数类型
         * @param f 可调用对象
         * @param args 传递给可调用对象的参数
         * @return `Result<std::future<返回类型>>`：成功携带 future；失败的错误码为
         *         `kAlreadyStopped`（已停止/正在排空）、`kOverloaded`（队列满）、
         *         `kTimeout`（带超时重载等待超时）
         *
         * @code
         * auto future = pool.Enqueue([](int x) { return x * 2; }, 21);
         * if (future) {
         *     int result = future->get();   // 42
         * }
         * @endcode
         */
        template<class F, class... Args>
        auto Enqueue(F &&f, Args &&...args)
            -> Result<std::future<std::invoke_result_t<F, Args...>>>
        {
            // draining_ 表示"已进入停止流程，但 worker 仍在排空旧任务"。
            // 此阶段必须拒绝新任务，否则 Stop(true) 永远等不到队列为空。
            if (stop_.load(std::memory_order_acquire) || draining_.load(std::memory_order_acquire))
            {
                RecordTaskDropped();
                return Result<std::future<std::invoke_result_t<F, Args...>>>::Err(
                    InternalErrorCode::kAlreadyStopped, "thread pool is stopped");
            }

            using return_type = std::invoke_result_t<F, Args...>;

            auto task = std::make_shared<std::packaged_task<return_type()>>(
                [fn = std::forward<F>(f), tup = std::make_tuple(std::forward<Args>(args)...)]() mutable -> return_type {
                    return std::apply(fn, std::move(tup));
                });

            std::future<return_type> result = task->get_future();

            TaskWrapper wrapper;
            wrapper.task = [task]() {
                (*task)();
            };
            wrapper.enqueue_time = std::chrono::steady_clock::now();

            // 队列满标志必须在锁外统计，避免 queue → metrics 的 ABBA。
            bool queue_full = false;
            {
                std::lock_guard<std::mutex> lock(queue_mutex_);

                if (QueueSizeUnlocked() >= static_cast<int32_t>(config_.initial_queue_capacity))
                {
                    // **不得在 queue_mutex_ 内调用 Record***。
                    // GetMetrics() 的加锁顺序是 metrics_mutex_ → queue_mutex_，
                    // 而 RecordQueueFull() 只取 metrics_mutex_；若在这里持着
                    // queue_mutex_ 再取 metrics_mutex_，就会形成 ABBA：
                    //   Enqueue: queue → metrics
                    //   GetMetrics: metrics → queue
                    // 队列一满（这正是背压生效的时候），任何并发轮询指标的线程
                    // 都可能与服务端一起永久卡死。因此这里只把"满"记到局部
                    // 标志，出锁后再统计。
                    queue_full = true;
                }
                else
                {
                    queue_.push(std::move(wrapper));
                }
            }

            if (queue_full)
            {
                RecordQueueFull();
                return Result<std::future<std::invoke_result_t<F, Args...>>>::Err(
                    InternalErrorCode::kOverloaded, "thread pool queue is full");
            }

            queue_cv_.notify_one();
            RecordTaskSubmitted();
            return Result<std::future<std::invoke_result_t<F, Args...>>>::Ok(std::move(result));
        }

        /**
         * @brief 提交任务，带超时等待
         *
         * 尝试将任务入队，如果队列满则等待最多 timeout 时间。
         * 如果在超时时间内队列有空位，任务将被入队；
         * 如果超时，则返回 `kTimeout` 错误并记录超时指标。
         *
         * @param timeout 最大等待时间
         * @param f 可调用对象
         * @param args 参数
         * @return 同 `Enqueue`；等待超时的错误码为 `kTimeout`
         *
         * @code
         * auto future = pool.EnqueueWithTimeout(std::chrono::milliseconds(100), []() {
         *     return 42;
         * });
         * if (future) {
         *     int result = future.value().get();
         * } else {
         *     // 入队超时
         * }
         * @endcode
         */
        template<class F, class... Args>
        auto EnqueueWithTimeout(std::chrono::milliseconds timeout, F &&f, Args &&...args)
            -> Result<std::future<std::invoke_result_t<F, Args...>>>
        {
            if (stop_.load(std::memory_order_acquire) || draining_.load(std::memory_order_acquire))
            {
                RecordTaskDropped();
                return Result<std::future<std::invoke_result_t<F, Args...>>>::Err(
                    InternalErrorCode::kAlreadyStopped, "thread pool is stopped");
            }

            using return_type = std::invoke_result_t<F, Args...>;

            auto task = std::make_shared<std::packaged_task<return_type()>>(
                [fn = std::forward<F>(f), tup = std::make_tuple(std::forward<Args>(args)...)]() mutable -> return_type {
                    return std::apply(fn, std::move(tup));
                });

            std::future<return_type> result = task->get_future();

            TaskWrapper wrapper;
            wrapper.task = [task]() {
                (*task)();
            };
            wrapper.enqueue_time = std::chrono::steady_clock::now();

            // 同 Enqueue——任何 Record* 都必须在 queue_mutex_
            // 之外调用（GetMetrics 的锁序是 metrics → queue，反向嵌套即 ABBA）。
            bool wait_timed_out        = false;
            bool stopped_while_waiting = false;
            {
                std::unique_lock<std::mutex> lock(queue_mutex_);

                if (QueueSizeUnlocked() >= static_cast<int32_t>(config_.initial_queue_capacity))
                {
                    if (!queue_cv_.wait_for(lock, timeout,
                                            [this]() {
                                                return stop_.load(std::memory_order_acquire) ||
                                                       QueueSizeUnlocked() < static_cast<int32_t>(config_.initial_queue_capacity);
                                            }))
                    {
                        wait_timed_out = true;
                    }
                    else if (stop_.load(std::memory_order_acquire))
                    {
                        stopped_while_waiting = true;
                    }
                }

                if (!wait_timed_out && !stopped_while_waiting)
                {
                    queue_.push(std::move(wrapper));
                }
            }

            if (wait_timed_out)
            {
                RecordTaskTimeout();
                return Result<std::future<std::invoke_result_t<F, Args...>>>::Err(
                    InternalErrorCode::kTimeout, "thread pool queue wait timed out");
            }
            if (stopped_while_waiting)
            {
                RecordTaskDropped();
                return Result<std::future<std::invoke_result_t<F, Args...>>>::Err(
                    InternalErrorCode::kAlreadyStopped, "thread pool stopped while waiting");
            }

            queue_cv_.notify_one();
            RecordTaskSubmitted();
            return Result<std::future<std::invoke_result_t<F, Args...>>>::Ok(std::move(result));
        }

        /**
         * @brief 获取工作线程数量
         * @return size_t 当前工作线程数
         */
        size_t WorkerCount() const { return worker_count_.load(std::memory_order_acquire); }

        /**
         * @brief 获取正在执行的任务数量
         * @return size_t 活跃任务数
         */
        size_t ActiveTaskCount() const { return static_cast<size_t>(active_tasks_.load()); }

        /**
         * @brief 获取队列大小
         * @return size_t 队列中待执行任务数
         */
        size_t QueueSize() const { return static_cast<size_t>(queue_size_.load()); }

        /**
         * @brief 检查线程池是否正在运行
         * @return true 线程池运行中
         * @return false 线程池已停止
         */
        bool IsRunning() const { return !stop_.load(std::memory_order_acquire); }

        /**
         * @brief 获取线程池运行指标
         * @return ThreadPoolMetrics 指标快照
         */
        ThreadPoolMetrics GetMetrics() const;

        /**
         * @brief 设置任务异常处理器
         *
         * 当任务抛出异常时，调用此处理器进行处理。
         *
         * @param handler 异常处理函数，接收异常消息字符串
         */
        void SetPanicHandler(std::function<void(const std::string &)> handler) { panic_handler_ = std::move(handler); }

        /**
         * @brief 提交"只执行、不要结果"的任务
         *
         * @param task 无返回值任务
         * @return true 已入队；false 线程池已停止/正在排空/队列满
         *
         * @note 语义与 `Enqueue` 的"成功入队"一致；任务异常仍由
         *       `SetPanicHandler` 与内部 catch 处理，不会掀翻线程池。
         */
        bool Submit(std::function<void()> task);

        /**
         * @brief 当前线程是否正在执行线程池任务
         *
         * 由 ExecuteTask 在调用用户任务期间置位。用于判断"当前调用是否发生在
         * 框架回调（业务处理器 / 定时器回调 / 取消回调）内部"——这类调用里
         * 不能同步等待线程池 join，否则会自我死锁。
         */
        [[nodiscard]] static bool IsInsideTaskCallback() noexcept;

        /**
         * @brief 提交 C 风格回调
         *
         * 用 `(函数指针, void* 上下文)` 代替 `std::function`，不经过模板实例化，
         * 适合跨模块/第三方扩展点。`fn` 必须非空，且必须在返回前不抛出异常。
         *
         * @return 0 已入队；-1 被拒绝（参数为空/线程池停止/队列满）
         */
        int32_t SubmitCb(void (*fn)(void *), void *ctx);

        /**
         * @brief 立即执行一次扩缩容检查
         *
         * 自动扩缩容检查线程默认每 `scale_interval`（5s）跑一次。本方法让
         * 测试与宿主能在自己的节奏下驱动它（例如压测结束后立刻缩容）。
         *
         * @note 缩容是**异步**的：它只给 worker 发"退休请求"，线程在下一个
         *       100ms 轮询窗口看到请求才退出，因此 `WorkerCount()` 不会在
         *       调用后立刻变化；扩容则是同步起线程。
         */
        void CheckAndScale();

    private:
        /**
         * @brief 任务包装器内部结构
         */
        struct TaskWrapper
        {
            std::function<void()> task;                         ///< 任务函数
            std::chrono::steady_clock::time_point enqueue_time; ///< 入队时间（用于延迟统计）
        };

        /**
         * @brief 启动指定数量的工作线程
         * @param count 线程数量
         */
        void StartWorkers(size_t count);

        /**
         * @brief 工作线程主循环
         *
         * 循环等待并执行任务，按 FIFO 顺序从单条队列取。
         */
        void WorkerLoop();

        /**
         * @brief 执行单个任务
         * @param wrapper 任务包装器
         */
        void ExecuteTask(TaskWrapper &wrapper);

        /**
         * @brief 启动自动扩缩容检查线程
         */
        void StartScalingLoop();

        /**
         * @brief 记录任务提交
         */
        void RecordTaskSubmitted();

        /**
         * @brief 记录任务完成并更新延迟统计
         * @param wrapper 任务包装器
         */
        void RecordTaskCompleted(const TaskWrapper &wrapper);

        /**
         * @brief 记录任务丢弃
         */
        void RecordTaskDropped();

        /**
         * @brief 记录任务超时
         */
        void RecordTaskTimeout();

        /**
         * @brief 记录队列满
         */
        void RecordQueueFull();

        /**
         * @brief 更新峰值指标
         */
        void UpdatePeakMetrics();

        /** @brief 内部停机实现（两阶段排空）。 */
        bool StopImpl(bool wait_for_tasks, std::chrono::milliseconds drain_timeout);

        /**
         * @brief 队列当前大小（FIFO 单队列）
         * @return int32_t 待执行任务数
         * @note 调用者必须持有 queue_mutex_
         */
        int32_t QueueSizeUnlocked() const { return static_cast<int32_t>(queue_.size()); }

        std::queue<TaskWrapper> queue_;    ///< 任务队列（FIFO）
        mutable std::mutex queue_mutex_;   ///< 队列互斥锁
        std::condition_variable queue_cv_; ///< 队列条件变量

        /// @brief 工作线程集合
        std::vector<std::thread> workers_;
        mutable std::mutex workers_mutex_; ///< 保护 workers_
        /// @brief 需要退出的线程数（缩容用）
        ///
        /// worker 循环每轮检查一次：>0 时 fetch_sub 并退出。用"请求退出"
        /// 而不是从 workers_ 里"点名"某个线程，是因为 C++ 无法从外部终止
        /// 线程；让线程自己看到计数后退出是唯一可移植的做法。
        std::atomic<size_t> retire_requests_{0};
        std::atomic<size_t> worker_count_{0}; ///< 工作线程数（无锁读）
        std::atomic<bool> stop_{false};       ///< 停止标志
        /// @brief 排空标志
        ///
        /// 现在分两步：先置 draining_（拒绝新任务，worker 继续消费），
        /// 队列排空或预算耗尽后才置 stop_ 唤醒 worker 退出。
        std::atomic<bool> draining_{false};
        /// @brief 是否已进入（或完成）停止流程
        ///
        /// 与 stop_ 分开：stop_ 是"worker 可以退出了"的信号，而本标志在
        /// Stop() 入口就置真，用于保证 Stop 幂等、且第二次 Stop 不会再把
        /// draining_ 当成一次新的停机流程。
        std::atomic<bool> shutting_down_{false};
        std::atomic<int32_t> active_tasks_{0}; ///< 活跃任务计数
        std::atomic<int32_t> idle_workers_{0}; ///< 空闲线程计数
        std::atomic<int32_t> queue_size_{0};   ///< 队列大小计数

        ThreadPoolConfig config_;  ///< 配置参数
        std::thread scale_thread_; ///< 扩缩容检查线程
        /// @brief 扩缩容线程的等待条件变量
        std::mutex scale_mutex_;
        std::condition_variable scale_cv_;
        std::chrono::steady_clock::time_point last_scale_up_;   ///< 上次扩容时间
        std::chrono::steady_clock::time_point last_scale_down_; ///< 上次缩容时间

        mutable std::mutex metrics_mutex_; ///< 指标互斥锁
        ThreadPoolMetrics metrics_;        ///< 运行指标
        /// @brief 是否记录指标
        ///
        /// 由 `InitWithConfig()` 从 `ThreadPoolConfig::enable_metrics` 固化。
        /// 关闭后 `Record*`/`UpdatePeakMetrics` 直接返回，不取 `metrics_mutex_`；
        /// `queue_size_` / `active_tasks_` / `idle_workers_` 三个原子计数仍维护，
        /// 因为 `GetMetrics()` 的队列尺寸与工作线程数必须保持准确。
        std::atomic<bool> metrics_enabled_{true};

        std::function<void(const std::string &)> panic_handler_; ///< 异常处理器
    };

    /**
     * @brief 获取全局线程池单例
     *
     * 返回进程级别的线程池单例，推荐在框架中使用。
     *
     * @return ThreadPool& 全局线程池引用
     *
     * @code
     * auto& pool = tyke::GetGlobalThreadPool();
     * pool.Init(4);
     */
    TYKE_API ThreadPool &GetGlobalThreadPool();
} // namespace tyke
