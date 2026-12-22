/**
 * @file context.cpp
 * @brief 上下文体系实现：取消、超时、值传递。
 *
 * 本文件实现上下文系统的所有类型：
 * - EmptyContext: 空上下文（根上下文）
 * - CancelContext: 可取消上下文
 * - TimerContext: 超时上下文
 * - ValueContext: 值上下文
 *
 * 对象的获取与归还统一走 tyke::context::ContextFactory（core/context_factory.h），
 * 它持有三种类型各自的对象池并返回 `pair<ContextPtr, cancel_func>`。
 * 本文件不含任何对象池逻辑，也不提供自由函数形式的创建入口。
 *
 * @see context.h
 * @author Nick
 * @date 2026/04/26
 */

#include "tyke/component/context.h"

#include <vector>

#include "tyke/common/log_def.h"
#include "tyke/component/thread_pool.h"
#include "tyke/component/timing_wheel.h"

namespace tyke
{
    // ============================================================================
    // EmptyContext 实现
    // ============================================================================

    /**
     * @brief 获取截止时间
     *
     * 空上下文没有截止时间。
     *
     * @return std::nullopt 始终返回空
     */
    std::optional<std::chrono::system_clock::time_point> EmptyContext::Deadline() const
    {
        return std::nullopt;
    }

    /**
     * @brief 检查是否已完成
     *
     * 空上下文永远不会取消。
     *
     * @return false 始终返回false
     */
    bool EmptyContext::IsDone() const
    {
        return false;
    }

    /**
     * @brief 获取取消原因
     *
     * @return ContextError::kNone 始终返回无错误
     */
    ContextError EmptyContext::Err() const
    {
        return ContextError::kNone;
    }

    /**
     * @brief 等待完成
     *
     * 空上下文永远不会完成，此方法立即返回。
     */
    void EmptyContext::Wait() const
    {
    }

    /**
     * @brief 获取值
     *
     * 空上下文没有值。
     *
     * @return 空的std::any
     */
    std::any EmptyContext::Value(const void * /*key*/) const
    {
        return {};
    }

    /**
     * @brief 重置
     *
     * 空上下文无需重置。
     */
    void EmptyContext::Reset()
    {
    }

    // ============================================================================
    // CancelContext 实现
    // ============================================================================

    /**
     * @brief 构造函数
     *
     * 初始化取消状态。
     */
    CancelContext::CancelContext() : state_(std::make_shared<CancelState>())
    {
    }

    /**
     * @brief 初始化
     *
     * 设置父上下文，并建立**双向**的取消传播关系：
     * - 父已取消 → 子立即取消
     * - 子登记到父的 `children` 表 → 之后父被取消时级联到子（新增）。
     *
     * 登记用 `weak_ptr`：父不能拖住无人引用的子上下文，否则一个早已没人
     * 用的子上下文会活到父被销毁为止——那比"不级联"更难查。
     *
     * @param parent 父上下文
     */
    void CancelContext::Init(ContextPtr parent)
    {
        parent_ = std::move(parent);
        if (!parent_)
        {
            return;
        }

        if (parent_->IsDone())
        {
            // 父已经结束了：不必登记，直接继承状态。
            Cancel(parent_->Err());
            return;
        }

        // 找到最近的可取消祖先（含父自身，或穿过 ValueContext 的转发链）。
        // 只有 CancelContext（及其派生 TimerContext）能被级联取消；
        // Background 没有取消状态。
        auto *parent_cancel = parent_->AsCancelContext();
        if (parent_cancel == nullptr)
        {
            return;
        }

        const auto self = std::dynamic_pointer_cast<CancelContext>(shared_from_this());
        if (!self)
        {
            // 不是由 shared_ptr 管理的实例（例如栈上对象）：无法安全地
            // 被弱引用，放弃级联，但父→子的即时传播仍然有效。
            return;
        }

        {
            std::lock_guard<std::mutex> lock(parent_cancel->state_->mu);
            const CancelToken token =
                parent_cancel->state_->next_token.fetch_add(1, std::memory_order_relaxed);
            parent_cancel->state_->children[token] = self;
            state_->parent_token                   = token;
            state_->parent_state                   = parent_cancel->state_;
        }
    }

