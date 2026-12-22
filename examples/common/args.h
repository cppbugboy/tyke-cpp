/**
 * @file args.h
 * @brief 示例共用的小工具：极简命令行解析 + Ctrl+C 停止信号。
 *
 * 各示例的目的是演示 tyke 的用法，而不是演示如何解析 argv。把这两件与框架
 * 无关的琐事集中在这里，示例正文就只剩"tyke 怎么用"。
 *
 * @note 这是**示例**用的极简实现：只支持 `-key value` 形式，不支持 `--key=value`、
 *       短选项合并等。正式程序的参数解析请用专门的库。
 */

#pragma once

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace tyke_example
{
    /**
     * @brief 极简参数解析器。
     *
     * 用法：
     * @code
     * tyke_example::Args args(argc, argv);
     * const std::string addr = args.Get("-addr", "tyke_demo_server");
     * const int count = args.GetInt("-count", 8);
     * const std::string mode = args.Positional("all");   // 子命令
     * @endcode
     */
    class Args
    {
    public:
        Args(const int argc, char **argv)
        {
            for (int i = 1; i < argc; ++i)
            {
                const std::string token = argv[i];
                // `-key value` 成对出现；不满足该形状的参数按位置参数收集。
                if (token.size() > 1 && token[0] == '-' && i + 1 < argc &&
                    !(argv[i + 1][0] == '-' && argv[i + 1][1] != '\0'))
                {
                    key_values_.emplace_back(token, argv[++i]);
                }
                else
                {
                    positional_.push_back(token);
                }
            }
        }

        /// @brief 读取字符串参数；未提供时返回 fallback。
        [[nodiscard]] std::string Get(const std::string &key, const char *fallback) const
        {
            for (const auto &[k, v] : key_values_)
            {
                if (k == key)
                {
                    return v;
                }
            }
            return fallback;
        }

        /// @brief 读取整数参数；未提供或解析失败时返回 fallback。
        [[nodiscard]] int GetInt(const std::string &key, const int fallback) const
        {
            for (const auto &[k, v] : key_values_)
            {
                if (k == key)
                {
                    return static_cast<int>(std::strtol(v.c_str(), nullptr, 10));
                }
            }
            return fallback;
        }

        /// @brief 读取第一个位置参数（子命令）；没有时返回 fallback。
        [[nodiscard]] std::string Positional(const char *fallback) const
        {
            return positional_.empty() ? fallback : positional_.front();
        }

    private:
        std::vector<std::pair<std::string, std::string>> key_values_;
        std::vector<std::string> positional_;
    };

    /// @brief Ctrl+C / SIGTERM 的停止标记（信号处理函数里只能碰原子量）。
    inline std::atomic<bool> &StopFlag()
    {
        static std::atomic<bool> flag{false};
        return flag;
    }

    /**
     * @brief 安装 Ctrl+C / SIGTERM 处理器。
     *
     * 示例服务端没有业务逻辑要跑，它存在只是为了被客户端连接，因此收到信号后
     * 退出循环、按正常顺序 Shutdown 即可——比被 taskkill 强杀更能演示"优雅关闭"。
     */
    inline void InstallStopHandler()
    {
        const auto handler = [](int) {
            StopFlag().store(true);
        };
        std::signal(SIGINT, handler);
        std::signal(SIGTERM, handler);
    }

    /// @brief 是否已经收到停止信号。
    inline bool StopRequested()
    {
        return StopFlag().load();
    }

    /**
     * @brief 阻塞直到收到停止信号。
     *
     * 分片 sleep 而不是一次睡到底：停止信号要能在一个轮询周期内被看到。
     */
    inline void WaitForStop()
    {
        while (!StopRequested())
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
    }
} // namespace tyke_example
