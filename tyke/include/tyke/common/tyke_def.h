/**
 * @file tyke_def.h
 * @brief Tyke框架核心协议与类型定义
 * @author Nick
 * @date 2026/04/16
 *
 * 定义IPC通信协议头结构、内容类型枚举、消息类型枚举等核心数据结构，
 * 以及协议魔数、缓冲区大小、超时时间等常量。
 */

#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <unordered_map>

#include "tyke/common/result.h"

namespace tyke
{
    constexpr uint32_t kDefaultTimeoutMs      = 5000;
    constexpr uint32_t kDefaultBufferSize     = 4096;
    constexpr uint32_t kDefaultThreadPoolSize = 4;
    constexpr uint32_t kProtocolHeaderSize    = 28;

    /**
     * @brief 当前线协议版本
     *
     * 版本号占用 `ProtocolHeader::reserved[0]`（28 字节头里原本预留的 12 字节
     * 之一，不改变头长度、不改变任何既有字段偏移，因此对旧对端完全二进制
     * 兼容）。
     *
     * ## 兼容策略（关键）
     *
     * - 编码侧：一律写入 `kProtocolVersion`；
     * - 解码侧：`reserved[0]` 必须**严格等于** `kProtocolVersion`，否则整帧
     *   拒绝并在错误里带上双方版本号。
     *
     * 不再接受未版本化的旧对端（0）：跨版本互通要求双方都升级到当前协议。
     */
    constexpr uint32_t kProtocolVersion = 1;

    /** @brief 从协议头读取版本号。 */
    inline uint32_t GetProtocolVersion(const uint32_t *reserved) noexcept
    {
        return reserved[0];
    }

    /**
     * @brief 判断对端版本是否可接受（仅接受与当前版本完全相同的值）。
     * @param peer_version 对端声明的版本
     * @return true 可接受
     */
    inline bool IsAcceptableProtocolVersion(const uint32_t peer_version) noexcept
    {
        return peer_version == kProtocolVersion;
    }

    constexpr uint32_t kDefaultStubTimeoutMs = 30000;

    /**
     * @brief 业务状态码：请求/响应层面的处理结果
     *
     * 这是**业务层专用、且唯一允许上线路**的错误码：它被序列化进元数据 JSON
     * （ResponseMetadata::status_），Go 侧 `common.StatusCode` 使用同一张表，
     * 数值是跨语言契约（arch_guard.py 校验）。
     *
     * 框架内部失败（传输/解析/生命周期）一律用 `InternalErrorCode`，只在回包
     * 边界经 `ToStatusCode()` 单向映射成这里的取值。
     */
    enum class StatusCode : uint32_t
    {
        kNone             = 0,  ///< 无状态（初始值）
        kSuccess          = 1,  ///< 操作成功
        kFailure          = 2,  ///< 操作失败（通用错误）
        kTimeout          = 3,  ///< 操作超时
        kContentError     = 4,  ///< 内容数据错误（类型不符/载荷非法）
        kRouteError       = 5,  ///< 路由未找到
        kInternalError    = 6,  ///< 内部错误（处理器异常/框架内部失败）
        kInvalidArgument  = 7,  ///< 参数非法（调用方错误，重试无效）
        kPeerDisconnected = 8,  ///< 对端断开/连接已关闭（可重试）
        kAccessDenied     = 9,  ///< 无权限（策略拒绝）
        kVersionMismatch  = 10, ///< 协议版本不兼容（需要升级对端）
        kOverloaded       = 11, ///< 背压拒绝（队列满/连接数超限，可延后重试）
        kNotSupported     = 12, ///< 当前实现不支持该操作
    };

    // 编号从 0 起连续，新增成员一律追加在末尾。数值是线上契约：
    // 任何改动都必须在两个实现与 PROTOCOL.md 中同步（arch_guard.py 会校验）。

    /** @brief 判断某状态码是否属于"可重试"类别 */
    inline bool IsRetryableStatus(const StatusCode status) noexcept
    {
        switch (status)
        {
            case StatusCode::kTimeout:
            case StatusCode::kPeerDisconnected:
            case StatusCode::kOverloaded:
                return true;
            default:
                return false;
        }
    }

