/**
 * @file ipc_dispatch_queue.h
 * @brief 每连接串行派发队列。
 *
 * 每个连接拥有独立的 FIFO 队列，同一时刻只有一个 leader 在排空；消息按到达
 * 顺序串行进入用户回调，不同连接之间并行。队列同时按条数、字节数与跨连接
 * 预算（服务端级 + 进程级）做背压，超限时由平台层按 Overloaded 语义收尾。
 *
 * 公平性与唤醒：
 * - 单个 drain 任务每次最多连续处理 `kDrainQuantumMsgs` 条或
 *   `kDrainQuantumBytes` 字节，达到后把剩余条目重新投到线程池队尾，让出 worker；
 *   同一连接仍只有一个 drain（per-connection FIFO 不变），其他连接能拿到 worker。
 * - 线程池拒绝投递时 `draining_` 复位、已入队条目与其已保留的预算额度保持不动，
 *   并登记到进程级待唤醒表；`WakeDeferredDispatch()`（线程池每完成一个任务调用
 *   一次）重新投递其中一条。已关闭/已释放的队列通过弱引用自动失效。
 * - `closed_` 只拒收新消息，关闭前已完整收到的条目仍由 drain 交付并归还额度
 *   （连接级关闭）；`Clear()` 连同队列一起丢弃并归还全部额度（服务端停止）。
 */

#pragma once

#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include "tyke/ipc/ipc_budget.h"
#include "tyke/protocol/frame.h"

namespace tyke
{
    /**
     * @brief 单连接的派发状态。
     *
     * 内嵌在平台实现的 `ClientContext` 里，不单独持有线程。
     */
    class PerConnectionDispatcher : public std::enable_shared_from_this<PerConnectionDispatcher>
    {
    public:
        /// @brief 回调类型：处理一条消息，返回是否消费（语义同 ServerRecvDataCallback）。
        using Handler = std::function<ConsumeResult(const std::vector<uint8_t> &)>;

        /**
         * @brief 执行体：把一个"排空循环"投递到线程池。
         *
         * @return true 已投递；false 线程池拒绝（已停止或队列满）。
         */
        using Scheduler = std::function<bool(std::function<void()>)>;

        /// @brief 单个 drain 任务每次连续处理的最大条数（达到即让出 worker）。
        static constexpr size_t kDrainQuantumMsgs = 16;
        /// @brief 单个 drain 任务每次连续处理的最大字节数（与条数上限先到为准）。
        static constexpr size_t kDrainQuantumBytes = 256 * 1024;

        /**
         * @brief 放入一条待派发单元（含跨连接预算）。
         *
         * @param data 已重组完成的整条逻辑消息；`batch=true` 时是**整条批量帧载荷**。
         * @param handler 实际处理函数。
         * @param scheduler 把排空任务投到线程池的函数（返回是否成功）。
         * @param max_pending 队列**条数**上限，0 表示不限。
         * @param max_pending_bytes 队列**总字节**上限，0 表示不限。
         * @param batch true 表示 `data` 是多个 `[4B len][msg]` 子消息拼接，排空时
         *        再切分逐条交付；队列上限只按整帧判定一次。
         * @param server_budget 服务端级待派发预算（nullptr 表示不接预算）。
         * @param process_budget 进程级预算（nullptr 表示不接；仅当曾占用成功才归还）。
         * @param exempt true 表示豁免跨连接预算（逃生路径），仍受每连接限额约束。
         * @return true 已接受；false 表示已关闭、超限或投递失败（调用方应关闭该连接）。
         *
         * @note 计费点：完整逻辑消息入队时按消息字节数原子占用服务端级预算，再占用
         *       进程级预算；任一失败即回滚已占用的另一路。释放点：条目出队交付时、
         *       `Clear()` 丢弃时、投递失败回滚时按入队字节归还。
         */
        bool PushBudgeted(std::vector<uint8_t> data, Handler handler, Scheduler scheduler,
                          const size_t max_pending, const size_t max_pending_bytes, const bool batch,
                          BudgetCounter *server_budget, BudgetCounter *process_budget, const bool exempt)
        {
            // 把派发器的生命周期带进异步任务。排空任务可能在连接
            // 被 CloseClient 释放之后才执行，任务里访问 this 就是 UAF；入口统一
            // 取一次 shared_ptr 并按值捕获。
            auto keep_alive = shared_from_this();

            uint64_t push_seq  = 0;
            bool became_leader = false;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (closed_)
                {
                    return false;
                }
                if (max_pending != 0 && queue_.size() >= max_pending)
                {
                    return false;
                }
                if (max_pending_bytes != 0 && pending_bytes_ + data.size() > max_pending_bytes)
                {
                    return false;
                }
                const size_t n  = data.size();
                const bool charged = !exempt && server_budget != nullptr;
                if (charged)
                {
                    // 顺序：每连接限额（上面）→ 服务端级预算 → 进程级预算；任一失败
                    // 回滚已占用的额度，不留半计费状态。
                    if (!server_budget->try_reserve(n))
                    {
                        return false;
                    }
                    if (process_budget != nullptr && !process_budget->try_reserve(n))
                    {
                        server_budget->release(n);
                        return false;
                    }
                    reserved_ += n;
                }
                pending_bytes_ += n;
                // 入队时分配单调序号，投递失败回滚时按序号
                // 精确删除"自己那一条"，而不是盲目弹尾——并发 Push 下尾部可能
                // 已经是别人的消息。
                push_seq = next_seq_;
                QueuedItem item;
                item.seq           = next_seq_++;
                item.data          = std::move(data);
                item.batch         = batch;
                item.charged       = charged;
                item.size          = n;
                item.server_budget = server_budget;
                item.process_budget = process_budget;
                queue_.push_back(std::move(item));
                // 记录一次唤醒所需的 handler/scheduler/预算指针，供延迟唤醒复用。
                if (!provisioned_)
                {
                    wake_handler_   = handler;
                    wake_scheduler_ = scheduler;
                    provisioned_    = true;
                }
                server_budget_  = server_budget;
                process_budget_ = process_budget;
                if (draining_)
                {
                    // 已有 leader 在排空，它会在同一个锁内看到新元素。
                    return true;
                }
                became_leader = true;
                draining_     = true;
            }

