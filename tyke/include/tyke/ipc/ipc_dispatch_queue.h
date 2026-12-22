/**
 * @file ipc_dispatch_queue.h
 * @brief 每连接串行派发队列。
 *
 * 每个连接拥有独立的 FIFO 队列，同一时刻只有一个 leader 在排空；消息按到达
 * 顺序串行进入用户回调，不同连接之间并行。队列同时按条数与字节数做背压，
 * 超限时由平台层关闭该连接。
 */

#pragma once

#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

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

        /**
         * @brief 放入一条待派发单元。
         *
         * @param data 已重组完成的整条逻辑消息；`batch=true` 时是**整条批量帧载荷**。
         * @param handler 实际处理函数。
         * @param scheduler 把排空任务投到线程池的函数（返回是否成功）。
         * @param max_pending 队列**条数**上限，0 表示不限。
         * @param max_pending_bytes 队列**总字节**上限，0 表示不限
         * @param batch true 表示 `data` 是多个 `[4B len][msg]` 子消息拼接，排空时
         *        再切分逐条交付；队列上限只按整帧判定一次，避免"对端只收到半套
         *        批量消息"。
         * @return true 已接受；false 表示超限或投递失败（调用方应关闭该连接）。
         *
         * @note 同一连接严格 FIFO：只有当前 leader 在排空，后续消息追加到队列。
         * @note 返回 false 时**不会**自动关闭连接——关闭动作留给调用方，
         *       因为关闭需要平台层的锁（mutex_/write_mutex），在这里做会
         *       形成跨层的锁序耦合。
         */
        bool Push(std::vector<uint8_t> data, Handler handler, Scheduler scheduler,
                  const size_t max_pending, const size_t max_pending_bytes, const bool batch)
        {
            // 把派发器的生命周期带进异步任务。排空任务可能在连接
            // 被 CloseClient 释放之后才执行，任务里访问 this 就是 UAF；入口统一
            // 取一次 shared_ptr 并按值捕获。
            auto keep_alive = shared_from_this();

            uint64_t push_seq  = 0;
            bool became_leader = false;
            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (max_pending != 0 && queue_.size() >= max_pending)
                {
                    return false;
                }
                if (max_pending_bytes != 0 && pending_bytes_ + data.size() > max_pending_bytes)
                {
                    return false;
                }
                pending_bytes_ += data.size();
                // 入队时分配单调序号，投递失败回滚时按序号
                // 精确删除"自己那一条"，而不是盲目弹尾——并发 Push 下尾部可能
                // 已经是别人的消息。
                push_seq = next_seq_;
                queue_.push_back(QueuedItem{next_seq_++, std::move(data), batch});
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
            auto task = [keep_alive, h = std::move(handler)]() mutable {
                keep_alive->Drain(h);
            };
            if (!scheduler(std::move(task)))
            {
                // 投递失败。必须把状态**原样回滚**，否则：
                //   - draining_ 永远为 true -> 后续 Push 全走 "已有 leader" 分支，
                //     队列无限增长且没人消费；
                //   - 刚入队的那条消息留在队列里，永远不会被执行。
                RollbackPush(push_seq, became_leader);
                return false;
            }
            return true;
        }

        /**
         * @brief 丢弃"未消费的残留字节"（半条消息），但**保留已完整收到的消息**。
         *
         * 已完整收到的消息必须先于连接关闭被交付：Windows IOCP 的读完成包
         * 天然先于 0 字节断连包；Linux epoll 没有这个顺序保证，因此这里只
         * 清掉半条消息（`unconsumed_`），完整消息仍走正常派发。
         *
         * @note `unconsumed_` 必须清掉：它是"回调声明自己没消费完"的残留，
         *       连接都没了，留着只会污染后续（虽然本 ctx 也即将析构）。
         */
        void DropPartial()
        {
            std::lock_guard<std::mutex> lock(mutex_);
            // unconsumed_ 计入 pending_bytes_，丢弃时同步扣减，
            // 否则字节账本会永久偏高，后续 Push 被错误拒绝。
            if (pending_bytes_ >= unconsumed_.size())
                pending_bytes_ -= unconsumed_.size();
            else
                pending_bytes_ = 0;
            unconsumed_.clear();
        }

        /**
         * @brief 丢弃全部内部状态（队列 + 残留）。
         *
         * 只在**服务端自身停止**（`Stop()`）时调用：此时线程池即将停摆，
         * 已经排队的排空任务不可能再执行，留着队列只会让 shared_ptr 持有
         * 到进程结束。
         *
         * @note 连接级关闭请用 `DropPartial()`——那才是"对端走了，但我已经
         *       收到的消息仍应交付"的正确语义。
         */
        void Clear()
        {
            std::lock_guard<std::mutex> lock(mutex_);
            queue_.clear();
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

    private:
        /// @brief 队列元素：单调序号 + 消息体。
        struct QueuedItem
        {
            uint64_t seq = 0;
            std::vector<uint8_t> data;
            /// @brief 是否批量帧（排空时按 [4B len][msg] 切分后逐条交付）。
            bool batch = false;
        };

        /// @param seq 本次 Push 分配的序号
        /// @param became_leader 本次 Push 是否把 `draining_` 从 false 置为 true
        ///
        /// @note 如果本次 Push **没有**成为 leader（已有 leader 在排空），
        ///       删除自己这条不影响 leader，`draining_` 保持 true。
        ///       如果本次就是 leader、但排空任务投递失败，则没有 leader 存在：
        ///       把 `draining_` 复位，让下一次 Push 重新启动排空。队列里若还有
        ///       并发追加的其它消息，它们会等到下一次 Push；这里无法重投，
        ///       因为 handler 已随失败的 task 一起销毁。
        void RollbackPush(const uint64_t seq, const bool became_leader)
        {
            std::lock_guard<std::mutex> lock(mutex_);
            for (auto it = queue_.begin(); it != queue_.end(); ++it)
            {
                if (it->seq == seq)
                {
                    pending_bytes_ = pending_bytes_ > it->data.size()
                                         ? pending_bytes_ - it->data.size()
                                         : 0;
                    queue_.erase(it);
                    break;
                }
            }
            if (became_leader)
                draining_ = false;
        }

        /// @brief leader 循环：取出并处理，直到队列为空才放弃 leader 身份。
        void Drain(const Handler &handler)
        {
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
                    const size_t released = queue_.front().data.size();
                    item                  = std::move(queue_.front().data);
                    is_batch              = queue_.front().batch;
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

                if (!handler)
                {
                    continue;
                }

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
                        LOG_WARN("Batch payload invalid in dispatcher, dropping whole frame");
                    }
                    continue;
                }

                ConsumeResult consumed;
                try
                {
                    consumed = handler(item);
                }
                catch (...)
                {
                    // 用户回调抛异常不能掀翻 I/O 线程池；丢弃本批数据。
                    continue;
                }

                // 按 ConsumeResult 的语义处理：
                //   kIncomplete    -> 数据不完整，保留全部字节等待后续拼接；
                //   kDiscard       -> 数据不合法，整段丢弃；
                //   kConsumed(n)   -> 消费 n 字节；n < size 时保留剩余部分。
                if (consumed.state == ConsumeState::kIncomplete)
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    // 保留的字节必须计入 pending_bytes_，否则可无限增长。
                    pending_bytes_ += item.size();
                    unconsumed_.insert(unconsumed_.end(), item.begin(), item.end());
                    continue;
                }
                if (consumed.state == ConsumeState::kDiscard)
                {
                    // 数据确认非法：整段丢弃。
                    continue;
                }
                if (consumed.consumed == 0 || consumed.consumed > item.size())
                {
                    // consumed 为 0 或 > size 都非法，按"整段丢弃"处理。
                    continue;
                }
                if (consumed.consumed < item.size())
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    const size_t remain = item.size() - consumed.consumed;
                    pending_bytes_ += remain;
                    unconsumed_.assign(item.begin() + static_cast<std::ptrdiff_t>(consumed.consumed), item.end());
                }
            }
        }

        mutable std::mutex mutex_;
        std::deque<QueuedItem> queue_;
        /// @brief 下一条消息的入队序号，由 mutex_ 保护。
        uint64_t next_seq_ = 0;
        std::vector<uint8_t> unconsumed_;
        /// @brief 队列字节 + unconsumed_ 字节的总和
        size_t pending_bytes_ = 0;
        bool draining_        = false;
    };
} // namespace tyke
