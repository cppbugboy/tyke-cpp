/**
 * @file result.cpp
 * @brief InternalErrorCode 的名称与可重试判断。
 *
 * 0–7 的措辞与 Go 侧 `common.TransportErrorCodeName` 逐字一致，两端日志可以
 * 直接对读；新增本地错误码追加在后面，不影响既有取值。
 */

#include "tyke/common/result.h"

namespace tyke
{
    const char *InternalErrorCodeName(const InternalErrorCode code) noexcept
    {
        switch (code)
        {
            case InternalErrorCode::kNone:
                return "none";
            case InternalErrorCode::kConnectFailed:
                return "connect_failed";
            case InternalErrorCode::kWriteFailed:
                return "write_failed";
            case InternalErrorCode::kReadTimeout:
                return "read_timeout";
            case InternalErrorCode::kPeerClosed:
                return "peer_closed";
            case InternalErrorCode::kProtocolError:
                return "protocol_error";
            case InternalErrorCode::kPoolExhausted:
                return "pool_exhausted";
            case InternalErrorCode::kNotConnected:
                return "not_connected";
            case InternalErrorCode::kInvalidArgument:
                return "invalid_argument";
            case InternalErrorCode::kNotInitialized:
                return "not_initialized";
            case InternalErrorCode::kAlreadyStarted:
                return "already_started";
            case InternalErrorCode::kAlreadyStopped:
                return "already_stopped";
            case InternalErrorCode::kTimeout:
                return "timeout";
            case InternalErrorCode::kCanceled:
                return "canceled";
            case InternalErrorCode::kNotFound:
                return "not_found";
            case InternalErrorCode::kNotSupported:
                return "not_supported";
            case InternalErrorCode::kVersionMismatch:
                return "version_mismatch";
            case InternalErrorCode::kInternal:
                return "internal";
            case InternalErrorCode::kEncodeFailed:
                return "encode_failed";
            case InternalErrorCode::kDecodeFailed:
                return "decode_failed";
            case InternalErrorCode::kMessageTooLarge:
                return "message_too_large";
            case InternalErrorCode::kOverloaded:
                return "overloaded";
        }
        return "unknown";
    }

    bool IsRetryableInternalError(const InternalErrorCode code) noexcept
    {
        switch (code)
        {
            case InternalErrorCode::kReadTimeout:
            case InternalErrorCode::kPeerClosed:
            case InternalErrorCode::kPoolExhausted:
            case InternalErrorCode::kTimeout:
            case InternalErrorCode::kCanceled:
            case InternalErrorCode::kOverloaded:
                return true;
            default:
                return false;
        }
    }
} // namespace tyke