    /**
     * @brief 重置
     *
     * 清除取消状态和父上下文，供对象池复用。
     *
     * 必须先从父的 `children` 表里摘掉自己：对象池会把同一个实例复用给
     * 一个全新的上下文，若不摘除，父下次取消时会去唤醒一个"已经变成别人"
     * 的实例。
     *
     * 父链的摘除用 `ReleaseParentChain()` 迭代完成：直接
     * `parent_.reset()` 会让深链退化成 N 层析构递归，层数一多即
     * `STATUS_STACK_OVERFLOW`。
     */
    void CancelContext::Reset()
    {
        CancelStatePtr parent_state;
        CancelToken parent_token = kInvalidCancelToken;
        {
            std::lock_guard<std::mutex> lock(state_->mu);
            parent_state = state_->parent_state.lock();
            parent_token = state_->parent_token;
        }

        if (parent_state && parent_token != kInvalidCancelToken)
        {
            std::lock_guard<std::mutex> lock(parent_state->mu);
            parent_state->children.erase(parent_token);
        }

        state_->Reset();
        ReleaseParentChain();
    }

    /**
     * @brief 迭代拆解父链
     *
     * 从 `this` 开始沿父链向上，只把**唯一持有**的那一段逐级摘下来，攒进
     * 局部 vector。因为每一层的 `parent_` 都在这条路径上被清空，所以 vector
     * 析构时每个节点的删除器看到的 `parent_` 已经是空的，不会继续递归——
     * 整段析构是平坦的。
     *
     * 判据 `use_count() == 1`：进入循环时，本节点对父的引用已在上一轮
     * （或函数开头）`reset()` 掉，所以 `cur` 上的计数就是全局持有者数量。
     * 等于 1 表示只有当前这个临时变量还在引用它，可以安全摘除它自己的
     * `parent_`；大于 1 表示业务代码还持有它，它仍需父级委托
     * （`Deadline()` / `Value()` 都靠 `parent_`），此时必须停手，留给那个
     * 持有者将来释放时再拆。
     */
    void CancelContext::ReleaseParentChain()
    {
        std::vector<std::shared_ptr<CancelContext>> detached;

        // 先把自己这一层的 parent_ 交出来
        std::shared_ptr<CancelContext> cur = std::dynamic_pointer_cast<CancelContext>(parent_);
        parent_.reset();

        while (cur)
        {
            // 还有别的持有者 → 停手，留给它将来释放时继续拆
            if (cur.use_count() > 1)
            {
                break;
            }

            // 把 cur 的上一层摘下来，再释放 cur（此时 cur 的 parent_ 已空）
            std::shared_ptr<CancelContext> next = std::dynamic_pointer_cast<CancelContext>(cur->parent_);
            cur->parent_.reset();
            detached.push_back(std::move(cur));
            cur = std::move(next);
        }

        // detached 里每个节点的 parent_ 都已被清空 → 这里的析构是平坦的
    }

    /**
     * @brief 获取截止时间
     *
     * 委托给父上下文。
     *
     * @return 父上下文的截止时间，或nullopt
     */
    std::optional<std::chrono::system_clock::time_point> CancelContext::Deadline() const
    {
        return parent_ ? parent_->Deadline() : std::nullopt;
    }

    /**
     * @brief 检查是否已完成
     *
     * @return true 已取消
     * @return false 未取消
     */
    bool CancelContext::IsDone() const
    {
        return state_->atomic_done.load(std::memory_order_acquire);
    }

    /**
     * @brief 获取取消原因
     *
     * @return ContextError 取消原因
     */
    ContextError CancelContext::Err() const
    {
        std::lock_guard<std::mutex> lock(state_->mu);
        return state_->err;
    }

    /**
     * @brief 等待完成
     *
     * 阻塞直到上下文被取消。
     */
    void CancelContext::Wait() const
    {
        if (IsDone())
            return;
        std::unique_lock<std::mutex> lock(state_->mu);
        state_->cv.wait(lock, [this] {
            return state_->atomic_done.load(std::memory_order_acquire);
        });
    }

