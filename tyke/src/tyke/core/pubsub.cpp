/**
 * @file pubsub.cpp
 * @brief 发布/订阅模块实现。
 * @author Nick
 * @date 2026/09/17
 *
 * 订阅键为订阅方的监听器 async_uuid：服务端通过 SendAsync 向订阅者的
 * async_uuid 推送 kEvent 消息（复用框架的异步响应投递模型）。
 *
 * @section cow 写时复制
 *
 * 主题的订阅者集合用 `shared_ptr<const SubscriberSet>` 持有，写操作整体替换
 * （复制 + 修改 + 换指针），读操作只拷贝 `shared_ptr`。
 */

#include "tyke/core/pubsub.h"

#include <utility>
#include <vector>

#include "tyke/common/log_def.h"

namespace tyke::pubsub
{
    namespace
    {
        /// @brief 空集合（主题不存在时返回它，避免调用方判空指针）。
        const std::shared_ptr<const SubscriberSet> &EmptySet()
        {
            static const auto empty = std::make_shared<const SubscriberSet>();
            return empty;
        }
    } // namespace

    PubSub &PubSub::Instance()
    {
        // 故意泄漏，理由同 GetGlobalIpcServer()（见 ipc_server.h）。
        // 本对象会被断连回调使用，而断连回调可能在进程退出阶段被触发
        // （服务端单例析构 → Stop() → NotifyDisconnected），此时函数局部
        // static 的 PubSub 可能已经析构。
        static PubSub *instance = new PubSub();
        return *instance;
    }

    bool PubSub::Subscribe(const std::string &topic, const std::string &async_uuid,
                           const SubscriberOwner owner)
    {
        if (topic.empty() || async_uuid.empty())
        {
            LOG_WARN("PubSub Subscribe with empty topic/async_uuid, topic={}, async_uuid={}",
                     topic, async_uuid);
            return false;
        }

        std::lock_guard<std::mutex> lock(mutex_);

        const auto it = topic_subscribers_.find(topic);
        if (it == topic_subscribers_.end())
        {
            // 首次订阅：直接构造新集合。
            auto fresh = std::make_shared<SubscriberSet>();
            fresh->insert(async_uuid);
            topic_subscribers_.emplace(topic, std::move(fresh));
        }
        else if (it->second->count(async_uuid) == 0)
        {
            // 已存在该主题但还没有这个订阅者：写时复制。
            auto updated = std::make_shared<SubscriberSet>(*it->second);
            updated->insert(async_uuid);
            it->second = std::move(updated);
        }
        // 已订阅：幂等，不触发复制。

        // 归属无论如何都更新（重连后可能复用同一个监听器地址）。
        subscriber_owner_[async_uuid] = owner;

        LOG_DEBUG("PubSub Subscribe, async_uuid={}, topic={}, owner={}", async_uuid, topic, owner);
        return true;
    }

    void PubSub::Unsubscribe(const std::string &topic, const std::string &async_uuid)
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = topic_subscribers_.find(topic);
        if (it == topic_subscribers_.end() || it->second->count(async_uuid) == 0)
        {
            return;
        }

        auto updated = std::make_shared<SubscriberSet>(*it->second);
        updated->erase(async_uuid);
        if (updated->empty())
        {
            topic_subscribers_.erase(it);
        }
        else
        {
            it->second = std::move(updated);
        }
        // 该 async_uuid 若已不再订阅任何 topic，清掉归属映射，避免孤儿条目
        // 让 UnsubscribeAll 后续误清理（与 Go 侧 hasSubscriberLocked 对齐）。
        bool still_subscribed = false;
        for (const auto &[t, set] : topic_subscribers_)
        {
            if (set->count(async_uuid) != 0)
            {
                still_subscribed = true;
                break;
            }
        }
        if (!still_subscribed)
        {
            subscriber_owner_.erase(async_uuid);
        }
        LOG_DEBUG("PubSub Unsubscribe, async_uuid={}, topic={}", async_uuid, topic);
    }

    size_t PubSub::UnsubscribeAll(const SubscriberOwner owner)
    {
        if (owner == kNoOwner)
        {
            // kNoOwner 是"进程级订阅"的哨兵，不能拿它做批量清理。
            return 0;
        }

        std::lock_guard<std::mutex> lock(mutex_);

        // 短命控制连接（订阅用的同步短连接）关闭时，不能把订阅删掉。
        // Subscribe 携带的 listener async_uuid 是长期监听地址，订阅应转成
        // 进程级订阅继续生效——否则 Request::Subscribe() 建完即失效。
        if (control_owner_closed_.erase(owner) > 0)
        {
            size_t kept = 0;
            for (auto &[async_uuid, o] : subscriber_owner_)
            {
                if (o == owner)
                {
                    o = kNoOwner;
                    ++kept;
                }
            }
            if (kept > 0)
            {
                LOG_INFO("PubSub: control connection {} closed, {} subscriptions promoted to process-level",
                         owner, kept);
            }
            return 0;
        }

        std::vector<std::string> victims;
        for (const auto &[async_uuid, o] : subscriber_owner_)
        {
            if (o == owner)
            {
                victims.push_back(async_uuid);
            }
        }
        if (victims.empty())
        {
            return 0;
        }

        size_t removed = 0;
        for (auto topic_it = topic_subscribers_.begin(); topic_it != topic_subscribers_.end();)
        {
            bool touched = false;
            for (const auto &v : victims)
            {
                if (topic_it->second->count(v) > 0)
                {
                    touched = true;
                    break;
                }
            }
            if (!touched)
            {
                ++topic_it;
                continue;
            }

            auto updated = std::make_shared<SubscriberSet>(*topic_it->second);
            for (const auto &v : victims)
            {
                removed += updated->erase(v);
            }
            if (updated->empty())
            {
                topic_it = topic_subscribers_.erase(topic_it);
            }
            else
            {
                topic_it->second = std::move(updated);
                ++topic_it;
            }
        }

        for (const auto &v : victims)
        {
            subscriber_owner_.erase(v);
        }

        LOG_INFO("PubSub UnsubscribeAll: owner={}, {} subscribers, {} topic entries removed",
                 owner, victims.size(), removed);
        return removed;
    }

    void PubSub::MarkOwnerClosed(const SubscriberOwner owner)
    {
        if (owner == kNoOwner)
        {
            return;
        }
        std::lock_guard<std::mutex> lock(mutex_);
        control_owner_closed_.insert(owner);
    }

    bool PubSub::IsSubscribed(const std::string &topic, const std::string &async_uuid) const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = topic_subscribers_.find(topic);
        return it != topic_subscribers_.end() && it->second->count(async_uuid) > 0;
    }

    std::shared_ptr<const SubscriberSet> PubSub::SubscribersOf(const std::string &topic) const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = topic_subscribers_.find(topic);
        // 锁内只做一次 shared_ptr 拷贝（O(1)），集合本身不可变，可在锁外安全遍历。
        return it == topic_subscribers_.end() ? EmptySet() : it->second;
    }

    size_t PubSub::SubscriberCount(const std::string &topic) const
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const auto it = topic_subscribers_.find(topic);
        return it == topic_subscribers_.end() ? 0 : it->second->size();
    }
} // namespace tyke::pubsub
