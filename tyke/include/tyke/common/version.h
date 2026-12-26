/**
 * @file version.h
 * @brief 运行时版本信息。
 *
 * 版本号来自 CMake 的 `project(tyke VERSION ...)`，由构建系统以宏注入
 * （见 tyke/CMakeLists.txt 的 TYKE_VERSION_* 定义）。**不要在源码里写死版本号**
 * ——两处各写一份必然漂移，而生产排障时要回答的第一个问题就是"这个进程跑的是
 * 哪个版本"。
 *
 * 用法：
 * @code
 * std::printf("tyke %s (protocol v%d)
",
 *             tyke::VersionString(), tyke::kProtocolVersion);
 * @endcode
 */

#pragma once

#include <string>

#include "tyke/common/tyke_export.h"

// 构建系统未注入时回落到 0.0.0，让"漏配"显性可见而不是悄悄用错版本。
#ifndef TYKE_VERSION_MAJOR
    #define TYKE_VERSION_MAJOR 0
#endif
#ifndef TYKE_VERSION_MINOR
    #define TYKE_VERSION_MINOR 0
#endif
#ifndef TYKE_VERSION_PATCH
    #define TYKE_VERSION_PATCH 0
#endif
// TYKE_VERSION_STRING 由三个数字宏拼出：走 pkg-config 的调用方拿到的
// Cflags 无法可靠携带带引号的字符串宏，但可以携带数字宏。
#ifndef TYKE_VERSION_STRING
    #define TYKE_VERSION_STR_(x) #x
    #define TYKE_VERSION_STR(x) TYKE_VERSION_STR_(x)
    #define TYKE_VERSION_STRING                                                                  \
        TYKE_VERSION_STR(TYKE_VERSION_MAJOR) "." TYKE_VERSION_STR(TYKE_VERSION_MINOR) "."         \
            TYKE_VERSION_STR(TYKE_VERSION_PATCH)
#endif

namespace tyke
{
    /// @brief 主版本号。
    constexpr int kVersionMajor = TYKE_VERSION_MAJOR;
    /// @brief 次版本号。
    constexpr int kVersionMinor = TYKE_VERSION_MINOR;
    /// @brief 修订号。
    constexpr int kVersionPatch = TYKE_VERSION_PATCH;

    /**
     * @brief 版本字符串，形如 `1.0.0`。
     *
     * @note 返回的是**静态字符串**，可在任意线程调用，无需释放。
     */
    [[nodiscard]] inline const char *VersionString() noexcept
    {
        return TYKE_VERSION_STRING;
    }
} // namespace tyke