    /** @brief 状态码转可读名称 */
    inline const char *StatusCodeName(const StatusCode status) noexcept
    {
        switch (status)
        {
            case StatusCode::kNone:
                return "none";
            case StatusCode::kSuccess:
                return "success";
            case StatusCode::kFailure:
                return "failure";
            case StatusCode::kTimeout:
                return "timeout";
            case StatusCode::kContentError:
                return "content_error";
            case StatusCode::kRouteError:
                return "route_error";
            case StatusCode::kInternalError:
                return "internal_error";
            case StatusCode::kInvalidArgument:
                return "invalid_argument";
            case StatusCode::kPeerDisconnected:
                return "peer_disconnected";
            case StatusCode::kAccessDenied:
                return "access_denied";
            case StatusCode::kVersionMismatch:
                return "version_mismatch";
            case StatusCode::kOverloaded:
                return "overloaded";
            case StatusCode::kNotSupported:
                return "not_supported";
        }
        return "unknown";
    }

    /**
     * @brief 协议魔数，用于标识合法的Tyke协议数据包
     */
    constexpr char kProtocolMagic[4] = {'T', 'Y', 'K', 'E'};

    /**
     * @brief 内容类型枚举，定义请求/响应数据的编码格式
     */
    enum class ContentType
    {
        kText,   ///< 纯文本
        kJson,   ///< JSON格式
        kBinary, ///< 二进制数据
    };

    /**
     * @brief 内容类型到字符串的映射表
     */
    inline const std::unordered_map<ContentType, std::string> &ContentTypeMap()
    {
        static const std::unordered_map<ContentType, std::string> map = {
            {ContentType::kText, "text"},
            {ContentType::kJson, "json"},
            {ContentType::kBinary, "binary"},
        };
        return map;
    }

    /**
     * @brief 判断字符串是否属于协议允许的内容类型（text / json / binary）
     *
     * 空串视为"未指定"，返回 true：元数据里没有声明内容类型不影响解码。
     * 未知取值属于调用方构造错误，编解码应据此回 kContentError。
     *
     * 直接与字面量比较，不遍历 ContentTypeMap()：后者是函数内静态的
     * unordered_map，首次调用要在 noexcept 函数里分配内存（bad_alloc
     * 会直接 terminate），把"判断一个字符串"变成可能致命的操作。
     */
    inline bool IsKnownContentType(const std::string_view content_type) noexcept
    {
        return content_type.empty() || content_type == "text" || content_type == "json" ||
               content_type == "binary";
    }

    /**
     * @brief 消息类型枚举，区分同步/异步请求与响应的通信模式。
     *
     * 值 0-8 为既有基础类型；9-12 为发布/订阅扩展：
     * - kSubscribe：客户端订阅主题
     * - kUnsubscribe：客户端取消订阅
     * - kPublish：客户端向服务端发布事件（服务端转发给订阅者）
     * - kEvent：服务端将事件推送给订阅者
     */
    enum class MessageType : uint32_t
    {
        kNone                = 0,  ///< 未指定类型
        kRequest             = 1,  ///< 同步请求
        kRequestAsync        = 2,  ///< 异步请求（回调模式）
        kRequestAsyncFunc    = 3,  ///< 异步请求（函数模式）
        kRequestAsyncFuture  = 4,  ///< 异步请求（Future模式）
        kResponse            = 5,  ///< 同步响应
        kResponseAsync       = 6,  ///< 异步响应（回调模式）
        kResponseAsyncFunc   = 7,  ///< 异步响应（函数模式）
        kResponseAsyncFuture = 8,  ///< 异步响应（Future模式）
        kSubscribe           = 9,  ///< 发布/订阅：客户端订阅主题
        kUnsubscribe         = 10, ///< 发布/订阅：客户端取消订阅
        kPublish             = 11, ///< 发布/订阅：客户端发布事件（服务端转发给订阅者）
        kEvent               = 12, ///< 发布/订阅：服务端将事件推送给订阅者
    };

    /**
     * @brief IPC通信协议头结构（28字节固定长度，按1字节对齐）
     *
     * 每个数据包的固定头部，包含协议标识、消息类型和负载长度信息。
     * 数据包格式: [ProtocolHeader][Metadata JSON][Content Binary]
     */
#pragma pack(push, 1)
    struct ProtocolHeader
    {
        char magic[4]        = {'T', 'Y', 'K', 'E'}; ///< 协议魔数 "TYKE"，用于校验合法数据包
        MessageType msg_type = MessageType::kNone;   ///< 消息类型（同步/异步请求或响应）
        /// @brief 保留字段（未来扩展用）。
        uint32_t reserved[3]  = {0};
        uint32_t metadata_len = 0; ///< 元数据JSON段的字节长度
        uint32_t content_len  = 0; ///< 内容二进制段的字节长度
    };
#pragma pack(pop)

    static_assert(sizeof(ProtocolHeader) == kProtocolHeaderSize,
                  "ProtocolHeader size mismatch with kProtocolHeaderSize");
} // namespace tyke
