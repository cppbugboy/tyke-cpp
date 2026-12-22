/**
 * @file tyke_utils.cpp
 * @brief 工具函数实现。提供 UUID 生成（v4 格式）、时间戳生成、临时目录获取、UUID/服务名校验。
 * @author Nick
 * @date 2026/04/19
 */

#include "tyke/common/tyke_utils.h"

#include "tyke/common/log_def.h"

#ifdef _WIN32
    #include <windows.h>
#else
    #include <cstdlib>
#endif

#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <iomanip>
#include <random>
#include <sstream>

namespace tyke::utils
{
    /**
     * @brief 生成符合 RFC 4122 v4 格式的 UUID 字符串。
     *
     * 格式：xxxxxxxx-xxxx-4xxx-yxxx-xxxxxxxxxxxx
     * 使用 thread_local mt19937 生成器避免每次调用创建 random_device 的开销。
     *
     * @return 36 字符 UUID 字符串（含连字符）
     */
    std::string GenerateUUID()
    {
        // thread_local static generator avoids the cost of creating random_device+mt19937
        // on every call. Seeded once per thread from std::random_device.
        thread_local std::mt19937 gen([]() {
            std::random_device rd;
            return std::mt19937(rd());
        }());
        std::uniform_int_distribution<> dis(0, 15);
        std::uniform_int_distribution<> dis2(8, 11);

        static constexpr char kHex[] = "0123456789abcdef";
        char buf[36];
        size_t n        = 0;
        const auto put4 = [&](const int value) {
            buf[n++] = kHex[value & 0xF];
        };

        for (int i = 0; i < 8; ++i)
            put4(dis(gen));
        buf[n++] = '-';
        for (int i = 0; i < 4; ++i)
            put4(dis(gen));
        buf[n++] = '-';
        buf[n++] = '4';
        for (int i = 0; i < 3; ++i)
            put4(dis(gen));
        buf[n++] = '-';
        put4(dis2(gen));
        for (int i = 0; i < 3; ++i)
            put4(dis(gen));
        buf[n++] = '-';
        for (int i = 0; i < 12; ++i)
            put4(dis(gen));

        return std::string(buf, n);
    }

    /**
     * @brief 生成当前时间戳字符串。
     *
     * 格式：YYYY-MM-DD HH:MM:SS.mmm
     *
     * @return 时间戳字符串
     */
    std::string GenerateTimestamp()
    {
        const auto now = std::chrono::system_clock::now();

        const auto ms    = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000;
        const auto timer = std::chrono::system_clock::to_time_t(now);

        // 必须用 gmtime（UTC）而不是 localtime：时间戳会写进元数据并在
        // 另一台机器/另一个时区被读取，本地时间是不可比的。
        std::tm bt{};
#ifdef _WIN32
        gmtime_s(&bt, &timer);
#else
        gmtime_r(&timer, &bt);
#endif

        char buf[32];
        const int n = std::snprintf(buf, sizeof(buf), "%04d-%02d-%02dT%02d:%02d:%02d.%03dZ",
                                    bt.tm_year + 1900, bt.tm_mon + 1, bt.tm_mday, bt.tm_hour, bt.tm_min,
                                    bt.tm_sec, static_cast<int>(ms));
        if (n <= 0)
            return {};
        return std::string(buf, static_cast<size_t>(n));
    }

    /**
     * @brief 校验 UUID 格式是否合法。
     *
     * 要求 36 字符长度，连字符在第 8/13/18/23 位，其余为十六进制字符。
     *
     * @param uuid 待校验的字符串
     * @return true 格式合法，false 格式非法
     */
    bool IsValidUUID(std::string_view uuid)
    {
        if (uuid.size() != 36)
            return false;
        for (size_t i = 0; i < uuid.size(); ++i)
        {
            const char c = uuid[i];
            if (i == 8 || i == 13 || i == 18 || i == 23)
            {
                if (c != '-')
                    return false;
            }
            else
            {
                if (!std::isxdigit(static_cast<unsigned char>(c)))
                    return false;
            }
        }
        return true;
    }

    /** @brief 获取系统临时目录路径。失败时返回空字符串并记录警告。 */
    std::string GetTempDir()
    {
        std::error_code ec;
        const auto temp = std::filesystem::temp_directory_path(ec);
        // 环境变量可能污染返回值：POSIX 的 temp_directory_path() 会读取
        // TMPDIR/TMP，而某些宿主（例如 WSL 里从 Windows 继承的 TMP=C:\...）
        // 会给出一个**相对路径**。这样的路径拼上 "/tyke.log" 后取决于进程
        // 当前目录，日志文件会落在不可预期的位置（测试里也直接表现为
        // is_absolute() 断言失败）。这里要求绝对路径；否则回退平台默认值。
        if (!ec && temp.is_absolute())
        {
            std::string temp_dir = temp.string();
            LOG_DEBUG("temp dir: {}", temp_dir);
            return temp_dir;
        }
        if (ec)
        {
            LOG_WARN("Failed to get temp dir: {}", ec.message());
        }
        else
        {
            LOG_WARN("temp dir is not absolute ({}), falling back to platform default", temp.string());
        }
#ifdef _WIN32
        // GetTempPathA 返回的始终是绝对路径。
        char buffer[MAX_PATH] = {};
        const DWORD length    = GetTempPathA(MAX_PATH, buffer);
        if (length > 0 && length < MAX_PATH)
        {
            std::string fallback(buffer, length);
            LOG_DEBUG("temp dir fallback: {}", fallback);
            return fallback;
        }
#else
        // POSIX 没有更权威的查询接口；/tmp 是 FHS 规定的临时目录。
        return "/tmp";
#endif
        return "";
    }

    /**
     * @brief 详细的 IPC 服务名校验
     *
     * 校验规则：[A-Za-z0-9_-]，非空且不超过平台路径允许的长度；
     * 失败原因分类返回，并通过 `detail` 给出可读描述（含平台约束来源）。
     */
    ServerNameError ValidateServerName(std::string_view name, std::string *detail)
    {
        auto set_detail = [detail](std::string text) {
            if (detail != nullptr)
            {
                *detail = std::move(text);
            }
        };

        if (name.empty())
        {
            set_detail("server name is empty");
            return ServerNameError::kEmpty;
        }
        if (name.size() > kMaxServerNameLen)
        {
            set_detail("server name too long: " + std::to_string(name.size()) + " > " +
                       std::to_string(kMaxServerNameLen) +
                       " (Windows pipe path is limited to 256 chars, Linux sun_path to 108)");
            return ServerNameError::kTooLong;
        }
        for (size_t i = 0; i < name.size(); ++i)
        {
            const char c = name[i];
            if (!std::isalnum(static_cast<unsigned char>(c)) && c != '_' && c != '-')
            {
                set_detail(std::string("illegal character '") + c + "' at offset " + std::to_string(i) +
                           "; allowed: [A-Za-z0-9_-]");
                return ServerNameError::kInvalidChar;
            }
        }
        set_detail({});
        return ServerNameError::kOk;
    }
} // namespace tyke::utils
