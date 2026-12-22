/**
 * @file log_config.cpp
 * @brief 日志管理器实现。基于 spdlog 的日志系统，支持文件日志（rotating_file_sink）和日志级别配置。
 * @author Nick
 * @date 2026/04/19
 */

#include "tyke/core/log_config.h"

#include <spdlog/sinks/rotating_file_sink.h>
#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/spdlog.h>
#include <atomic>
#include <unordered_map>

#include "tyke/common/log_def.h"

namespace tyke
{
    /**
     * @brief tyke 内部日志当前应写入的 logger
     *
     * 用一个 atomic 指针镜像 `tyke_logger_`，因为 `LOG_*` 宏在热路径上被调用，
     * 每次都去碰 shared_ptr 会有额外开销，而且 Init/Stop 与宏可能在不同线程。
     * 指针只在 Init 成功与 Stop 时更新，天然与 shared_ptr 的生死一致。
     */
    namespace
    {
        std::atomic<spdlog::logger *> g_active_logger{nullptr};
    } // namespace

    /// @brief `LOG_*` 宏实际调用的入口
    spdlog::logger *tyke::log::ActiveLoggerRaw() noexcept
    {
        if (auto *logger = g_active_logger.load(std::memory_order_acquire); logger != nullptr)
        {
            return logger;
        }
        return spdlog::default_logger_raw();
    }

    /** @brief 检查日志系统是否已初始化（tyke_logger_ 非空）。 */
    bool LogConfig::IsInitialized() const
    {
        return tyke_logger_ != nullptr;
    }

    /**
     * @brief 带选项的初始化
     */
    BoolResult LogConfig::InitWithOptions(const std::string &log_path, const std::string &log_level,
                                          uint32_t file_size_mb, uint32_t file_count,
                                          const LogInitOptions &options)
    {
        if (tyke_logger_)
        {
            // 已经初始化过：sink 不能重建（会丢掉宿主可能持有的 logger 引用），
            // 但**行为选项必须按本次调用生效**。
            SetLogLevel(log_level);
            // 即使重入也要刷新镜像指针（SetLogLevel 会重建 logger 对象）。
            g_active_logger.store(tyke_logger_.get(), std::memory_order_release);

            if (options.install_as_default)
            {
                spdlog::set_default_logger(tyke_logger_);
            }
            shutdown_on_stop_ = options.install_as_default && options.shutdown_spdlog_on_stop;

            LOG_DEBUG("Tyke log already initialized, re-applied options: install_as_default={}, "
                      "shutdown_on_stop={}",
                      options.install_as_default, shutdown_on_stop_);
            return Status::Ok();
        }

        try
        {
            std::vector<spdlog::sink_ptr> sinks;
            if (options.enable_console)
            {
                auto console_sink = std::make_shared<spdlog::sinks::stdout_color_sink_mt>();
                console_sink->set_level(spdlog::level::trace);
                sinks.push_back(console_sink);
            }
            if (options.enable_file && !log_path.empty())
            {
                const auto max_size = static_cast<size_t>(file_size_mb) * 1024 * 1024;
                auto file_sink =
                    std::make_shared<spdlog::sinks::rotating_file_sink_mt>(log_path, max_size, file_count);
                file_sink->set_level(spdlog::level::trace);
                sinks.push_back(file_sink);
            }
            if (sinks.empty())
            {
                return Status::Err("log init requires at least one sink (console or file)");
            }

            tyke_logger_ = std::make_shared<spdlog::logger>("tyke", sinks.begin(), sinks.end());
            tyke_logger_->set_pattern("[%Y-%m-%d %H:%M:%S.%e] [%^%l%$] [%t] %v");

            SetLogLevel(log_level);
            // 让内部 LOG_* 从此刻起写 tyke 自己的 sink（与是否接管
            // 宿主默认 logger 无关）。这是嵌入式场景下日志不再丢失的前提。
            g_active_logger.store(tyke_logger_.get(), std::memory_order_release);

            // 只有在明确要求时才接管全局默认 logger。
            if (options.install_as_default)
            {
                spdlog::set_default_logger(tyke_logger_);
            }
            // 记下 Stop() 的处置方式：不接管宿主就不要 shutdown 整个 spdlog。
            shutdown_on_stop_ = options.install_as_default && options.shutdown_spdlog_on_stop;

            LOG_INFO("Tyke log system initialized, path={}, level={}, max_size={}MB, max_files={}, "
                     "install_as_default={}, console={}, file={}",
                     log_path, log_level, file_size_mb, file_count, options.install_as_default,
                     options.enable_console, options.enable_file);
            return Status::Ok();
        }
        catch (const std::exception &e)
        {
            return Status::Err(std::string("Failed to initialize log system: ") + e.what());
        }
    }

    /**
     * @brief 动态设置日志级别。
     *
     * 仅对已初始化的 logger 生效；未初始化时静默返回。
     * 未识别的级别字符串默认为 info。
     */
    void LogConfig::SetLogLevel(const std::string &log_level) const
    {
        if (!tyke_logger_)
        {
            return;
        }

        static const std::unordered_map<std::string, spdlog::level::level_enum> level_map = {
            {"trace", spdlog::level::trace},
            {"debug", spdlog::level::debug},
            {"info", spdlog::level::info},
            {"warn", spdlog::level::warn},
            {"error", spdlog::level::err},
            {"critical", spdlog::level::critical}};
        auto it = level_map.find(log_level);
        tyke_logger_->set_level(it != level_map.end() ? it->second : spdlog::level::info);
        LOG_DEBUG("Log level set to: {}", log_level);
    }

    /** @brief 停止日志系统：flush 缓冲区并调用 spdlog::shutdown。 */
    void LogConfig::Stop() const
    {
        if (tyke_logger_)
        {
            LOG_INFO("Tyke log system shutting down");
            tyke_logger_->flush();
            // 只有在 Init 时接管了全局默认 logger，才负责 shutdown；
            // 否则一旦调用 spdlog::shutdown() 会把宿主的 logger 一起销毁。
            if (shutdown_on_stop_)
            {
                spdlog::shutdown();
            }
            // 清空实例，允许 Start→Shutdown→Start。
            //
            // 先把镜像指针清掉，再释放 shared_ptr —— 否则宏可能拿到
            // 一个已析构的 logger（Stop 与业务线程并发时）。
            g_active_logger.store(nullptr, std::memory_order_release);
            // 注意：接管了全局默认 logger 时，spdlog::shutdown() 已销毁全局
            // registry，这里必须把悬空指针清掉，避免后续宏在重启前访问它。
            tyke_logger_.reset();
        }
    }
} // namespace tyke
