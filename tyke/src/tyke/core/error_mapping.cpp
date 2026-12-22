/**
 * @file error_mapping.cpp
 * @brief 内部错误码 → 业务状态码的单向映射实现。
 */

#include "tyke/core/error_mapping.h"

namespace tyke
{
    StatusCode ToStatusCode(const InternalErrorCode code) noexcept
    {
        switch (code)
        {
            case InternalErrorCode::kVersionMismatch:
                return StatusCode::kVersionMismatch;
            case InternalErrorCode::kMessageTooLarge:
            case InternalErrorCode::kEncodeFailed:
            case InternalErrorCode::kDecodeFailed:
                return StatusCode::kContentError;
            case InternalErrorCode::kOverloaded:
                return StatusCode::kOverloaded;
            case InternalErrorCode::kTimeout:
            case InternalErrorCode::kReadTimeout:
                return StatusCode::kTimeout;
            case InternalErrorCode::kPeerClosed:
            case InternalErrorCode::kNotConnected:
            case InternalErrorCode::kConnectFailed:
                return StatusCode::kPeerDisconnected;
            case InternalErrorCode::kNotSupported:
                return StatusCode::kNotSupported;
            case InternalErrorCode::kInvalidArgument:
                return StatusCode::kInvalidArgument;
            case InternalErrorCode::kAlreadyStarted:
            case InternalErrorCode::kAlreadyStopped:
            case InternalErrorCode::kNotInitialized:
            case InternalErrorCode::kPoolExhausted:
            case InternalErrorCode::kInternal:
                return StatusCode::kInternalError;
            case InternalErrorCode::kNone:
            case InternalErrorCode::kWriteFailed:
            case InternalErrorCode::kProtocolError:
            case InternalErrorCode::kCanceled:
            case InternalErrorCode::kNotFound:
                break;
        }
        // 协议错误不外泄细节（对端无从处理），写失败/取消/未找到属于本端问题。
        return StatusCode::kFailure;
    }
} // namespace tyke
