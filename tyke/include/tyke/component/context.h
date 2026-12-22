/**
 * @file context.h
 * @brief 上下文体系：取消、超时、值传递。
 *
 * 本文件定义了一个类似 Go 语言 context 包的上下文系统，
 * 支持取消传播、截止时间和键值携带。
 *
 * @section features 主要特性
 * - EmptyContext: 根上下文（永不取消、无截止时间）
 * - CancelContext: 手动取消，支持回调注册
 * - TimerContext: 在截止时间/超时后自动取消
 * - ValueContext: 键值对传播
 * - 线程安全操作
 *
 * @section usage 使用示例
 *
 * @warning 本文件只**定义类型**，不提供任何创建入口。
 *          所有上下文的获取都必须走 `tyke::context::ContextFactory`
 *          （见 tyke/core/context_factory.h）——它持有对象池，
 *          并返回 `pair<ContextPtr, cancel_func>`，让调用方拿得到取消函数。
 *
 * @code
 * #include "tyke/core/context_factory.h"
 *
 * // 可取消上下文
 * auto [ctx, cancel] = tyke::context::ContextFactory::WithCancel(parent);
 *
 * // 超时上下文
 * auto [tctx, tcancel] = tyke::context::ContextFactory::WithTimeout(parent, std::chrono::seconds(5));
 *
 * // 检查是否完成
 * if (ctx->IsDone()) {
 *     auto err = ctx->Err();
 * }
 *
 * // 等待取消
 * ctx->Wait();
 *
 * cancel();   // 显式取消
 * @endcode
 *
 * @see tyke/core/context_factory.h
 * @author Nick
 * @date 2026/04/26
 */

#pragma once

#include "tyke/common/tyke_export.h"

#include <any>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <vector>

#include "tyke/component/object_pool.h"

namespace tyke
{
    /**
     * @brief 上下文错误码枚举
     *
     * 表示上下文被取消的原因。
     */
    enum class ContextError
    {
        kNone = 0,         ///< 上下文仍然活跃
        kCanceled,         ///< 上下文被手动取消
        kDeadlineExceeded, ///< 上下文截止时间已过
    };

    /**
     * @brief 前置声明
     */
    class Context;
    class CancelContext;
    using ContextPtr = std::shared_ptr<Context>; ///< 上下文指针类型

    using CancelToken                         = uint64_t; ///< 取消回调令牌类型
    constexpr CancelToken kInvalidCancelToken = 0;        ///< 无效取消令牌

    /**
     * @brief 取消状态共享结构
     *
     * 保存取消管理的内部状态，包括条件变量、错误码和回调列表。
     */
    struct CancelState
    {
        mutable std::mutex mu;                                            ///< 保护所有字段的互斥锁
        mutable std::condition_variable cv;                               ///< 用于Wait()的条件变量
        std::atomic<bool> atomic_done{false};                             ///< 完成状态的快速检查
        ContextError err{ContextError::kNone};                            ///< 取消原因
        std::atomic<CancelToken> next_token{1};                           ///< 下一个回调令牌
        std::unordered_map<CancelToken, std::function<void()>> callbacks; ///< 已注册的回调

        /**
         * @brief 已派生的子上下文
         *
         * 子上下文在 `Init(parent)` 时把自己登记到父的这张表里；父被取消时
         * 逐个向下传播。用 `weak_ptr` 而不是 `shared_ptr`：子上下文的生命
         * 周期必须仍由调用方决定——若父持有强引用，一个早已无人使用的子
         * 上下文会活到父被销毁为止，这比"不级联"更糟。
         *
         * 键是令牌而非下标，因为子上下文可能在任意时刻 `Reset()` 并被对象池
         * 复用，需要能精确地把自己摘掉。
         */
        std::unordered_map<CancelToken, std::weak_ptr<CancelContext>> children;

        /// @brief 本上下文在**父**的 children 表中的令牌（用于 Reset 时摘除）。
        CancelToken parent_token = kInvalidCancelToken;

        /// @brief 父上下文的取消状态（弱引用），Reset 时用它摘除自己的登记。
        std::weak_ptr<CancelState> parent_state;

        /**
         * @brief 重置取消状态
         *
         * 清除所有状态，供对象池复用。
         */
        void Reset()
        {
            std::lock_guard<std::mutex> lock(mu);
            atomic_done = false;
            err         = ContextError::kNone;
            next_token  = 1;
            callbacks.clear();
            // children 不能在这里清：那些子上下文仍然认为自己的父是本人。
            // 真正的摘除发生在 CancelContext::Reset()，它会逐个通知子上下文
            // 本父已失效（置空其 parent_），因此这里只清令牌。
            parent_token = kInvalidCancelToken;
        }
    };

    using CancelStatePtr = std::shared_ptr<CancelState>; ///< 取消状态指针类型

    /**
     * @brief 上下文核心接口
     *
     * 定义所有上下文类型的公共接口，包括截止时间检查、取消、等待和值检索。
     */
    class TYKE_API Context
    {
    public:
        virtual ~Context() = default;