    /**
     * @brief 获取值
     *
     * 委托给父上下文。
     *
     * @param key 键
     * @return 值
     */
    std::any CancelContext::Value(const void *key) const
    {
        return parent_ ? parent_->Value(key) : std::any();
    }

    /**
     * @brief 触发取消
     *
     * 设置取消原因，通知所有等待者，并异步调用所有已注册的回调。
     * 回调被提交到全局线程池执行。
     *
     * ## 级联采用迭代实现
     *
     * 级联若写成递归（对每个子上下文调 `child->Cancel()`，子再调孙），
     * 深度 N 的链就是 N 层栈帧，每层约占 500 字节。Windows 默认 1MB 栈下
     * 约两千层即 `STATUS_STACK_OVERFLOW`（不是异常，`try/catch` 拦截不到）。
     * "每个元素派生一个子上下文"的循环（批量任务、递归目录扫描、
     * map-reduce 分片）都可能达到这个量级。
     *
     * 迭代实现语义完全不变，且栈占用从 O(深度) 降到 O(1)。
     *
     * @param err 取消原因
     */
    void CancelContext::Cancel(const ContextError err) const
    {
        // 待处理队列（显式栈）。用 shared_ptr 保证遍历期间节点不被销毁。
        std::vector<std::shared_ptr<CancelContext>> pending;
        std::unordered_map<CancelToken, std::function<void()>> cbs;

        // 本节点：接管状态。`children` 直接进入待处理队列。
        const auto self = std::const_pointer_cast<CancelContext>(
            std::static_pointer_cast<const CancelContext>(shared_from_this()));
        if (!self->TakeCancelState(err, cbs, pending))
        {
            return; // 已被取消过
        }

        while (true)
        {
            // 跑本节点的回调
            for (auto &[token, cb] : cbs)
            {
                if (cb)
                {
                    // 线程池可能拒绝（队列满 / 已 Stop）。**不能**丢弃回调：
                    // 取消回调的语义要求是"保证被调用"，而不是"尽快被调用"；
                    // 队列腾空后也不会重试，依赖取消回调做资源释放的代码将
                    // 永远不会执行。
                    //
                    // 退化策略：拒绝时同步内联执行。取消回调通常是轻量的资源释放
                    // （关 fd、置标志），内联执行的代价远小于"永远不执行"。
                    //
                    // @note 内联执行意味着用户回调会在 Cancel() 的调用线程上跑。
                    //       取消回调里**不要**获取调用 Cancel() 的那把锁，否则死锁。
                    if (const auto enqueued = GetGlobalThreadPool().Enqueue(cb); !enqueued)
                    {
                        LOG_WARN("Thread pool rejected cancel callback, running inline");
                        try
                        {
                            cb();
                        }
                        catch (const std::exception &e)
                        {
                            LOG_ERROR("Inline cancel callback threw: {}", e.what());
                        }
                        catch (...)
                        {
                            LOG_ERROR("Inline cancel callback threw unknown exception");
                        }
                    }
                }
            }
            cbs.clear();

            // 取下一个待处理的上下文；队列空就结束
            if (pending.empty())
            {
                break;
            }
            auto current = std::move(pending.back());
            pending.pop_back();

            // 已被取消过（例如两条路径同时取消同一棵子树）：跳过
            if (!current->TakeCancelState(err, cbs, pending))
            {
                continue;
            }
        }
    }

    /**
     * @brief 接管本节点的取消状态
     */
    bool CancelContext::TakeCancelState(const ContextError err,
                                        std::unordered_map<CancelToken, std::function<void()>> &cbs,
                                        std::vector<std::shared_ptr<CancelContext>> &children)
    {
        {
            std::lock_guard<std::mutex> lock(state_->mu);
            if (state_->err != ContextError::kNone)
            {
                return false; // 已被取消过
            }
            state_->err = err;
            state_->atomic_done.store(true, std::memory_order_release);
            cbs = std::move(state_->callbacks);
            state_->callbacks.clear();

            // 弱引用升级为强引用，保证遍历期间节点不被销毁；同时清空表，
            // 避免同一子树被两条路径重复处理。
            children.reserve(children.size() + state_->children.size());
            for (auto &[token, weak] : state_->children)
            {
                if (auto child = weak.lock())
                {
                    children.push_back(std::move(child));
                }
            }
            state_->children.clear();
        }
        state_->cv.notify_all();
        return true;
    }

