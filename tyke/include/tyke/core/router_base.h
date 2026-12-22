/**
 * @file router_base.h
 * @brief 路由器模板基类 (C++17)
 * @author Nick
 * @date 2026/04/19
 *
 * 使用CRTP模式提取请求/响应路由器的公共逻辑，包括路由表管理和路由查找功能。
 *
 * C++17特性:
 * - 使用std::string_view优化GetRouteEntry参数
 * - 使用if初始化语句简化find操作
 */

#pragma once

#include <memory>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>

#include "tyke/common/log_def.h"

namespace tyke
{
    /** @brief 路由器模板基类 (CRTP模式)。
     * @tparam RouterGroupType 路由分组类型（RequestRouterGroup 或 ResponseRouterGroup）。
     *
     * 管理路由表（全局 flat map）和根分组树。路由匹配为 O(1) 哈希查找。
     *
     * @note 并发约定：路由通常在框架初始化期注册、运行期只读；为支持运行期注册，
     *       路由表以 shared_ptr<RouteEntry> 存储（rehash 不会使已返回指针失效），
     *       并用共享读-写锁保护查找与写入（读路径可并行，写路径互斥）。
     */
    template<typename RouterGroupType>
    class RouterBase
    {
    public:
        using RouteEntry = typename RouterGroupType::RouteEntry;
        /** @brief 路由条目的共享所有权指针（生命周期安全的关键）。 */
        using RouteEntryPtr = std::shared_ptr<RouteEntry>;

        RouterBase()
        {
            route_mutex_ = std::make_shared<std::shared_mutex>();
            root_group_  = std::make_shared<RouterGroupType>("", &route_table_, route_mutex_);
            LOG_DEBUG("RouterBase initialized");
        }

        ~RouterBase() = default;

        /** @brief 获取根路由分组，用于构建分组树。 */
        std::shared_ptr<RouterGroupType> GetRoot()
        {
            return root_group_;
        }

        /** @brief 按完整路径查找路由条目。
         * @param path 路由完整路径。
         * @return 路由条目的 shared_ptr，未找到返回空指针。
         *
         * @note 读锁保护查找本身。返回 **shared_ptr** 而不是裸指针是必须的：
         *       运行期重新注册同一路径时，路由表里的条目会被整体替换
         *       （operator[] 覆盖 shared_ptr）。若只返回 `get()`，分发线程在
         *       释放读锁后继续使用这个指针，而重新注册线程可能已经销毁了旧
         *       条目 —— 典型的 use-after-free。分发器只在“查找 + 执行整个
         *       过滤器链”期间持有该 shared_ptr 即可保证条目存活。
         */
        RouteEntryPtr GetRouteEntry(std::string_view path)
        {
            std::shared_lock<std::shared_mutex> lk(*route_mutex_);
            if (auto it = route_table_.find(std::string(path)); it != route_table_.end())
            {
                LOG_DEBUG("Route entry found: path={}", path);
                return it->second;
            }
            LOG_WARN("Route entry not found: path={}", path);
            return nullptr;
        }

    private:
        std::unordered_map<std::string, std::shared_ptr<RouteEntry>> route_table_;
        std::shared_ptr<std::shared_mutex> route_mutex_;
        std::shared_ptr<RouterGroupType> root_group_;
    };
} // namespace tyke
