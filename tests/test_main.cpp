/**
 * @file test_main.cpp
 * @brief Catch2 v2 的 main 实现（每个测试可执行文件各编译一份）。
 *
 * 这里同时做两件初始化：
 *   - 让 tyke 的日志走控制台并按环境变量 TYKE_LOG_LEVEL 调整级别（默认 warn，
 *     让测试输出聚焦在断言上，而不是被 DEBUG 淹掉）；
 *   - 不把 tyke 注册为 spdlog 默认 logger
 */
#define CATCH_CONFIG_MAIN
#include <catch2/catch.hpp>

#include <cstdlib>
#include <string>

#include "tyke/common/log_def.h"
#include "tyke/core/log_config.h"

namespace
{
    /// @brief 测试进程启动时的日志初始化（静态对象，早于 main 里的用例执行）。
    struct TestLogBootstrap
    {
        TestLogBootstrap()
        {
#if defined(_MSC_VER)
            // MSVC 的 getenv 会报 C4996；测试进程是独占的，用 _dupenv_s 更干净。
            char *level_raw             = nullptr;
            size_t level_len            = 0;
            const bool has_level        = _dupenv_s(&level_raw, &level_len, "TYKE_LOG_LEVEL") == 0 && level_raw != nullptr;
            const std::string log_level = has_level ? std::string(level_raw) : "warn";
            std::free(level_raw);
#else
            const char *level           = std::getenv("TYKE_LOG_LEVEL");
            const std::string log_level = (level != nullptr) ? level : "warn";
#endif

            tyke::LogInitOptions options;
            options.install_as_default      = true;  // 测试进程是独占进程，装上便于观察
            options.enable_file             = false; // 测试不落盘，避免 CI 里残留文件
            options.shutdown_spdlog_on_stop = true;

            (void) tyke::GetGlobalLogConfig().InitWithOptions("", log_level, 0, 0, options);
        }

        ~TestLogBootstrap()
        {
            // 显式停掉，避免 spdlog 在静态析构期与 tyke 的线程池竞争。
            tyke::GetGlobalLogConfig().Stop();
        }
    };

    const TestLogBootstrap g_log_bootstrap;
} // namespace
