/**
 * @file transport.h
 * @brief 示例共用的小工具：选择并描述 IPC 传输。
 *
 * tyke 在 Windows 上默认优先使用 AF_UNIX，系统不支持时回退命名管道；Linux
 * 固定使用 Unix 域套接字。本文件把"选择 + 打印实际结果"收在一处，让示例
 * 正文专注在 API 用法上。
 *
 * 强制回退的机制是进程级环境变量 `TYKE_DISABLE_AFUNIX=1`：`AfUnixAvailable()`
 * 在进程内**第一次调用时**探测并缓存结果，因此必须在创建任何 `IpcServer` /
 * `IpcConnection` 之前设置。
 */

#pragma once

#include <cstdlib>
#include <string>

#include "tyke/ipc/ipc_server.h"

namespace tyke_example
{
    /// @brief 传输选择：`auto`（默认）| `afunix` | `pipe`。
    ///
    /// @return 实际生效的传输描述，用于打印。
    ///
    /// @note `pipe` 只在 Windows 上有意义；其它平台会忽略并返回 Linux 的
    ///       实际传输。
    inline std::string SelectTransport(const std::string &choice)
    {
#if defined(_WIN32)
        if (choice == "pipe")
        {
            // 必须在 AfUnixAvailable() 首次调用前设置。
            if (_putenv_s("TYKE_DISABLE_AFUNIX", "1") != 0)
            {
                return "unknown (failed to set TYKE_DISABLE_AFUNIX)";
            }
        }
        return tyke::AfUnixAvailable() ? "AF_UNIX (IOCP)" : "named pipe (IOCP)";
#else
        (void) choice;
        return "unix domain socket (epoll)";
#endif
    }
} // namespace tyke_example
