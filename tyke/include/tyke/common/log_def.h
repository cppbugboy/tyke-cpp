/**
 * @file log_def.h
 * @brief 日志系统宏定义。基于spdlog封装DEBUG/INFO/WARN/ERROR四级日志输出宏，
 *        自动携带源文件、行号和函数名信息。
 * @author Nick
 * @date 2026/04/19
 *
 * @details
 * 每个宏在执行日志输出前先检查日志级别是否启用（should_log），
 * 避免不必要的参数求值和格式化开销。
 */

#pragma once

#include <spdlog/spdlog.h>

#include "tyke/common/tyke_export.h"

namespace tyke::log
{
    /**
     * @brief 返回 tyke 内部日志应写入的 logger（可能为空）。
     *
     * @note 线程安全（内部读一个 atomic 指针）。
     * @note 定义在 core/log_config.cpp，避免 common 层依赖 core 层。
     */
    TYKE_API spdlog::logger *ActiveLoggerRaw() noexcept;
} // namespace tyke::log

/**
 * @brief 输出DEBUG级别日志
 * @note 仅在spdlog调试级别启用时产生输出
 */
#define LOG_DEBUG(...)                                                                                              \
    do                                                                                                              \
    {                                                                                                               \
        if (auto *tyke_active_logger_ = ::tyke::log::ActiveLoggerRaw();                                             \
            tyke_active_logger_ && tyke_active_logger_->should_log(spdlog::level::debug))                           \
        {                                                                                                           \
            tyke_active_logger_->log(spdlog::source_loc{__FILE__, __LINE__, SPDLOG_FUNCTION}, spdlog::level::debug, \
                                     __VA_ARGS__);                                                                  \
        }                                                                                                           \
    } while (0)

/**
 * @brief 输出INFO级别日志
 */
#define LOG_INFO(...)                                                                                              \
    do                                                                                                             \
    {                                                                                                              \
        if (auto *tyke_active_logger_ = ::tyke::log::ActiveLoggerRaw();                                            \
            tyke_active_logger_ && tyke_active_logger_->should_log(spdlog::level::info))                           \
        {                                                                                                          \
            tyke_active_logger_->log(spdlog::source_loc{__FILE__, __LINE__, SPDLOG_FUNCTION}, spdlog::level::info, \
                                     __VA_ARGS__);                                                                 \
        }                                                                                                          \
    } while (0)

/**
 * @brief 输出WARN级别日志
 */
#define LOG_WARN(...)                                                                                              \
    do                                                                                                             \
    {                                                                                                              \
        if (auto *tyke_active_logger_ = ::tyke::log::ActiveLoggerRaw();                                            \
            tyke_active_logger_ && tyke_active_logger_->should_log(spdlog::level::warn))                           \
        {                                                                                                          \
            tyke_active_logger_->log(spdlog::source_loc{__FILE__, __LINE__, SPDLOG_FUNCTION}, spdlog::level::warn, \
                                     __VA_ARGS__);                                                                 \
        }                                                                                                          \
    } while (0)

/**
 * @brief 输出ERROR级别日志
 */
#define LOG_ERROR(...)                                                                                            \
    do                                                                                                            \
    {                                                                                                             \
        if (auto *tyke_active_logger_ = ::tyke::log::ActiveLoggerRaw();                                           \
            tyke_active_logger_ && tyke_active_logger_->should_log(spdlog::level::err))                           \
        {                                                                                                         \
            tyke_active_logger_->log(spdlog::source_loc{__FILE__, __LINE__, SPDLOG_FUNCTION}, spdlog::level::err, \
                                     __VA_ARGS__);                                                                \
        }                                                                                                         \
    } while (0)