            // 当前调用方成为 leader：把排空任务交给线程池，而不是在本线程
            // 直接排空——本线程往往是 IOCP/epoll 的 I/O 线程，不能在它上面
            // 跑用户回调。
            // 分析器把 std::function 对捕获 shared_ptr 的内部拷贝当成裸分配；
            // 所有权由 std::function 的拷贝/析构管理。
            // NOLINTNEXTLINE(clang-analyzer-cplusplus.NewDeleteLeaks)
            auto task = [keep_alive, h = std::move(handler), sched = scheduler]() mutable {
                keep_alive->Drain(h, sched);
            };
            if (!scheduler(std::move(task)))
            {
                // 投递失败。必须把状态**原样回滚**，否则：
                //   - draining_ 永远为 true -> 后续 Push 全走 "已有 leader" 分支，
                //     队列无限增长且没人消费；
                //   - 刚入队的那条消息留在队列里，永远不会被执行；
                //   - 该条目已占用的跨连接预算会永久泄漏。
                RollbackPush(push_seq, became_leader);
                return false;
            }
            return true;
        }

        /**
         * @brief 关闭队列：拒收新消息；`drop_queued=true` 时连同已入队条目一起丢弃
         *        并归还其占用的服务端/进程预算。
         *
         * `drop_queued=false`（连接级关闭）保留已完整收到的条目，仍由 drain 任务
         * 交付并在出队时归还额度；半条残留 `unconsumed_` 无论如何都清掉。
         */
        void Close(const bool drop_queued)
        {
            std::lock_guard<std::mutex> lock(mutex_);
            closed_ = true;
            if (pending_bytes_ >= unconsumed_.size())
                pending_bytes_ -= unconsumed_.size();
            else
                pending_bytes_ = 0;
            unconsumed_.clear();
            if (drop_queued)
            {
                ReleaseAllLocked();
            }
        }

        /**
         * @brief 丢弃全部内部状态（队列 + 残留）并归还全部跨连接预算。
         *
         * 只在**服务端自身停止**（`Stop()`）时调用：此时线程池即将停摆，
         * 已经排队的排空任务不可能再执行，留着队列只会让 shared_ptr 持有
         * 到进程结束。
         */
        void Clear()
        {
            std::lock_guard<std::mutex> lock(mutex_);
            closed_ = true;
            ReleaseAllLocked();
            unconsumed_.clear();
            pending_bytes_ = 0;
            next_seq_      = 0;
        }