        Context(const Context &)            = delete;
        Context &operator=(const Context &) = delete;
        Context(Context &&)                 = delete;
        Context &operator=(Context &&)      = delete;

        /**
         * @brief 获取截止时间
         *
         * @return std::optional<std::chrono::system_clock::time_point>
         *         截止时间，如果没有设置返回nullopt
         */
        [[nodiscard]] virtual std::optional<std::chrono::system_clock::time_point> Deadline() const = 0;

        /**
         * @brief 检查上下文是否已完成
         *
         * @return true 上下文已被取消
         * @return false 上下文仍然活跃
         */
        [[nodiscard]] virtual bool IsDone() const = 0;

        /**
         * @brief 获取取消原因
         *
         * @return ContextError 取消原因，未取消返回kNone
         */
        [[nodiscard]] virtual ContextError Err() const = 0;

        /**
         * @brief 阻塞等待上下文完成
         */
        virtual void Wait() const = 0;

        /**
         * @brief 检索与给定键关联的值
         *
         * @param key 键指针
         * @return std::any 值，不存在返回空any
         */
        virtual std::any Value(const void *key) const = 0;

        /**
         * @brief 重置对象状态，供对象池使用
         */
        virtual void Reset() = 0;

        /**
         * @brief 返回最近的可取消祖先（含自身），没有则返回 nullptr
         *
         * 取消级联必须"穿透"纯转发上下文：`Cancel → Value → Cancel` 这条链
         * 里，子上下文只能登记到 ValueContext 背后的 CancelContext 上，
         * 否则父被取消时它不会跟着取消。
         *
         * 用虚函数而不是 `dynamic_cast`：`ValueContext` 能转发到祖先，
         * dynamic_cast 做不到（它只看静态类型）。
         */
        [[nodiscard]] virtual CancelContext *AsCancelContext() { return nullptr; }

    protected:
        Context() = default;
    };

    /**
     * @brief 空上下文
     *
     * 一个永远不会取消、没有截止时间或值的上下文。
     * 类似于Go语言中的context.Background()。
     */
    class EmptyContext final : public Context
    {
    public:
        [[nodiscard]] std::optional<std::chrono::system_clock::time_point> Deadline() const override;
        [[nodiscard]] bool IsDone() const override;
        [[nodiscard]] ContextError Err() const override;
        void Wait() const override;
        std::any Value(const void *key) const override;
        void Reset() override;
    };

    /**
     * @brief 可取消上下文
     *
     * 一个可以手动取消的上下文，支持注册在取消时调用的回调函数。
     */
    class TYKE_API CancelContext : public Context, public std::enable_shared_from_this<CancelContext>
    {
    public:
        /**
         * @brief 构造函数
         */
        CancelContext();

        ~CancelContext() override = default;

        /**
         * @brief 从对象池初始化
         *
         * @param parent 父上下文，可为nullptr
         *
         * 两种方向的传播都在这里建立：
         * - **父已结束 → 子立即结束**
         * - **子登记到父**，使之后父被取消时能**级联**到子。
         */
        void Init(ContextPtr parent);

        void Reset() override;

        [[nodiscard]] CancelContext *AsCancelContext() override { return this; }

        [[nodiscard]] std::optional<std::chrono::system_clock::time_point> Deadline() const override;
        [[nodiscard]] bool IsDone() const override;
        [[nodiscard]] ContextError Err() const override;
        void Wait() const override;
        std::any Value(const void *key) const override;

        /**
         * @brief 触发取消
         *
         * 设置取消原因，并调用所有已注册的回调。
         * 回调在新的线程中异步执行。
         *
         * @param err 取消原因
         */
        void Cancel(ContextError err) const;

        /**
         * @brief 注册取消回调
         *
         * @param cb 回调函数
         * @return CancelToken 令牌，可用于注销
         */
        CancelToken RegisterCallback(std::function<void()> cb) const;

        /**
         * @brief 注销回调
         *
         * @param token 从RegisterCallback返回的令牌
         */
        void UnregisterCallback(CancelToken token) const;

        /**
         * @brief 当前登记在案的子上下文数量（诊断用）。
         *
         * 本方法用于观测这个数字是否随业务量稳定收敛，而不是单调上涨。
         * 它遍历全表做一次 `expired()` 过滤，是 **O(n)** 的，不要放进热路径。
         *
         * @return 仍存活的子上下文数量。
         */
        [[nodiscard]] size_t ChildCount() const;

        /**
         * @brief 表中总条目数，含已失效的（诊断用）。
         *
         * 与 `ChildCount()` 的差值就是"失效但尚未摘除"的条目数。正常情况下
         * 它应当是 0 或很小的常数；持续增长说明有子上下文既没被取消、也没
         * 走 `Reset()`，是泄漏的早期信号。
         *
         * @return 原始条目数（O(1)）。
         */
        [[nodiscard]] size_t ChildTableSize() const;

