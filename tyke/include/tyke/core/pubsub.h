/**
 * @file pubsub.h
 * @brief 发布/订阅模块。维护 topic -> 订阅者(async_uuid) 的映射，支持订阅/取消订阅/发布。
 * @author Nick
 * @date 2026/09/17
 *
 * 进程级单例，镜像 request_stub 模式。供 data_handler 在处理
 * kSubscribe / kUnsubscribe / kPublish 消息时调用。
 *
 * 订阅键为订阅方的监听器 async_uuid（string）：服务端通过
 * IpcClient::SendAsync 向订阅者的 async_uuid 推送 kEvent 消息，
 * 与框架既有的异步响应投递模型保持一致（async_uuid = 接收方监听地址）。
 *
 * @section ownership 订阅归属
 *
 * 每个订阅都必须声明归属连接（`SubscriberOwner`）。这样连接断开时可以调
 * `UnsubscribeAll` 一次性回收该连接的全部订阅。
 *
 * 若订阅**不**绑定到任何连接（进程级订阅，例如某个常驻服务自订阅一个主题），
 * 传 `kNoOwner` 显式声明——这个值不会被 `UnsubscribeAll` 清理。归属是必填参数
 * 而不是默认值，因为它决定"连接断开时这条订阅会不会被回收"，属于必须由调用方
 * 想清楚的语义，不该由默认值代劳。
 *
 * @section snapshot 快照语义
 *
 * `SubscribersOf` 返回 `shared_ptr<const SubscriberSet>`，而不是集合副本。
 * 实现用写时复制（copy-on-write）：读路径在锁内只做一次 `shared_ptr` 拷贝
 * （O(1)），订阅者集合的遍历在锁外进行；写路径才复制整个集合。
 */

#pragma once

#include "tyke/common/tyke_export.h"

#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>

namespace tyke::pubsub
{
    /// @brief 订阅者归属的连接标识。
    using SubscriberOwner = uint64_t;

    /// @brief 表示"进程级订阅、不随任何连接断开回收"的哨兵值。
    constexpr SubscriberOwner kNoOwner = 0;

    /// @brief 某主题的订阅者集合（不可变快照）。
    using SubscriberSet = std::unordered_set<std::string>;

    /**
     * @brief 发布/订阅管理器。
     *
     * 维护每个主题的订阅者 async_uuid 集合。线程安全：写路径持锁，读路径
     * 只持锁取快照。
     */
    class TYKE_API PubSub
    {
    public:
        /** @brief 获取全局单例实例。 */
        static PubSub &Instance();

        /**
         * @brief 订阅。
         *
         * @param topic 主题。
         * @param async_uuid 订阅方监听器地址。
         * @param owner 该订阅方所属的连接；进程级订阅传 `kNoOwner`。
         * @return true 订阅成功；topic 或 async_uuid 为空返回 false。
         */
        bool Subscribe(const std::string &topic, const std::string &async_uuid,
                       SubscriberOwner owner);

        /** @brief 取消订阅：将订阅方 async_uuid 从 topic 的订阅者集合移除。 */
        void Unsubscribe(const std::string &topic, const std::string &async_uuid);

        /**
         * @brief 清理某个连接的全部订阅。
         *
         * @param owner 连接标识。传 `kNoOwner` 是空操作——否则会把所有
         *              进程级订阅一次性清掉。
         * @return 被清理的订阅条数。
         *
         * @note 若该 owner 之前被 `MarkOwnerClosed()` 标记过（说明这条
         *       "连接"是一条用完即弃的短连接），这里**不会**清理它名下的订阅，
         *       而是把它们转成进程级订阅（owner 改为 `kNoOwner`）。
         *       原因见 `MarkOwnerClosed()` 的说明。
         */
        size_t UnsubscribeAll(SubscriberOwner owner);

        /**
         * @brief 标记某个 owner 对应的连接已经关闭
         *
         * ## 为什么需要它
         *
         * 修正方式：断连回调先调用本方法，再调用 `UnsubscribeAll()`。
         * `UnsubscribeAll` 看到"这条连接只是短命控制连接"时，把订阅转为
         * 进程级订阅（`kNoOwner`），让 listener 继续收事件；真正需要随连接
         * 回收的订阅（长连接上的订阅）行为不变。
         */
        void MarkOwnerClosed(SubscriberOwner owner);

        /** @brief 判断某订阅方 async_uuid 是否已订阅主题。 */
        bool IsSubscribed(const std::string &topic, const std::string &async_uuid) const;

        /**
         * @brief 获取某主题的订阅者集合快照。主题不存在时返回空集合（非 nullptr）。
         *
         * @note 返回的是不可变快照，调用方在锁外遍历即可，不会阻塞任何写入。
         */
        std::shared_ptr<const SubscriberSet> SubscribersOf(const std::string &topic) const;

        /** @brief 获取某主题的订阅者数量。 */
        size_t SubscriberCount(const std::string &topic) const;

    private:
        PubSub() = default;

        /// @brief 主题表。value 是不可变快照，写时整体替换。
        std::unordered_map<std::string, std::shared_ptr<const SubscriberSet>> topic_subscribers_;
        /// @brief async_uuid -> owner，用于按连接批量清理。
        std::unordered_map<std::string, SubscriberOwner> subscriber_owner_;
        /// @brief 已被标记为"短命控制连接"的 owner
        ///
        /// 这些连接关闭时，其名下的订阅会被转为进程级订阅而不是删除。
        std::unordered_set<SubscriberOwner> control_owner_closed_;
        mutable std::mutex mutex_;
    };

    /** @brief 全局单例访问器。 */
    inline PubSub &GetGlobalPubSub()
    {
        return PubSub::Instance();
    }
} // namespace tyke::pubsub