        /// @brief 当前待派发消息数（诊断用）。
        [[nodiscard]] size_t PendingCount() const
        {
            std::lock_guard<std::mutex> lock(mutex_);
            return queue_.size();
        }

        /// @brief 当前待派发消息的**总字节数**
        [[nodiscard]] size_t PendingBytes() const
        {
            std::lock_guard<std::mutex> lock(mutex_);
            return pending_bytes_;
        }

        /// @brief 当前队列条目已占用的跨连接预算字节合计（诊断用）。
        [[nodiscard]] size_t ReservedBytes() const
        {
            std::lock_guard<std::mutex> lock(mutex_);
            return reserved_;
        }

        /**
         * @brief 尝试重新投递一条因线程池拒绝而被推迟的排空任务（单次 O(1)）。
         *
         * 由线程池每完成一个任务调用；不在 worker 内循环等待，也不引入轮询线程。
         */
        static void WakeDeferred() noexcept
        {
            std::weak_ptr<PerConnectionDispatcher> weak;
            {
                auto &st = DeferredStateRef();
                std::lock_guard<std::mutex> lock(st.mutex);
                if (st.list.empty())
                    return;
                weak = st.list.front();
                st.list.erase(st.list.begin());
            }
            auto queue = weak.lock();
            if (!queue)
                return;
            Handler handler;
            Scheduler scheduler;
            BudgetCounter *server  = nullptr;
            BudgetCounter *process = nullptr;
            {
                std::lock_guard<std::mutex> lock(queue->mutex_);
                handler   = queue->wake_handler_;
                scheduler = queue->wake_scheduler_;
                server    = queue->server_budget_;
                process   = queue->process_budget_;
            }
            if (!scheduler)
                return;
            (void) KickQueue(queue, handler, scheduler, server, process);
        }

        /// @brief 是否仍有被推迟的排空任务待唤醒。
        [[nodiscard]] static bool HasDeferred() noexcept
        {
            auto &st = DeferredStateRef();
            std::lock_guard<std::mutex> lock(st.mutex);
            return !st.list.empty();
        }

    private:
        /// @brief 队列元素：单调序号 + 消息体 + 入队时的预算凭证。
        struct QueuedItem
        {
            uint64_t seq = 0;
            std::vector<uint8_t> data;
            /// @brief 是否批量帧（排空时按 [4B len][msg] 切分后逐条交付）。
            bool batch = false;
            /// @brief 是否占用了跨连接预算（豁免连接为 false）。
            bool charged = false;
            /// @brief 入队时的消息字节数（归还额度时用，独立于 data）。
            size_t size = 0;
            BudgetCounter *server_budget  = nullptr;
            BudgetCounter *process_budget = nullptr;
        };

        /// @brief 进程级待唤醒表（放在函数内静态，避免跨 TU 初始化顺序问题）。
        struct DeferredState
        {
            std::mutex mutex;
            std::vector<std::weak_ptr<PerConnectionDispatcher>> list;
        };

        static DeferredState &DeferredStateRef() noexcept
        {
            static DeferredState state;
            return state;
        }

        /// @brief 登记一条待唤醒记录；同一队列只保留一条（去重并顺带清理失效项）。
        static void DeferRetry(const std::shared_ptr<PerConnectionDispatcher> &self) noexcept
        {
            if (!self)
                return;
            auto &st = DeferredStateRef();
            std::lock_guard<std::mutex> lock(st.mutex);
            for (auto it = st.list.begin(); it != st.list.end();)
            {
                const auto existing = it->lock();
                if (!existing)
                {
                    it = st.list.erase(it);
                    continue;
                }
                if (existing.get() == self.get())
                {
                    return;
                }
                ++it;
            }
            st.list.push_back(std::weak_ptr<PerConnectionDispatcher>(self));
        }

