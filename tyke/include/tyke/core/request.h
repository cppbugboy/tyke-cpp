/**
 * @file request.h
 * @brief 请求对象。封装IPC请求的元数据、内容和发送功能，支持同步/异步发送。
 * @author Nick
 * @date 2026/04/19
 *
 * 对象生命周期通过对象池管理，调用 Acquire() 获取 shared_ptr，
 * 当引用计数归零时自动调用 Reset() 并归还到池中。
 */

#pragma once

#include "tyke/common/tyke_export.h"

#include <array>
#include <future>
#include <memory>
#include <string_view>

#include "tyke/common/tyke_def.h"
#include "tyke/component/object_pool.h"
#include "tyke/common/conn_id.h"
#include "tyke/common/consume.h"
#include "tyke/common/transport_hook.h"
#include "tyke/core/request_metadata.h"
#include "tyke/core/response.h"
#include "tyke/component/context.h"

namespace tyke
{
    /** @brief 请求对象。封装IPC请求的元数据、内容和发送功能，支持同步/异步发送。 */
    // dllexport 类的隐式特殊成员被 clang 当作 noexcept 引起的误报，见
    // metadata_base.h 同名说明。
    // NOLINTNEXTLINE(bugprone-exception-escape)
    class TYKE_API Request
    {
        friend class DataProc;

    public:
        // 使用 shared_ptr 配合自定义删除器实现池化回收
        using Ptr = std::shared_ptr<Request>;

        /**
         * @brief 从对象池中获取一个请求对象。
         * @return Ptr shared_ptr，当无引用时自动 Reset 并归还池。
         */
        static Ptr Acquire()
        {
            auto &pool = GetPool();
            return Ptr(pool.Acquire(),
                       [&pool](Request *p) {
                           if (p)
                           {
                               p->Reset();
                               pool.Release(p);
                           }
                       });
        }

        /** @brief 重置所有成员到默认状态。 */
        void Reset();

        /** @brief 获取协议魔数。
         */
        [[nodiscard]] std::array<char, 4> GetMagic() const;
        /** @brief 获取消息类型。 */
        [[nodiscard]] MessageType GetMessageType() const;

        /**
         * @brief 设置消息类型
         *
         * @param msg_type 目标消息类型。
         * @return 自身引用，支持链式调用。
         *
         * @note 与 `DataProc::EncodeRequest` 配合，可让上层框架自己决定用
         *       同步还是异步方向发送，而不必依赖 tyke 的
         *       `Request::Send/SendAsync` 语义。
         */
        Request &SetMessageType(MessageType msg_type);

        /** @brief 设置二进制内容。 */
        Request &SetContent(const ContentType &content_type, const std::vector<uint8_t> &content);
        /** @brief 获取二进制内容。 */
        void GetContent(std::string &content_type, std::vector<uint8_t> &content) const;

        /** @brief 设置字符串内容。 */
        Request &SetContent(const ContentType &content_type, const std::string &content);
        /** @brief 获取字符串内容。 */
        void GetContent(std::string &content_type, std::string &content) const;

        /** @brief 设置目标模块名。 */
        Request &SetModule(std::string_view module);
        /** @brief 获取目标模块名。 */
        [[nodiscard]] const std::string &GetModule() const;

        /** @brief 设置目标路由路径。 */
        Request &SetRoute(std::string_view route);
        /** @brief 获取目标路由路径。 */
        [[nodiscard]] const std::string &GetRoute() const;

        /**
         * @brief 设置消息UUID（与 `Response::SetMsgUuid` 对称的补充）。
         *
         * `EncodeAndSend` 检测到已预设 UUID 时不会覆盖它，因此调用方可以
         * 先确定 UUID 再注册 stub，避免"先发送后注册"的竞态丢响应。
         *
         * @param msg_uuid 36 字符 UUID 字符串。
         * @note 传入空串等价于"清除"，下一次发送时会重新生成。
         */
        Request &SetMsgUuid(std::string_view msg_uuid);
        /** @brief 获取消息UUID。 */
        [[nodiscard]] const std::string &GetMsgUuid() const;

        /** @brief 设置异步回调UUID。 */
        Request &SetAsyncUuid(std::string_view async_uuid);
        /** @brief 获取异步回调UUID。 */
        [[nodiscard]] const std::string &GetAsyncUuid() const;

        /** @brief 设置超时时间(毫秒)。 */
        Request &SetTimeout(uint64_t timeout);
        /** @brief 获取超时时间(毫秒)。 */
        [[nodiscard]] uint64_t GetTimeout() const;