    /**
     * @brief 注册取消回调
     *
     * @param cb 回调函数
     * @return CancelToken 令牌，用于注销
     *
     * @note 若上下文已取消（done），不再注册回调 —— 这种回调永远不会被执行，
     *       反而会残留在 callbacks 表中无人清理。返回 kInvalidCancelToken 表示未注册。
     */
    CancelToken CancelContext::RegisterCallback(std::function<void()> cb) const
    {
        {
            std::unique_lock<std::mutex> lock(state_->mu);
            if (state_->atomic_done.load(std::memory_order_acquire))
            {
                // 上下文已取消：回调此时注册将永不执行且残留在表中。
                // 改为"已取消则立即生效"——解锁后在锁外同步执行一次，保证使用方
                // 依赖的"取消/超时回调"不会丢失（避免请求永久挂起）。
                lock.unlock();
                if (cb)
                {
                    cb();
                }
                return kInvalidCancelToken;
            }
            CancelToken token = state_->next_token.fetch_add(1, std::memory_order_relaxed);
            state_->callbacks.emplace(token, std::move(cb));
            return token;
        }
    }

    /**
     * @brief 注销回调
     *
     * @param token 令牌
     */
    void CancelContext::UnregisterCallback(const CancelToken token) const
    {
        std::lock_guard<std::mutex> lock(state_->mu);
        state_->callbacks.erase(token);
    }

    /**
     * @brief 当前登记在案的存活子上下文数量（诊断用，O(n)）。
     */
    size_t CancelContext::ChildCount() const
    {
        std::lock_guard<std::mutex> lock(state_->mu);
        size_t alive = 0;
        for (const auto &[token, weak] : state_->children)
        {
            if (!weak.expired())
            {
                ++alive;
            }
        }
        return alive;
    }

    /**
     * @brief 子上下文表中的原始条目数，含已失效的（诊断用，O(1)）。
     */
    size_t CancelContext::ChildTableSize() const
    {
        std::lock_guard<std::mutex> lock(state_->mu);
        return state_->children.size();
    }

    // ============================================================================
    // TimerContext 实现
    // ============================================================================

    /**
     * @brief 构造函数
     */
    TimerContext::TimerContext() = default;

    /**
     * @brief 初始化超时上下文
     *
     * 设置截止时间，与父上下文的截止时间比较取较早者。
     *
     * @param parent 父上下文
     * @param deadline 截止时间
     */
    void TimerContext::Init(ContextPtr parent, const std::chrono::system_clock::time_point deadline)
    {
        CancelContext::Init(std::move(parent));

        // 与父上下文的截止时间比较，取较早者。
        //
        // Deadline() 是虚函数、每次返回一个新的 optional，调用两次会读到两次
        // 不同的快照（父上下文的截止时间可能已被其它线程改写）；先取一次。
        auto effective_deadline = deadline;
        if (parent_)
        {
            if (const auto parent_deadline = parent_->Deadline(); parent_deadline && *parent_deadline < effective_deadline)
            {
                effective_deadline = *parent_deadline;
            }
        }
        deadline_ = effective_deadline;
        timer_activated_.store(false, std::memory_order_relaxed);
        timer_id_.store(0, std::memory_order_relaxed);
    }

