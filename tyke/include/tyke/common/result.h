/**
 * @file result.h
 * @brief 结果与错误类型：Status / Result<T> / Error / InternalErrorCode。
 *
 * ## 两套错误码，互不混用
 *
 * - **业务错误码** `StatusCode`（tyke_def.h）：只出现在请求/响应的元数据里，
 *   是线上契约（与 Go 侧 `common.StatusCode` 同表）。业务代码用它回答
 *   "这次业务调用成功没有、为什么失败"。
 * - **内部错误码** `InternalErrorCode`（本文件）：只描述框架内部失败
 *   （传输、解析、编解码、生命周期、资源）。它**不进线上协议、不序列化、
 *   不出现在任何元数据里**。
 *
 * 两者只在 core 的 `ToStatusCode()` 这一处单向转换：内部失败需要回一条业务
 * 错误响应时，由它决定对外暴露成哪个 `StatusCode`。反向转换不存在。
 *
 * ## 不抛异常
 *
 * tyke 的公开 API 用返回值表达失败，不抛异常：`Status` 表示"成功/失败"，
 * `Result<T>` 表示"成功值或失败原因"，`DataProc::Decode*` 用显式三态
 * （见 data_proc.h）。库内部只在兜住第三方（nlohmann/spdlog）异常时使用
 * `try/catch`。
 *
 * @author Nick
 * @date 2026/12/15
 */

#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <utility>

namespace tyke
{
    /**
     * @brief 框架内部错误分类
     *
     * 0–7 与 Go 侧 `common.InternalErrorCode` **数值逐一对齐**（arch_guard 校验），
     * 便于跨语言排障时对读日志；其余成员是 C++ 侧本地失败分类，不参与线上协议。
     */
    enum class InternalErrorCode : uint32_t
    {
        kNone          = 0, ///< 未分类
        kConnectFailed = 1, ///< 连接建立失败
        kWriteFailed   = 2, ///< 写入失败
        kReadTimeout   = 3, ///< 读超时
        kPeerClosed    = 4, ///< 对端关闭
        kProtocolError = 5, ///< 协议错误（坏帧/分片不连续/批量非法）
        kPoolExhausted = 6, ///< 连接池耗尽
        kNotConnected  = 7, ///< 连接未建立或已失效
        // —— 以下为 C++ 侧内部失败分类，不参与线上协议 ——
        kInvalidArgument, ///< 调用方参数非法（重试无效）
        kNotInitialized,  ///< 组件尚未初始化
        kAlreadyStarted,  ///< 重复启动
        kAlreadyStopped,  ///< 已停止/正在停止
        kTimeout,         ///< 等待超时（非读超时）
        kCanceled,        ///< 被取消
        kNotFound,        ///< 目标不存在（客户端/路由/键）
        kNotSupported,    ///< 当前实现不支持
        kVersionMismatch, ///< 协议版本不兼容
        kInternal,        ///< 内部错误（兜住第三方异常）
        kEncodeFailed,    ///< 编码失败
        kDecodeFailed,    ///< 解码失败
        kMessageTooLarge, ///< 超出协议长度上限
        kOverloaded,      ///< 背压拒绝（队列满/连接数超限）
    };

    /** @brief 内部错误码的可读名称（0–7 与 Go 侧 TransportErrorCodeName 一致）。 */
    const char *InternalErrorCodeName(InternalErrorCode code) noexcept;

    /**
     * @brief 判断某个内部错误是否值得重试
     *
     * 只有"对端暂时不可用"类错误可重试：读超时、对端关闭、池耗尽、等待超时、
     * 取消、背压。参数非法、协议错误等重试同样的输入不会有不同结果。
     */
    bool IsRetryableInternalError(InternalErrorCode code) noexcept;

    /**
     * @brief 失败原因：分类码 + 可读消息
     *
     * 可从 `const char*` / `std::string` 隐式构造（码为 kNone），并支持 fmt 格式化，
     * 因此 `LOG_ERROR("{}", err)` 可直接使用。
     */
    class Error
    {
    public:
        Error() = default;
        Error(std::string message) : message_(std::move(message)) {}
        Error(const char *message) : message_(message != nullptr ? message : "") {}
        Error(InternalErrorCode code, std::string message)
            : code_(code), message_(std::move(message))
        {
        }

        /** @brief 分类码；未分类时为 kNone。 */
        [[nodiscard]] InternalErrorCode code() const noexcept { return code_; }

        /** @brief 可读消息。 */
        [[nodiscard]] const std::string &message() const noexcept { return message_; }

        /** @brief 是否值得重试。 */
        [[nodiscard]] bool retryable() const noexcept { return IsRetryableInternalError(code_); }

        friend bool operator==(const Error &lhs, const Error &rhs) noexcept
        {
            return lhs.code_ == rhs.code_ && lhs.message_ == rhs.message_;
        }

        friend bool operator!=(const Error &lhs, const Error &rhs) noexcept { return !(lhs == rhs); }

    private:
        InternalErrorCode code_ = InternalErrorCode::kNone;
        std::string message_;
    };

    /** @brief 让 Error 可以直接用 fmt 格式化（spdlog 日志里的 "{}"）。 */
    inline const std::string &format_as(const Error &err)
    {
        return err.message();
    }

    /**
     * @brief 无值结果：成功 / 失败（携带 Error）
     *
     * 用法：
     * @code
     * Status s = Do();
     * if (!s) { LOG_ERROR("failed: {}", s.error()); }
     * @endcode
     *
     * 注意 `operator bool` 是 explicit 的：`if (!s)` 可用，`bool b = s` 不行——
     * 后者更容易把"失败了"当成"成功"写反。
     */
    class Status
    {
    public:
        Status() = default;

