/**
 * @file ipc_budget.cpp
 * @brief 进程级容量预算与延迟派发唤醒的实现（内部）。
 */

#include "tyke/ipc/ipc_budget.h"

#include "tyke/ipc/ipc_dispatch_queue.h"

namespace tyke
{
    void SetProcessBudgetLimit(const size_t limit)
    {
        ProcessBudget().set_limit(limit);
    }

    CounterSnapshot GetProcessBudgetSnapshot()
    {
        return ProcessBudget().snapshot();
    }

    void WakeDeferredDispatch() noexcept
    {
        PerConnectionDispatcher::WakeDeferred();
    }

    bool HasDeferredDispatch() noexcept
    {
        return PerConnectionDispatcher::HasDeferred();
    }
} // namespace tyke
