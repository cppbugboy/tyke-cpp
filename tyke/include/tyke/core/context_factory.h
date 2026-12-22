/**
 * @file context_factory.h
 * @brief Context 工厂类。封装对象池管理逻辑，提供统一的创建接口。
 *
 * 全项目**唯一**的上下文创建入口。返回值统一是
 * `std::pair<ContextPtr, std::function<void()>>`：拿到上下文的同时就拿到
 * 取消函数，调用方能显式释放，不必依赖"上下文析构时顺带取消"这一隐含约定。
 */

#pragma once

#include <functional>
#include <memory>

#include "tyke/component/context.h"
#include "tyke/component/object_pool.h"

namespace tyke::context
{
    /** @brief Context 工厂类。提供统一的上下文创建接口，内部管理对象池。 */
    class ContextFactory
    {
    public:
        ContextFactory() = delete;

        /** @brief 获取根上下文（永不被取消的顶层上下文）。 */
        static ContextPtr Background();

        /** @brief 创建可取消的子上下文。
         * @param parent 父上下文。
         * @return pair<子上下文, 取消函数>。调用取消函数即取消该子上下文及所有派生上下文。
         */
        static std::pair<ContextPtr, std::function<void()>> WithCancel(const ContextPtr &parent);

        /** @brief 创建带截止时间的子上下文。
         * @param parent 父上下文。
         * @param deadline 绝对截止时间点，到期后自动取消。
         * @return pair<子上下文, 取消函数>。
         */
        static std::pair<ContextPtr, std::function<void()>> WithDeadline(const ContextPtr &parent,
                                                                         std::chrono::system_clock::time_point
                                                                             deadline);

        /** @brief 创建带超时时长的子上下文（相对于当前时间）。
         * @tparam Rep duration 的数值类型。
         * @tparam Period duration 的时间单位。
         * @param parent 父上下文。
         * @param timeout 超时时长。
         * @return pair<子上下文, 取消函数>。
         */
        template<typename Rep, typename Period>
        static std::pair<ContextPtr, std::function<void()>> WithTimeout(const ContextPtr &parent,
                                                                        std::chrono::duration<Rep, Period> timeout)
        {
            return WithDeadline(parent, std::chrono::system_clock::now() + timeout);
        }

        /** @brief 创建带键值对的子上下文。
         * @param parent 父上下文。
         * @param key 值的唯一键（指针地址）。
         * @param value 任意类型的值。
         * @return 子上下文 shared_ptr。
         */
        static ContextPtr WithValue(const ContextPtr &parent, const void *key, std::any value);

    private:
        /** @brief 回收 CancelContext 到对象池。 */
        static void ReleaseCancel(CancelContext *ctx);
        /** @brief 回收 TimerContext 到对象池。 */
        static void ReleaseTimer(TimerContext *ctx);
        /** @brief 回收 ValueContext 到对象池。 */
        static void ReleaseValue(ValueContext *ctx);

        /// @brief CancelContext 对象池（容量1024，故意泄漏）。
        ///
        /// 返回的 ContextPtr 删除器会访问这些池；若进程退出时仍有 ContextPtr
        /// 存活，对象析构会访问已销毁的池。用指针 + 首次使用时 new 规避。
        static ObjectPool<CancelContext> &CancelPool()
        {
            static ObjectPool<CancelContext> *pool = new ObjectPool<CancelContext>(1024);
            return *pool;
        }
        /** @brief TimerContext 对象池（容量1024，故意泄漏）。 */
        static ObjectPool<TimerContext> &TimerPool()
        {
            static ObjectPool<TimerContext> *pool = new ObjectPool<TimerContext>(1024);
            return *pool;
        }
        /** @brief ValueContext 对象池（容量1024，故意泄漏）。 */
        static ObjectPool<ValueContext> &ValuePool()
        {
            static ObjectPool<ValueContext> *pool = new ObjectPool<ValueContext>(1024);
            return *pool;
        }
    };
} // namespace tyke::context