    protected:
        ContextPtr parent_;    ///< 父上下文
        CancelStatePtr state_; ///< 取消状态

    private:
        /**
         * @brief 接管本节点的取消状态
         *
         * 置 `err` / `atomic_done`、取走回调表、取走子表并清空，然后
         * `notify_all()`。若本节点**已经被取消过**则返回 false，调用方跳过它。
         *
         * 抽成独立函数是为了让 `Cancel()` 的 while 循环里每一层都做完全相同
         * 的三件事，而不必递归。
         *
         * @param err 取消原因
         * @param cbs [out] 本节点的回调（会被 `clear()` 后复用）
         * @param children [out] 本节点仍存活的子上下文
         * @return true 表示本次真的完成了取消；false 表示之前已取消
         */
        bool TakeCancelState(ContextError err,
                             std::unordered_map<CancelToken, std::function<void()>> &cbs,
                             std::vector<std::shared_ptr<CancelContext>> &children);

        /**
         * @brief 迭代拆解父链，避免深链递归析构爆栈
         *
         * `parent_` 是**强引用**，所以一条 N 层链在释放时会退化成 N 层嵌套
         * 析构：最后一层被释放 → 析构 → 它的引用计数归零 → 再析构上一层 →
         * …… 这就是 N 层析构递归，层数一多即 `STATUS_STACK_OVERFLOW`
         * （不是异常，`try/catch` 拦不住）。
         *
         * 本函数在 `Reset()` 里被调用，从 `this` 开始**沿父链向上**逐级摘除
         * `parent_`：只有当某层被**唯一**持有（`use_count()==2`，即父链里
         * 的引用 + 本函数的临时引用）时才摘，摘下来的节点放进一个局部
         * vector，它们的 `parent_` 也都已经被逐级清空，因此函数结束时这个
         * vector 析构是**平坦**的。
         *
         * @note 某层若还有别的持有者（`use_count()>2`），就**不摘**它的
         *       `parent_` —— 那个持有者仍需要父级委托（`Deadline()` /
         *       `Value()`）。此时由那个持有者将来释放时再继续拆，总递归
         *       深度仍是常数。
         */
        void ReleaseParentChain();
    };

    /**
     * @brief 超时上下文
     *
     * 一个在截止时间自动取消的上下文，继承自CancelContext。
     */
    class TYKE_API TimerContext : public CancelContext
    {
    public:
        /**
         * @brief 构造函数
         */
        TimerContext();

        ~TimerContext() override = default;

        /**
         * @brief 初始化超时上下文
         *
         * @param parent 父上下文
         * @param deadline 绝对截止时间
         *
         * 有效截止时间是给定截止时间和父上下文截止时间中较早的一个。
         */
        void Init(ContextPtr parent, std::chrono::system_clock::time_point deadline);

        /**
         * @brief 激活定时器
         *
         * 调用后上下文将在截止时间到达时自动调用Cancel(ContextError::kDeadlineExceeded)。
         * 重复调用此函数不会有副作用；若上下文已结束则不会注册。
         */
        void ActivateTimer();

        /**
         * @brief 撤销时间轮中尚未到期的定时器任务。
         *
         * 用于取消函数显式撤销定时器（如用户主动 Cancel 时），避免对象归还/复用后
         * 已到期的 weak_ptr 回调复活并误取消下一个复用该对象的 TimerContext。
         * 幂等：定时器均已取消或无定时器时为空操作。
         */
        void CancelTimer();

        void Reset() override;
        [[nodiscard]] std::optional<std::chrono::system_clock::time_point> Deadline() const override;

    private:
        std::chrono::system_clock::time_point deadline_; ///< 截止时间
        std::atomic<uint64_t> timer_id_{0};              ///< 时间轮定时器ID
        std::atomic<bool> timer_activated_{false};       ///< 定时器是否已激活
    };

    /**
     * @brief 值上下文
     *
     * 一个携带单个键值对的上下文，将所有其他操作委托给父上下文。
     */
    class TYKE_API ValueContext : public Context
    {
    public:
        /**
         * @brief 构造函数
         */
        ValueContext();

        /**
         * @brief 设置父上下文和键值对
         *
         * @param parent 父上下文
         * @param key 键（指针比较）
         * @param value 值
         */
        void Set(ContextPtr parent, const void *key, std::any value);

        void Reset() override;
        [[nodiscard]] std::optional<std::chrono::system_clock::time_point> Deadline() const override;
        [[nodiscard]] bool IsDone() const override;
        [[nodiscard]] ContextError Err() const override;
        void Wait() const override;
        std::any Value(const void *key) const override;

        /// @brief 穿透到父链上的可取消祖先，使 `Cancel → Value → Cancel` 能级联。
        [[nodiscard]] CancelContext *AsCancelContext() override
        {
            return parent_ ? parent_->AsCancelContext() : nullptr;
        }

    private:
        ContextPtr parent_;         ///< 父上下文
        const void *key_ = nullptr; ///< 键
        std::any value_;            ///< 值
    };
} // namespace tyke
