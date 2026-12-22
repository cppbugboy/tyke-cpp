/**
 * @file read_loop_result.cpp
 * @brief ReadLoopResult 的实现
 *
 * 只做两件事：构造各种结束原因，以及把原因翻译成可读文本。
 * 之所以单独一个 .cpp 而不是全放头文件，是为了让 `StatusName()` 与
 * 错误串**只有一份实现**——两平台（Windows / Linux）都依赖同一套措辞，
 * 日志与测试断言因此可以共享。
 */

#include "tyke/ipc/ipc_def.h"

namespace tyke
{
    ReadLoopResult ReadLoopResult::StoppedByCallback()
    {
        ReadLoopResult result;
        result.status_ = ReadLoopStatus::kStoppedByCallback;
        return result;
    }

    ReadLoopResult ReadLoopResult::PeerClosed()
    {
        ReadLoopResult result;
        result.status_  = ReadLoopStatus::kPeerClosed;
        result.message_ = "read loop: peer closed the connection";
        return result;
    }

    ReadLoopResult ReadLoopResult::Timeout(const uint32_t timeout_ms)
    {
        ReadLoopResult result;
        result.status_  = ReadLoopStatus::kTimeout;
        result.message_ = "read loop: timeout after " + std::to_string(timeout_ms) + "ms";
        return result;
    }

    ReadLoopResult ReadLoopResult::ClosedByLocal()
    {
        ReadLoopResult result;
        result.status_  = ReadLoopStatus::kClosedByLocal;
        result.message_ = "read loop: connection closed by local side";
        return result;
    }

    ReadLoopResult ReadLoopResult::Error(std::string message)
    {
        ReadLoopResult result;
        result.status_  = ReadLoopStatus::kError;
        result.message_ = std::move(message);
        return result;
    }

    const char *ReadLoopResult::StatusName() const noexcept
    {
        switch (status_)
        {
            case ReadLoopStatus::kStoppedByCallback:
                return "stopped_by_callback";
            case ReadLoopStatus::kPeerClosed:
                return "peer_closed";
            case ReadLoopStatus::kTimeout:
                return "timeout";
            case ReadLoopStatus::kClosedByLocal:
                return "closed_by_local";
            case ReadLoopStatus::kError:
                return "error";
        }
        return "unknown";
    }
} // namespace tyke
