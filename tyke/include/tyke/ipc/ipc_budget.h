/**
 * @file ipc_budget.h
 * @brief 服务端级 / 进程级容量预算计数器（内部头，不随安装导出）。
 *
 * 与 Rust `crates/transport/src/budget.rs`、Go `ipc/budget.go` 对齐：
 * - `BudgetCounter`：原子占用 `try_reserve`、饱和归还 `release`、高水位
 *   `high_water` 与拒绝计数 `rejected`；`limit == 0` 表示不限制（默认）。
 * - `ServerBudget`：每个服务端实例一份，待派发与待写分开计费。
 * - `ProcessBudget()`：进程内所有服务端实例共享的单一账本（待派发 + 待写
 *   合计），默认不限制，由 `SetProcessBudgetLimit` 配置。
 * - `OverloadScope` / `g_overload_target`：过载回调期间标记目标连接，使过载
 *   回包不占跨连接写预算（仍受每连接上限约束）。
 * - `WakeDeferredDispatch` / `HasDeferredDispatch`：线程池完成一个任务后
 *   尝试重新投递一条被拒绝的排空任务（拒绝后的 draining 与唤醒）。
 */

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>

#include "tyke/ipc/ipc_def.h"

namespace tyke
{
    /**
     * @brief 可配置上限的字节计数器（不可拷贝；每个账本一个实例）。
     *
     * 语义与 Rust `CounterInner` 逐项对齐：`limit == 0` 时直接 `fetch_add`；
     * 否则 CAS 循环，`n > limit || current > limit - n` 计 `rejected` 并拒绝；
     * `release` 为饱和减法（调用方账本不平衡时不回绕）。
     */
    class BudgetCounter
    {
    public:
        BudgetCounter() = default;
        BudgetCounter(const BudgetCounter &) = delete;
        BudgetCounter &operator=(const BudgetCounter &) = delete;

        /// @brief 原子占用 `n` 字节；`limit == 0` 表示不限制。失败计入 `rejected`。
        bool try_reserve(const size_t n) noexcept
        {
            const size_t limit = limit_.load(std::memory_order_acquire);
            if (limit == 0)
            {
                const size_t now = used_.fetch_add(n, std::memory_order_acq_rel) + n;
                note_high_water(now);
                return true;
            }
            size_t current = used_.load(std::memory_order_acquire);
            for (;;)
            {
                if (n > limit || current > limit - n)
                {
                    rejected_.fetch_add(1, std::memory_order_relaxed);
                    return false;
                }
                if (used_.compare_exchange_weak(current, current + n, std::memory_order_acq_rel,
                                                std::memory_order_acquire))
                {
                    note_high_water(current + n);
                    return true;
                }
            }
        }

        /// @brief 归还 `n` 字节（饱和减法）。
        void release(const size_t n) noexcept
        {
            size_t current = used_.load(std::memory_order_acquire);
            for (;;)
            {
                const size_t next = current > n ? current - n : 0;
                if (used_.compare_exchange_weak(current, next, std::memory_order_acq_rel,
                                                std::memory_order_acquire))
                {
                    return;
                }
            }
        }

        /// @brief 设置上限（字节，0 = 不限制）；只影响后续占用。
        void set_limit(const size_t limit) noexcept
        {
            limit_.store(limit, std::memory_order_release);
        }

        [[nodiscard]] size_t limit() const noexcept
        {
            return limit_.load(std::memory_order_acquire);
        }

        [[nodiscard]] CounterSnapshot snapshot() const noexcept
        {
            CounterSnapshot s;
            s.limit      = limit_.load(std::memory_order_acquire);
            s.used       = used_.load(std::memory_order_acquire);
            s.high_water = high_water_.load(std::memory_order_acquire);
            s.rejected   = rejected_.load(std::memory_order_relaxed);
            return s;
        }

    private:
        void note_high_water(const size_t now) noexcept
        {
            size_t peak = high_water_.load(std::memory_order_acquire);
            while (now > peak)
            {
                if (high_water_.compare_exchange_weak(peak, now, std::memory_order_acq_rel,
                                                      std::memory_order_acquire))
                {
                    return;
                }
            }
        }

        std::atomic<size_t> limit_{0};
        std::atomic<size_t> used_{0};
        std::atomic<size_t> high_water_{0};
        std::atomic<uint64_t> rejected_{0};
    };

    /// @brief 服务端级预算：待派发与待写分开计费。
    struct ServerBudget
    {
        BudgetCounter dispatch;
        BudgetCounter write;

        [[nodiscard]] ServerBudgetSnapshot snapshot() const noexcept
        {
            ServerBudgetSnapshot s;
            s.dispatch = dispatch.snapshot();
            s.write    = write.snapshot();
            return s;
        }
    };

    /// @brief 进程级预算单例（函数内静态，避免跨 TU 初始化顺序问题）。
    inline BudgetCounter &ProcessBudget() noexcept
    {
        static BudgetCounter counter;
        return counter;
    }

    /// @brief 标记"当前线程正处于过载回调中、目标为哪条连接"。
    ///
    /// 过载回包经 `SendToClient` 入队时据此跳过跨连接写预算（仅受每连接上限
    /// 约束），并在 AF_UNIX 后端置 `closing` 进入优雅关闭。
    inline thread_local const void *g_overload_target = nullptr;

    struct OverloadScope
    {
        const void *prev_target = nullptr;
        explicit OverloadScope(const void *target) noexcept : prev_target(g_overload_target)
        {
            g_overload_target = target;
        }
        ~OverloadScope() { g_overload_target = prev_target; }
        OverloadScope(const OverloadScope &)            = delete;
        OverloadScope &operator=(const OverloadScope &) = delete;
    };

    /// @brief 尝试重新投递一条因线程池拒绝而被推迟的排空任务（单次 O(1)）。
    TYKE_API void WakeDeferredDispatch() noexcept;

    /// @brief 是否仍有被推迟的排空任务待唤醒（供 IOCP worker 决定有限等待）。
    [[nodiscard]] TYKE_API bool HasDeferredDispatch() noexcept;
} // namespace tyke