        /** @brief 设置发布/订阅主题名。 */
        Request &SetTopic(std::string_view topic);
        /** @brief 获取发布/订阅主题名。 */
        [[nodiscard]] const std::string &GetTopic() const;

        /** @brief 添加自定义元数据键值对。 */
        std::optional<bool> AddMetadata(std::string_view key, const JsonValue &value);
        /** @brief 获取自定义元数据值。 */
        [[nodiscard]] std::optional<JsonValue> GetMetadata(std::string_view key) const;

        /** @brief 同步发送请求，阻塞等待响应。 */
        [[nodiscard]] BoolResult Send(const std::string &send_uuid, Response &response,
                                      uint32_t timeout_ms = kDefaultTransportTimeoutMs);
        /** @brief 异步发送请求，不等待响应。 */
        [[nodiscard]] BoolResult SendAsync(const std::string &send_uuid, uint32_t timeout_ms = kDefaultTransportTimeoutMs);
        /** @brief 异步发送请求，通过回调函数处理响应。 */
        [[nodiscard]] BoolResult SendAsyncWithFunc(const std::string &send_uuid,
                                                   const std::function<void(const Response &)> &func,
                                                   uint32_t timeout_ms = kDefaultTransportTimeoutMs);
        /** @brief 异步发送请求，返回future用于等待响应。 */
        [[nodiscard]] Result<std::future<Response>>
        SendAsyncWithFuture(const std::string &send_uuid, uint32_t timeout_ms = kDefaultTransportTimeoutMs);

        /** @brief 订阅主题。发送一条 kSubscribe 请求并阻塞等待服务端确认。
         * @param server_uuid 目标服务端 UUID
         * @param listener_uuid 订阅方自己的监听器 UUID（服务端将事件推送到此地址）
         * @param topic 要订阅的主题
         * @param response [out] 接收确认响应
         * @param timeout_ms 超时（毫秒）
         */
        [[nodiscard]] BoolResult Subscribe(const std::string &server_uuid, const std::string &listener_uuid,
                                           const std::string &topic, Response &response,
                                           uint32_t timeout_ms = kDefaultTransportTimeoutMs);

        /** @brief 取消订阅主题。发送一条 kUnsubscribe 请求并阻塞等待服务端确认。
         * @param server_uuid 目标服务端 UUID
         * @param listener_uuid 订阅方自己的监听器 UUID
         * @param topic 要取消订阅的主题
         */
        [[nodiscard]] BoolResult Unsubscribe(const std::string &server_uuid, const std::string &listener_uuid,
                                             const std::string &topic, Response &response,
                                             uint32_t timeout_ms = kDefaultTransportTimeoutMs);

        /** @brief 向主题发布内容（服务端将广播给订阅者）。发送一条 kPublish 请求（即发即弃）。
         * @param server_uuid 目标服务端 UUID
         * @param topic 目标主题
         * @param content_type 内容类型
         * @param content 内容字节
         * @param timeout_ms 超时（毫秒）
         */
        [[nodiscard]] BoolResult PublishContent(const std::string &server_uuid, const std::string &topic,
                                                const ContentType &content_type,
                                                const std::vector<uint8_t> &content,
                                                uint32_t timeout_ms = kDefaultTransportTimeoutMs);

        /** @brief 设置请求上下文。 */
        Request &SetContext(const std::shared_ptr<Context> &context);
        /** @brief 获取请求上下文。 */
        [[nodiscard]] std::shared_ptr<Context> GetContext() const;

    private:
        /** @brief 编码并发送请求数据包。 */
        BoolResult EncodeAndSend(const std::string &send_uuid, MessageType msg_type,
                                 uint32_t timeout_ms = kDefaultTransportTimeoutMs);

        ProtocolHeader protocol_header_;
        RequestMetadata metadata_;
        std::vector<uint8_t> content_;
        std::shared_ptr<Context> context_;

        /// @brief 进程级对象池（故意泄漏）。
        ///
        /// 用 new 而不是函数局部 static 对象：删除器捕获了池指针，若进程退出
        /// 时仍有 Request 的 shared_ptr 存活，析构会访问已销毁的池。库不因
        /// 静态析构顺序崩溃，比回收一个池重要得多（与其它单例一致）。
        static ObjectPool<Request> &GetPool()
        {
            static ObjectPool<Request> *pool = new ObjectPool<Request>(1024);
            return *pool;
        }
    };
} // namespace tyke
