/**
 * @file context_factory.cpp
 * @brief 上下文工厂实现。提供 Background()、WithCancel、WithDeadline、WithTimeout、WithValue 等工厂方法。
 *
 * 工厂方法管理对象池（CancelContext、TimerContext、ValueContext），使用自定义删除器归还对象。
 * 每个工厂方法返回 ContextPtr + cancel函数的 pair，或仅返回 ContextPtr。
 *
 * @author Nick
 * @date 2026/04/26
 */

#include "tyke/core/context_factory.h"

namespace tyke::context
{
    /** @brief 获取全局 Background 上下文（永不取消、无截止时间）。 */
    ContextPtr ContextFactory::Background()
    {
        static const auto instance = std::make_shared<EmptyContext>();
        return instance;
    }

    /** @brief 将 CancelContext 归还对象池（先 Reset 后 Release）。 */
    void ContextFactory::ReleaseCancel(CancelContext *ctx)
    {
        if (ctx)
        {
            ctx->Reset();
            CancelPool().Release(ctx);
        }
    }

    /** @brief 将 TimerContext 归还对象池（先 Reset 取消定时器后 Release）。 */
    void ContextFactory::ReleaseTimer(TimerContext *ctx)
    {
        if (ctx)
        {
            ctx->Reset();
            TimerPool().Release(ctx);
        }
    }

    /** @brief 将 ValueContext 归还对象池（先 Reset 后 Release）。 */
    void ContextFactory::ReleaseValue(ValueContext *ctx)
    {
        if (ctx)
        {
            ctx->Reset();
            ValuePool().Release(ctx);
        }
    }

    /**
     * @brief 创建可取消上下文。
     *
     * 从 CancelPool() 获取 CancelContext，初始化后包装为 shared_ptr（自定义删除器归还池）。
     * 返回 cancel 函数，调用后触发 Cancel(ContextError::kCanceled)。
     *
     * @param parent 父上下文
     * @return pair<ContextPtr, cancel_func>
     */
    std::pair<ContextPtr, std::function<void()>> ContextFactory::WithCancel(const ContextPtr &parent)
    {
        CancelContext *raw = CancelPool().Acquire();

        auto ctx = std::shared_ptr<CancelContext>(raw, [](CancelContext *p) {
            ContextFactory::ReleaseCancel(p);
        });

        ctx->Init(parent);

        // 捕获强引用而非 weak_ptr：防止 cancel 被延迟调用时对象已归还对象池并被复用
        // 给下一个请求，导致误取消新请求的上下文。调用一次后 reset 释放引用，
        // 使对象能随业务引用的析构而正常归还对象池；重复调用（c 为空）为空操作。
        auto cancel_func = [c = ctx]() mutable {
            if (c)
            {
                c->Cancel(ContextError::kCanceled);
                c.reset();
            }
        };

        return {std::move(ctx), std::move(cancel_func)};
    }

    /**
     * @brief 创建带绝对截止时间的上下文。
     *
     * 从 TimerPool() 获取 TimerContext，使用 system_clock 截止时间初始化。
     *
     * @param parent 父上下文
     * @param deadline 系统时钟截止时间点
     * @return pair<ContextPtr, cancel_func>
     */
    std::pair<ContextPtr, std::function<void()>>
    ContextFactory::WithDeadline(const ContextPtr &parent, const std::chrono::system_clock::time_point deadline)
    {
        TimerContext *raw = TimerPool().Acquire();

        auto ctx = std::shared_ptr<TimerContext>(raw, [](TimerContext *p) {
            ContextFactory::ReleaseTimer(p);
        });

        ctx->Init(parent, deadline);

        // 必须真的把定时器注册进时间轮，否则 deadline_ 只是一个不起作用的字段：
        // 上下文永远是"未完成"，所有依赖它的超时保护（RPC timeout_ms、连接池
        // acquire_timeout_ms）都会一起失效，表现为"程序卡住不返回"。
        ctx->ActivateTimer();

        // 强引用 + 显式撤销定时器：cancel 时先撤销时间轮中尚未到期的任务，
        // 再触发取消；用强引用避免延迟 cancel 时对象已复用导致的误取消。调用后 reset 释放引用。
        auto cancel_func = [c = ctx]() mutable {
            if (c)
            {
                c->CancelTimer();
                c->Cancel(ContextError::kCanceled);
                c.reset();
            }
        };

        return {std::move(ctx), std::move(cancel_func)};
    }

    /** @brief 创建带相对超时的便捷工厂，等价于 WithDeadline(parent, now + timeout)。
     *  @note 模板实现位于 context_factory.h 头文件中。
     */
    // WithTimeout<Rep, Period> 为模板成员，实现在头文件中。

    /**
     * @brief 创建带键值对的上下文。
     *
     * 从 ValuePool() 获取 ValueContext，设置 parent + key + value。
     *
     * @param parent 父上下文
     * @param key 查找键（通常为静态全局变量地址）
     * @param value 关联值
     * @return ContextPtr
     */
    ContextPtr ContextFactory::WithValue(const ContextPtr &parent, const void *key, std::any value)
    {
        ValueContext *raw = ValuePool().Acquire();

        auto ctx = std::shared_ptr<ValueContext>(raw, [](ValueContext *p) {
            ContextFactory::ReleaseValue(p);
        });

        ctx->Set(parent, key, std::move(value));
        return ctx;
    }
} // namespace tyke::context