    /**
     * @brief 激活定时器
     *
     * 向全局时间轮注册到期回调，到期时自动调用Cancel。
     * 使用weak_ptr防止循环引用。
     */
    void TimerContext::ActivateTimer()
    {
        // 防止重复激活
        if (timer_activated_.load(std::memory_order_acquire))
            return;

        if (IsDone())
            return;

        std::weak_ptr<TimerContext> weak;
        try
        {
            weak = std::weak_ptr<TimerContext>(std::static_pointer_cast<TimerContext>(shared_from_this()));
        }
        catch (const std::bad_weak_ptr &)
        {
            LOG_ERROR("TimerContext::ActivateTimer called without shared_ptr management");
            return;
        }

        // 将系统时钟截止时间转换为稳态时钟
        const auto steady_now      = std::chrono::steady_clock::now();
        const auto sys_now         = std::chrono::system_clock::now();
        const auto steady_deadline = steady_now + (deadline_ - sys_now);

        // 向全局时间轮注册到期回调
        const auto tid = GetGlobalTimingWheel().AddTaskAt(steady_deadline,
                                                          [weak = std::move(weak)]() {
                                                              if (const auto ctx = weak.lock())
                                                              {
                                                                  ctx->Cancel(ContextError::kDeadlineExceeded);
                                                              }
                                                          });

        // 超时机制注册失败必须是一个**可见的错误**，不能退化成静默空操作：
        // 所有依赖它的超时保护（RPC timeout_ms、连接池 acquire_timeout_ms）
        // 都会一起失灵，表现为"程序卡住不返回"。
        if (tid == TimingWheel::kInvalidTimerId)
        {
            LOG_ERROR("Failed to register deadline timer: timing wheel not initialized, "
                      "cancelling context immediately");
            timer_id_.store(TimingWheel::kInvalidTimerId, std::memory_order_release);
            // 立即按"已超时"处理，让等待方拿到确定的结果而不是永久挂起。
            Cancel(ContextError::kDeadlineExceeded);
            return;
        }

        timer_id_.store(tid, std::memory_order_release);
        timer_activated_.store(true, std::memory_order_release);
    }

    /**
     * @brief 撤销时间轮中尚未到期的定时器任务。
     */
    void TimerContext::CancelTimer()
    {
        if (const auto id = timer_id_.load(std::memory_order_acquire); id != 0)
        {
            GetGlobalTimingWheel().CancelTask(id);
            timer_id_.store(0, std::memory_order_release);
        }
        timer_activated_.store(false, std::memory_order_release);
    }

    /**
     * @brief 重置
     *
     * 取消定时器并重置所有状态。
     */
    void TimerContext::Reset()
    {
        CancelTimer();
        deadline_ = {};
        CancelContext::Reset();
    }

    /**
     * @brief 获取截止时间
     *
     * @return 截止时间
     */
    std::optional<std::chrono::system_clock::time_point> TimerContext::Deadline() const
    {
        return deadline_;
    }

    // ============================================================================
    // ValueContext 实现
    // ============================================================================

    /**
     * @brief 构造函数
     */
    ValueContext::ValueContext() = default;

    /**
     * @brief 设置父上下文和键值对
     *
     * @param parent 父上下文
     * @param key 键
     * @param value 值
     */
    void ValueContext::Set(ContextPtr parent, const void *key, std::any value)
    {
        parent_ = std::move(parent);
        key_    = key;
        value_  = std::move(value);
    }

    /**
     * @brief 重置
     *
     * 清除所有状态，供对象池复用。
     */
    void ValueContext::Reset()
    {
        parent_.reset();
        key_ = nullptr;
        value_.reset();
    }

    /**
     * @brief 获取截止时间
     *
     * 委托给父上下文。
     */
    std::optional<std::chrono::system_clock::time_point> ValueContext::Deadline() const
    {
        return parent_ ? parent_->Deadline() : std::nullopt;
    }

    /**
     * @brief 检查是否已完成
     *
     * 委托给父上下文。
     */
    bool ValueContext::IsDone() const
    {
        return parent_ ? parent_->IsDone() : false;
    }

    /**
     * @brief 获取取消原因
     *
     * 委托给父上下文。
     */
    ContextError ValueContext::Err() const
    {
        return parent_ ? parent_->Err() : ContextError::kNone;
    }

    /**
     * @brief 等待完成
     *
     * 委托给父上下文。
     */
    void ValueContext::Wait() const
    {
        if (parent_)
            parent_->Wait();
    }

    /**
     * @brief 获取值
     *
     * 如果键匹配则返回本地值，否则委托给父上下文。
     *
     * @param key 键
     * @return 值
     */
    std::any ValueContext::Value(const void *key) const
    {
        if (key == key_)
            return value_;
        return parent_ ? parent_->Value(key) : std::any();
    }
} // namespace tyke