        /// @brief 尝试为仍有待处理条目的队列启动 drain 任务。
        ///
        /// 返回 false 表示线程池拒绝：此时 `draining_` 已复位，队列条目与其已保留
        /// 额度原样留给下一次入队或后台唤醒。
        static bool KickQueue(const std::shared_ptr<PerConnectionDispatcher> &self, Handler handler,
                              Scheduler scheduler, BudgetCounter *server_budget,
                              BudgetCounter *process_budget) noexcept
        {
            if (!self || !scheduler)
                return true;
            {
                std::lock_guard<std::mutex> lock(self->mutex_);
                if (self->draining_ || self->queue_.empty())
                    return true;
                self->draining_ = true;
                if (!self->provisioned_)
                {
                    self->wake_handler_   = handler;
                    self->wake_scheduler_ = scheduler;
                    self->provisioned_    = true;
                }
                if (server_budget != nullptr)
                    self->server_budget_ = server_budget;
                if (process_budget != nullptr)
                    self->process_budget_ = process_budget;
            }
            auto task = [self, h = std::move(handler), sched = scheduler]() mutable {
                self->Drain(h, sched);
            };
            if (!scheduler(std::move(task)))
            {
                {
                    std::lock_guard<std::mutex> lock(self->mutex_);
                    self->draining_ = false;
                }
                DeferRetry(self);
                return false;
            }
            return true;
        }

        /// @brief 归还所有已入队条目占用的跨连接预算并清空队列（调用方持锁）。
        void ReleaseAllLocked() noexcept
        {
            for (auto &item : queue_)
            {
                if (!item.charged)
                    continue;
                if (item.server_budget != nullptr)
                    item.server_budget->release(item.size);
                if (item.process_budget != nullptr)
                    item.process_budget->release(item.size);
            }
            queue_.clear();
            reserved_      = 0;
            pending_bytes_ = 0;
        }

