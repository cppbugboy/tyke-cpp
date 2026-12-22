/**
 * @file response.h
 * @brief 响应对象。封装IPC响应的元数据、内容和发送功能。
 * @author Nick
 * @date 2026/04/19
 *
 * 对象生命周期通过对象池管理，调用 Acquire() 获取 shared_ptr，
 * 当引用计数归零时自动调用 Reset() 并归还到池中。
 */


#pragma once

#include "tyke/common/tyke_export.h"

#include <array>
#include <atomic>
#include <functional>
#include <memory>
#include <string_view>

#include "tyke/common/tyke_def.h"
#include "tyke/component/object_pool.h"
#include "tyke/common/conn_id.h"
#include "tyke/common/consume.h"
#include "tyke/core/response_metadata.h"

namespace tyke
{
    /** @brief 发送数据回调函数类型：通过客户端ID发送字节流。 */
    using SendDataHandler = std::function<bool(ClientId, const std::vector<uint8_t> &)>;

    /** @brief 响应状态追踪，原子标记是否已发送。 */
    struct ResponseState
    {
        std::atomic<bool> is_send{false};
    };

    /** @brief 响应对象。封装IPC响应的元数据、内容和发送功能。 */
    class TYKE_API Response
    {
        friend class DataProc;
        friend class RequestStub;

    public:
        // 使用 shared_ptr 配合自定义删除器实现池化回收
        using Ptr = std::shared_ptr<Response>;

        /** @brief 从对象池中获取一个响应对象。
         * @return Ptr shared_ptr，当无引用时自动 Reset 并归还池。
         */
        static Ptr Acquire()
        {
            auto &pool = GetPool();
            return Ptr(pool.Acquire(),
                       [&pool](Response *p) {
                           if (p)
                           {
                               p->Reset();
                               pool.Release(p);
                           }
                       });
        }

        /** @brief 重置所有成员到默认状态。 */
        void Reset();

        Response() = default;

        Response(const Response &)            = delete;
        Response &operator=(const Response &) = delete;
        // dllexport 类的隐式特殊成员被 clang 当作 noexcept 引起的误报，见
        // metadata_base.h 同名说明。
        // NOLINTNEXTLINE(bugprone-exception-escape)
        Response(Response &&)            = default;
        Response &operator=(Response &&) = default;

        /** @brief 获取协议魔数。
         */
        [[nodiscard]] std::array<char, 4> GetMagic() const;

        /** @brief 设置消息类型。 */
        Response &SetMessageType(MessageType msg_type);
        /** @brief 获取消息类型。 */
        [[nodiscard]] MessageType GetMessageType() const;

        /** @brief 设置模块名。 */
        Response &SetModule(std::string_view module);
        /** @brief 获取模块名。 */
        [[nodiscard]] const std::string &GetModule() const;

        /** @brief 设置消息UUID。 */
        Response &SetMsgUuid(std::string_view msg_uuid);
        /** @brief 获取消息UUID。 */
        [[nodiscard]] const std::string &GetMsgUuid() const;

        /** @brief 设置路由路径。 */
        Response &SetRoute(std::string_view route);
        /** @brief 获取路由路径。 */
        [[nodiscard]] const std::string &GetRoute() const;

        /** @brief 获取二进制内容。 */
        void GetContent(std::string &content_type, std::vector<uint8_t> &content) const;
        /** @brief 设置二进制内容。 */
        Response &SetContent(const ContentType &content_type, const std::vector<uint8_t> &response_content);

        /**
         * @brief 只设置内容类型，不携带内容。
         *
         * 与 `SendAsyncWithContent()` 配合使用（发布订阅扇出）：内容由
         * 调用方在发送时直接提供，避免先复制进 Response 再复制进帧。
         */
        Response &SetContentType(const ContentType &content_type);

        /** @brief 设置字符串内容。 */
        Response &SetContent(const ContentType &content_type, const std::string &content);
        /** @brief 获取字符串内容。 */
        void GetContent(std::string &content_type, std::string &content) const;

        /** @brief 添加自定义元数据键值对。 */
        std::optional<bool> AddMetadata(std::string_view key, const JsonValue &value);
        /** @brief 获取自定义元数据值。 */
        [[nodiscard]] std::optional<JsonValue> GetMetadata(std::string_view key) const;

        /** @brief 设置响应状态码和原因。 */
        Response &SetResult(StatusCode status, std::string_view reason);
        /** @brief 获取响应状态码和原因。 */
        void GetResult(StatusCode &status, std::string &reason) const;

        /** @brief 设置异步回调目标UUID。 */
        Response &SetAsyncUuid(std::string_view target_uuid);
        /** @brief 获取异步回调目标UUID。 */
        [[nodiscard]] const std::string &GetAsyncUuid() const;

        /**
         * @brief 设置超时时间（毫秒）
         *
         * @param timeout 超时时间（毫秒）。
         */
        Response &SetTimeout(uint64_t timeout);
        /** @brief 获取超时时间（毫秒）。 */
        [[nodiscard]] uint64_t GetTimeout() const;

        /** @brief 设置发布/订阅主题名。 */
        Response &SetTopic(std::string_view topic);
        /** @brief 获取发布/订阅主题名。 */
        [[nodiscard]] const std::string &GetTopic() const;

        /** @brief 设置发送数据回调。 */
        Response &SetSendDataHandler(const SendDataHandler &send_data_handler);
        /** @brief 设置目标客户端ID。 */
        Response &SetClientId(ClientId client_id);

        /** @brief 同步发送响应。 */
        [[nodiscard]] BoolResult Send();
        /** @brief 异步发送响应。 */
        [[nodiscard]] BoolResult SendAsync();

        /**
         * @brief 异步发送响应，内容由外部缓冲提供。
         *
         * 语义与 `SendAsync()` 相同（同样只能发送一次），但编码时直接使用
         * `content`，不经过 Response::content_。适用于"同一份内容、不同
         * 元数据"的扇出发送（发布订阅），每帧只做一次内容拷贝。
         *
         * @param content 作为帧内容写入的字节缓冲，调用期间必须有效。
         */
        [[nodiscard]] BoolResult SendAsyncWithContent(const std::vector<uint8_t> &content);
        /** @brief 检查响应是否已发送。 */
        [[nodiscard]] bool IsSent() const;

    private:
        /**
         * @brief 保证 state_ 非空。
         */
        ResponseState &MutableState() const
        {
            if (!state_)
            {
                state_ = std::make_shared<ResponseState>();
            }
            return *state_;
        }

        std::shared_ptr<ResponseState> mutable state_ = std::make_shared<ResponseState>();
        ProtocolHeader protocol_header_;
        ResponseMetadata metadata_;
        std::vector<uint8_t> content_;
        ClientId client_id_{};
        SendDataHandler send_data_handler_;

        /// @brief 进程级对象池（故意泄漏），理由同 Request::GetPool()。
        static ObjectPool<Response> &GetPool()
        {
            static ObjectPool<Response> *pool = new ObjectPool<Response>(1024);
            return *pool;
        }
    };
} // namespace tyke
