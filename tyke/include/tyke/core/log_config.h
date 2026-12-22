/**
 * @file log_config.h
 * @brief 日志管理器声明。基于spdlog的日志系统，支持文件日志和日志级别配置。
 * @author Nick
 * @date 2026/04/19
 */

#pragma once

#include "tyke/common/tyke_export.h"

#include <cstdint>
#include <memory>
#include <spdlog/logger.h>
#include <string>
#include <vector>

#include "tyke/common/tyke_def.h"

namespace tyke
{
    /**
     * @brief 日志初始化选项
     *
     * 若无条件执行 `spdlog::set_default_logger(tyke_logger_)`，等于**劫持宿主的
     * 全局默认 logger**：宿主原本的 `spdlog::info(...)`、`SPDLOG_INFO(...)` 会
     * 突然写进 tyke 的日志文件，而且 `Stop()` 里的 `spdlog::shutdown()` 会把
     * 宿主的 logger 一起销毁。对一个"要嵌进别人进程"的三方库来说这是不可接受
     * 的，因此提供本选项结构。
     */
    struct LogInitOptions
    {
        /// @brief 是否把自己注册为 spdlog 的默认 logger。
        ///
        /// 默认 true 保持既有行为（独立进程/示例用着方便）；作为三方库嵌入
        /// 宿主时应设为 false——tyke 只创建自己的具名 logger，不碰宿主的默认 logger。
        bool install_as_default = true;

        /// @brief 是否创建控制台 sink。
        bool enable_console = true;

        /// @brief 是否创建文件 sink（false 时只需要 log_level，不产生文件）。
        bool enable_file = true;

        /// @brief Stop() 时是否调用 `spdlog::shutdown()`（会销毁宿主 logger）。
        ///
        /// 默认值跟随 `install_as_default`：装了默认 logger 才负责关掉；
        /// 未装则只 flush 自己的 sink，不干扰宿主。
        bool shutdown_spdlog_on_stop = true;
    };

    /** @brief 日志配置管理器。基于 spdlog，支持文件日志和运行时级别切换。 */
    class TYKE_API LogConfig
    {
    public:
        LogConfig()  = default;
        ~LogConfig() = default;

        /**
         * @brief 初始化日志系统
         *
         * 三方库嵌入宿主时应传 `LogInitOptions{install_as_default=false}`，
         * 这样既不会接管宿主的默认 logger，`Stop()` 也不会 `spdlog::shutdown()`。
         */
        BoolResult InitWithOptions(const std::string &log_path, const std::string &log_level,
                                   uint32_t file_size_mb, uint32_t file_count, const LogInitOptions &options);

        /** @brief 检查日志是否已初始化。 */
        [[nodiscard]] bool IsInitialized() const;

        /** @brief 动态修改日志级别。 */
        void SetLogLevel(const std::string &log_level) const;

        /** @brief 停止日志系统，刷新并关闭所有日志文件。 */
        void Stop() const;

        /**
         * @brief 获取 tyke 自己的 logger
         *
         * 未初始化时返回空 shared_ptr。上层若把 `install_as_default` 设为 false，
         * 就需要用本方法取 logger 来观测 tyke 的日志。
         */
        [[nodiscard]] std::shared_ptr<spdlog::logger> GetLogger() const { return tyke_logger_; }

    private:
        /// @brief tyke 自己的 logger 会 reset，允许重启）。
        ///
        /// 用 mutable 是为了让 const 的 Stop() 能清空它——否则第二次 Start
        /// 会误以为日志已初始化，悄悄沿用第一次的路径/级别。
        mutable std::shared_ptr<spdlog::logger> tyke_logger_;
        /// @brief Stop() 是否负责 `spdlog::shutdown()`见 LogInitOptions。
        mutable bool shutdown_on_stop_ = false;
    };

    /** @brief 获取全局日志配置单例。
     * 故意泄漏（与其它子系统单例一致）。日志是"最后关闭"的子系统，
     * 若它先于其它单例析构，退出阶段的任何 LOG_* 都会访问已销毁的 logger。
     * 让 logger 活到进程结束，由 Framework::Shutdown() 负责 flush。
     */
    inline LogConfig &GetGlobalLogConfig()
    {
        static LogConfig *instance = new LogConfig();
        return *instance;
    }
} // namespace tyke