        /// @param seq 本次 Push 分配的序号
        /// @param became_leader 本次 Push 是否把 `draining_` 从 false 置为 true
        ///
        /// @note 如果本次 Push **没有**成为 leader（已有 leader 在排空），
        ///       删除自己这条不影响 leader，`draining_` 保持 true。
        ///       如果本次就是 leader、但排空任务投递失败，则没有 leader 存在：
        ///       把 `draining_` 复位，让下一次 Push 重新启动排空。
        void RollbackPush(const uint64_t seq, const bool became_leader)
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (auto it = queue_.begin(); it != queue_.end(); ++it)
            {
                if (it->seq == seq)
                {
                    if (it->charged)
                    {
                        if (it->server_budget != nullptr)
                            it->server_budget->release(it->size);
                        if (it->process_budget != nullptr)
                            it->process_budget->release(it->size);
                        reserved_ = reserved_ > it->size ? reserved_ - it->size : 0;
                    }
                    pending_bytes_ = pending_bytes_ > it->size ? pending_bytes_ - it->size : 0;
                    queue_.erase(it);
                    break;
                }
            }
            if (became_leader)
                draining_ = false;
        }

        /// @brief leader 循环：取出并处理，直到队列为空或达到一次 quantum 上限。
        ///
        /// 同连接严格 FIFO（同一时刻只有一个 drain），每处理约 16 条或 256KB 即把
        /// 剩余条目重新投到线程池队尾，让出 worker 给其他连接。
        void Drain(const Handler &handler, const Scheduler &scheduler)
        {
            size_t processed_msgs  = 0;
            size_t processed_bytes = 0;
            while (true)
            {
                std::vector<uint8_t> item;
                bool is_batch = false;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    if (queue_.empty())
                    {
                        draining_ = false;
                        return;
                    }
                    auto &front = queue_.front();
                    const size_t released = front.size;
                    item                  = std::move(front.data);
                    is_batch              = front.batch;
                    if (front.charged)
                    {
                        if (front.server_budget != nullptr)
                            front.server_budget->release(released);
                        if (front.process_budget != nullptr)
                            front.process_budget->release(released);
                        reserved_ = reserved_ > released ? reserved_ - released : 0;
                    }
                    queue_.pop_front();
                    pending_bytes_ = pending_bytes_ > released ? pending_bytes_ - released : 0;

                    // 把上次回调"未消费"的残留拼到前面。
                    if (!unconsumed_.empty())
                    {
                        std::vector<uint8_t> merged;
                        merged.reserve(unconsumed_.size() + item.size());
                        merged.insert(merged.end(), unconsumed_.begin(), unconsumed_.end());
                        merged.insert(merged.end(), item.begin(), item.end());
                        // unconsumed_ 已经并入 in-flight，必须从账本移除，
                        // 否则会与下文的重新记账重复计算。
                        const size_t previous_remainder = unconsumed_.size();
                        pending_bytes_                  = pending_bytes_ > previous_remainder
                                                              ? pending_bytes_ - previous_remainder
                                                              : 0;
                        unconsumed_.clear();
                        item.swap(merged);
                    }
                }

                ++processed_msgs;
                processed_bytes += item.size();
                const bool quantum_done =
                    processed_msgs >= kDrainQuantumMsgs || processed_bytes >= kDrainQuantumBytes;

                if (handler)
                {
                    // 批量帧：整帧已在队列上限判定中算过一次，这里逐条交付。
                    if (is_batch)
                    {
                        std::vector<std::vector<uint8_t>> sub_msgs;
                        if (frame::FrameParser::ParseBatchPayload(item, sub_msgs))
                        {
                            for (auto &sub : sub_msgs)
                            {
                                try
                                {
                                    (void) handler(sub);
                                }
                                catch (...)
                                {
                                    // 子消息处理异常不影响后续子消息。
                                    (void) 0;
                                }
                            }
                        }
                        else
                        {
                            // 批量载荷非法：整帧丢弃（与旧行为一致，不写日志以免把
                            // spdlog 依赖引入内部头）。
                            (void) 0;
                        }
                    }
                    else
                    {
                        ConsumeResult consumed;
                        bool call_ok = true;
                        try
                        {
                            consumed = handler(item);
                        }
                        catch (...)
                        {
                            // 用户回调抛异常不能掀翻 I/O 线程池；丢弃本批数据。
                            call_ok = false;
                        }

                        // 按 ConsumeResult 的语义处理：
                        //   kIncomplete    -> 数据不完整，保留全部字节等待后续拼接；
                        //   kDiscard       -> 数据不合法，整段丢弃；
                        //   kConsumed(n)   -> 消费 n 字节；n < size 时保留剩余部分。
                        if (call_ok)
                        {
                            if (consumed.state == ConsumeState::kIncomplete)
                            {
                                std::lock_guard<std::mutex> lock(mutex_);
                                // 保留的字节必须计入 pending_bytes_，否则可无限增长。
                                pending_bytes_ += item.size();
                                unconsumed_.insert(unconsumed_.end(), item.begin(), item.end());
                            }
                            else if (consumed.state == ConsumeState::kDiscard)
                            {
                                // 数据确认非法：整段丢弃。
                            }
                            else if (consumed.consumed == 0 || consumed.consumed > item.size())
                            {
                                // consumed 为 0 或 > size 都非法，按"整段丢弃"处理。
                            }
                            else if (consumed.consumed < item.size())
                            {
                                std::lock_guard<std::mutex> lock(mutex_);
                                const size_t remain = item.size() - consumed.consumed;
                                pending_bytes_ += remain;
                                unconsumed_.assign(
                                    item.begin() + static_cast<std::ptrdiff_t>(consumed.consumed), item.end());
                            }
                        }
                    }
                }

                if (!quantum_done)
                {
                    continue;
                }
                // 达到一次 quantum 上限：还有积压就把剩余条目重新排队，让出 worker。
                bool more = false;
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    more = !queue_.empty();
                    if (!more)
                    {
                        draining_ = false;
                        return;
                    }
                }
                (void) more;
                auto self = shared_from_this();
                if (!scheduler)
                {
                    // 没有可用的调度器：复位 draining_ 并登记延迟唤醒，避免队列永久卡死。
                    {
                        std::lock_guard<std::mutex> lock(mutex_);
                        draining_ = false;
                    }
                    DeferRetry(self);
                    return;
                }
                auto next = [self, h = handler, s = scheduler]() mutable { self->Drain(h, s); };
                if (!scheduler(std::move(next)))
                {
                    {
                        std::lock_guard<std::mutex> lock(mutex_);
                        draining_ = false;
                    }
                    DeferRetry(self);
                }
                return;
            }
        }

        mutable std::mutex mutex_;
        std::deque<QueuedItem> queue_;
        /// @brief 下一条消息的入队序号，由 mutex_ 保护。
        uint64_t next_seq_ = 0;
        std::vector<uint8_t> unconsumed_;
        /// @brief 队列字节 + unconsumed_ 字节的总和
        size_t pending_bytes_ = 0;
        /// @brief 已入队条目占用的跨连接预算字节合计（仅 charged 条目）
        size_t reserved_ = 0;
        bool draining_   = false;
        bool closed_     = false;
        /// @brief 首次入队时保存的 handler/scheduler 与预算指针（延迟唤醒用）
        bool provisioned_ = false;
        Handler wake_handler_;
        Scheduler wake_scheduler_;
        BudgetCounter *server_budget_  = nullptr;
        BudgetCounter *process_budget_ = nullptr;
    };
} // namespace tyke