        /** @brief 成功。 */
        static Status Ok() { return Status(); }

        /** @brief 失败（未分类）。 */
        static Status Err(std::string message) { return Status(Error(std::move(message))); }

        /** @brief 失败（未分类），接受字符串字面量。 */
        static Status Err(const char *message) { return Status(Error(message)); }

        /** @brief 失败（带分类码）。 */
        static Status Err(InternalErrorCode code, std::string message)
        {
            return Status(Error(code, std::move(message)));
        }

        /** @brief 失败（沿用已有的 Error）。 */
        static Status Err(const Error &error) { return Status(error); }

        /** @brief 是否成功。 */
        [[nodiscard]] bool ok() const noexcept { return !error_.has_value(); }

        /** @brief `ok()` 的同义名：让"结果有值"的读法在调用点更自然。 */
        [[nodiscard]] bool has_value() const noexcept { return ok(); }

        /** @brief 失败原因的可读消息（成功时为空）。 */
        [[nodiscard]] const std::string &message() const { return error().message(); }

        /** @brief 是否成功（`if (!status)` 写法）。 */
        explicit operator bool() const noexcept { return ok(); }

        /**
         * @brief 失败原因
         * @note 成功时返回码为 `kNone`、消息为空的 Error；调用方应先判断 `ok()`。
         */
        [[nodiscard]] const Error &error() const
        {
            if (!error_.has_value())
            {
                // 同 Result：避免三元式在 MSVC 下产生临时对象。
                static Error empty{};
                return empty;
            }
            return *error_;
        }

        explicit Status(const Error &error) : error_(error) {}

        std::optional<Error> error_;
    };

    /**
     * @brief 带值结果：成功携带 T，失败携带 Error
     *
     * `Result<T>` 可由 `Status` 构造（错误转换），因此函数返回 `Result<T>` 时
     * 失败路径直接 `return Status::Err(...)` 即可。
     *
     * @warning 失败时调用 `value()` / `operator*` 属于**调用方违约**：这里不抛异常，
     *          返回一个默认构造的值。使用前必须先判断 `ok()`。
     */
    template<typename T>
    class Result
    {
    public:
        /** @brief 成功，携带值。 */
        static Result Ok(T value) { return Result(std::move(value)); }

        /** @brief 失败（未分类）。 */
        static Result Err(std::string message) { return Result(Error(std::move(message))); }

        /** @brief 失败（未分类），接受字符串字面量。 */
        static Result Err(const char *message) { return Result(Error(message)); }

        /** @brief 失败（带分类码）。 */
        static Result Err(InternalErrorCode code, std::string message)
        {
            return Result(Error(code, std::move(message)));
        }

        /** @brief 失败（沿用已有的 Error）。 */
        static Result Err(const Error &error) { return Result(error); }

        /** @brief 失败（沿用已有的 Status）。 */
        static Result Err(const Status &status) { return Result(status.error()); }

        /** @brief 由 Status 的错误构造失败结果（成功 Status 视为调用方违约，按 kInternal 处理）。 */
        Result(const Status &status) // NOLINT(google-explicit-constructor)：失败路径的便捷写法
            : error_(status.ok() ? Error(InternalErrorCode::kInternal, "Result constructed from Ok status")
                                 : status.error())
        {
        }

        /** @brief 是否成功。 */
        [[nodiscard]] bool ok() const noexcept { return value_.has_value(); }

        /** @brief `ok()` 的同义名：让"结果有值"的读法在调用点更自然。 */
        [[nodiscard]] bool has_value() const noexcept { return ok(); }

        /** @brief 失败原因的可读消息（成功时为空）。 */
        [[nodiscard]] const std::string &message() const { return error().message(); }

        /** @brief 是否成功（`if (!result)` 写法）。 */
        explicit operator bool() const noexcept { return ok(); }

        /**
         * @brief 失败原因
         * @note 成功时返回码为 `kNone`、消息为空的 Error；调用方应先判断 `ok()`。
         */
        [[nodiscard]] const Error &error() const
        {
            // 不用 "cond ? *error_ : 静态空值" 的三元式：MSVC 在这种写法下会
            // 生成临时对象（C4172），返回悬空引用，读到的值是垃圾。
            if (!error_.has_value())
            {
                return EmptyError();
            }
            return *error_;
        }

        /** @brief 取值（失败时返回默认构造值并是调用方违约，见类注释）。 */
        [[nodiscard]] T &value()
        {
            if (!value_.has_value())
            {
                return DefaultValue();
            }
            return *value_;
        }

        /** @brief 取值（只读）。 */
        [[nodiscard]] const T &value() const
        {
            if (!value_.has_value())
            {
                return DefaultValue();
            }
            return *value_;
        }

        /** @brief 移出值（失败时返回默认构造值）。 */
        T MoveValue()
        {
            if (!value_.has_value())
            {
                return T{};
            }
            return std::move(*value_);
        }

        [[nodiscard]] T &operator*() { return value(); }
        [[nodiscard]] const T &operator*() const { return value(); }
        [[nodiscard]] T *operator->() { return &value(); }
        [[nodiscard]] const T *operator->() const { return &value(); }

    private:
        explicit Result(T value) : value_(std::move(value)) {}
        explicit Result(const Error &error) : error_(error) {}

        static Error &EmptyError()
        {
            static Error empty{};
            return empty;
        }

        static T &DefaultValue()
        {
            static T empty{};
            return empty;
        }

        std::optional<T> value_;
        std::optional<Error> error_;
    };

    /** @brief 泛型结果类型别名（保留既有签名）。 */
    template<typename T>
    using TResult = Result<T>;

    /** @brief 布尔结果：成功/失败的公共 API 返回类型（保留既有签名）。 */
    using BoolResult = Status;
} // namespace tyke
