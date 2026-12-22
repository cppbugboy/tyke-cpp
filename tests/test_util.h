/**
 * @file test_util.h
 * @brief 测试辅助工具（header-only）。
 */

#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <string>
#include <thread>
#include <vector>

#if defined(_WIN32)
    #include <windows.h>
#else
    #include <unistd.h>
#endif

namespace tyke_test_util
{
    /**
     * @brief 生成一个本次运行内唯一的合法 IPC 服务名。
     *
     * 格式 `t<cpp|go>_<pid>_<seq>`，只含字母/数字/下划线，长度远小于 64。
     * 用 pid 是为了让并行的多个测试进程互不撞名；seq 用于同进程内区分。
     *
     * @param tag 短标签（例如 "proto"），会被截断到 8 字符。
     */
    inline std::string UniqueServerName(const char *tag = "t")
    {
        static std::atomic<uint64_t> seq{0};
        const auto n = seq.fetch_add(1, std::memory_order_relaxed);

        std::string safe_tag;
        for (const char *p = tag; *p != '\0' && safe_tag.size() < 8; ++p)
        {
            const char c  = *p;
            const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                            (c >= '0' && c <= '9') || c == '_';
            safe_tag.push_back(ok ? c : '_');
        }

        std::string name = "t" + safe_tag + "_";
#if defined(_WIN32)
        name += std::to_string(static_cast<unsigned long>(GetCurrentProcessId()));
#else
        name += std::to_string(static_cast<unsigned long>(getpid()));
#endif
        name += "_";
        name += std::to_string(n);
        return name;
    }

    /**
     * 两端必须逐位相同，否则"内容一致性"校验会变成各说各话。
     */
    inline uint32_t Fnv1a32(const uint8_t *data, const size_t size)
    {
        uint32_t h = 0x811C9DC5u;
        for (size_t i = 0; i < size; ++i)
        {
            h ^= static_cast<uint32_t>(data[i]);
            h *= 0x01000193u;
        }
        return h;
    }

    template<typename Container>
    uint32_t Fnv1a32(const Container &c)
    {
        return Fnv1a32(c.data(), c.size());
    }

    /**
     * @brief 轮询等待谓词为真。
     *
     * @param pred 谓词。
     * @param timeout_ms 超时（毫秒）。
     * @param poll_ms 轮询间隔（毫秒）。
     * @return true 在超时前变为真。
     */
    inline bool WaitUntil(const std::function<bool()> &pred, const uint32_t timeout_ms = 5000,
                          const uint32_t poll_ms = 5)
    {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (std::chrono::steady_clock::now() < deadline)
        {
            if (pred())
            {
                return true;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(poll_ms));
        }
        return pred();
    }

    /// @brief 生成 size 字节的可校验内容（第 i 字节 = i % 251 + 1，永不为 0）。
    inline std::vector<uint8_t> MakePattern(const size_t size)
    {
        std::vector<uint8_t> out(size);
        for (size_t i = 0; i < size; ++i)
        {
            out[i] = static_cast<uint8_t>((i % 251) + 1);
        }
        return out;
    }

    /**
     * @brief 生成多种尺寸的测试数据（覆盖"不分片 / 恰好一片 / 多片"三个区间）。
     *
     * 64KB 是 kFragmentChunkSize：小于它的走 kMsgData 直发，大于它的走
     * kMsgDataFragment 分片。边界值必须在列表里，否则分片路径永远测不到。
     */
    inline std::vector<size_t> SizeMatrix()
    {
        return {0, 1, 2, 15, 28, 64, 255, 1024, 4096,
                64 * 1024 - 1, 64 * 1024, 64 * 1024 + 1,
                200 * 1024, 1024 * 1024};
    }
} // namespace tyke_test_util
