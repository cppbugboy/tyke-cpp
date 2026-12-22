/**
 * @file utils_test.cpp
 *
 * 服务名校验是最容易被忽视、但影响最直接的一层：名字非法时 C++ 侧会
 * 创建出"看似成功但客户端永远连不上"的管道/套接字。所以这里既验证
 * "什么算合法"，也验证"非法时给出的原因足够定位问题"
 */

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <string>
#include <vector>

#include <catch2/catch.hpp>

#include "test_util.h"

#include "tyke/common/tyke_utils.h"

using namespace tyke;

// =========================================================================
// UUID
// =========================================================================

TEST_CASE("utils: GenerateUUID produces RFC 4122 v4 shaped strings", "[utils][uuid]")
{
    for (int i = 0; i < 100; ++i)
    {
        const auto uuid = utils::GenerateUUID();
        CHECK(uuid.size() == 36);
        CHECK(utils::IsValidUUID(uuid));

        // 连字符位置
        CHECK(uuid[8] == '-');
        CHECK(uuid[13] == '-');
        CHECK(uuid[18] == '-');
        CHECK(uuid[23] == '-');

        // 版本位固定为 4，变体位固定为 8/9/a/b
        CHECK(uuid[14] == '4');
        CHECK(std::string("89abAB").find(uuid[19]) != std::string::npos);
    }
}

TEST_CASE("utils: GenerateUUID does not repeat", "[utils][uuid]")
{
    // 1000 个必须全部不同（v4 的碰撞概率低到可以当断言用）。
    std::vector<std::string> seen;
    seen.reserve(1000);
    for (int i = 0; i < 1000; ++i)
    {
        seen.push_back(utils::GenerateUUID());
    }
    std::sort(seen.begin(), seen.end());
    CHECK(std::adjacent_find(seen.begin(), seen.end()) == seen.end());
}

TEST_CASE("utils: IsValidUUID rejects malformed input", "[utils][uuid]")
{
    CHECK_FALSE(utils::IsValidUUID(""));
    CHECK_FALSE(utils::IsValidUUID("not-a-uuid"));
    CHECK_FALSE(utils::IsValidUUID("12345678-1234-1234-1234-12345678901"));   // 少一位
    CHECK_FALSE(utils::IsValidUUID("12345678-1234-1234-1234-1234567890123")); // 多一位
    CHECK_FALSE(utils::IsValidUUID("12345678123412341234123456789012"));      // 无连字符
    CHECK_FALSE(utils::IsValidUUID("zzzzzzzz-1234-1234-1234-123456789012"));  // 非十六进制

    // 合法形状（不校验版本位，与文档一致）
    CHECK(utils::IsValidUUID("12345678-1234-1234-1234-123456789012"));
    CHECK(utils::IsValidUUID("ABCDEF01-2345-6789-abcd-ef0123456789"));
}

// =========================================================================
// 时间戳
// =========================================================================

TEST_CASE("utils: GenerateTimestamp has ISO 8601 shape", "[utils][time]")
{
    const auto ts = utils::GenerateTimestamp();

    CHECK(ts.size() == 24);
    CHECK(ts[4] == '-');
    CHECK(ts[7] == '-');
    CHECK(ts[10] == 'T');
    CHECK(ts[13] == ':');
    CHECK(ts[16] == ':');
    CHECK(ts[19] == '.');
    CHECK(ts[23] == 'Z');

    // 只含数字与上述分隔符
    for (size_t i = 0; i < ts.size(); ++i)
    {
        const char c      = ts[i];
        const bool is_sep = (c == '-' || c == 'T' || c == ':' || c == '.' || c == 'Z');
        CHECK((std::isdigit(static_cast<unsigned char>(c)) != 0 || is_sep));
    }
}

// =========================================================================
// 临时目录
// =========================================================================

TEST_CASE("utils: GetTempDir returns a non-empty absolute path", "[utils][path]")
{
    const auto dir = utils::GetTempDir();
    CHECK_FALSE(dir.empty());

    // 用 std::filesystem 判断绝对性，而不是硬编码分隔符：Windows 的
    // temp_directory_path() 正常返回 "C:\Users\...\Temp"（**不带**尾部分隔符），
    // 但在某些环境下会带；Linux 一律不带。断言"是不是绝对路径"才是有意义的。
    const std::filesystem::path p(dir);
    CHECK(p.is_absolute());
}

// =========================================================================
// 服务名校验
// =========================================================================

TEST_CASE("utils: valid server names are accepted", "[utils][name]")
{
    CHECK(utils::ValidateServerName("tyke") == utils::ServerNameError::kOk);
    CHECK(utils::ValidateServerName("tyke_bus") == utils::ServerNameError::kOk);
    CHECK(utils::ValidateServerName("tyke-bus") == utils::ServerNameError::kOk);
    CHECK(utils::ValidateServerName("ABC123") == utils::ServerNameError::kOk);
    CHECK(utils::ValidateServerName("a") == utils::ServerNameError::kOk);

    // 64 字符是上限，恰好 64 必须合法。
    const std::string exactly_max(utils::kMaxServerNameLen, 'a');
    CHECK(utils::ValidateServerName(exactly_max) == utils::ServerNameError::kOk);
}

TEST_CASE("utils: invalid server names are rejected with a reason", "[utils][name]")
{
    // 空
    {
        std::string detail;
        CHECK(utils::ValidateServerName("") != utils::ServerNameError::kOk);
        CHECK(utils::ValidateServerName("", &detail) == utils::ServerNameError::kEmpty);
        CHECK_FALSE(detail.empty());
    }

    // 超长
    {
        std::string detail;
        const std::string too_long(utils::kMaxServerNameLen + 1, 'a');
        CHECK(utils::ValidateServerName(too_long) != utils::ServerNameError::kOk);
        CHECK(utils::ValidateServerName(too_long, &detail) == utils::ServerNameError::kTooLong);
        CHECK_FALSE(detail.empty());
    }

    // 非法字符
    {
        std::string detail;
        CHECK(utils::ValidateServerName("has space") != utils::ServerNameError::kOk);
        CHECK(utils::ValidateServerName("has space", &detail) ==
              utils::ServerNameError::kInvalidChar);
        CHECK_FALSE(detail.empty());

        // 这几类字符在 Windows 管道名或 Linux sun_path 上会出问题
        for (const char *bad : {"a/b", "a\\b", "a:b", "a*b", "a?b", "a\"b", "a<b", "a|b"})
        {
            CHECK(utils::ValidateServerName(bad) != utils::ServerNameError::kOk);
        }
    }
}

TEST_CASE("utils: ValidateServerName reports kOk for valid names", "[utils][name]")
{
    std::string detail;
    CHECK(utils::ValidateServerName("tyke_ok", &detail) == utils::ServerNameError::kOk);
    CHECK(detail.empty());

    // detail 传 nullptr 也必须安全
    CHECK(utils::ValidateServerName("tyke_ok", nullptr) == utils::ServerNameError::kOk);
    CHECK(utils::ValidateServerName("", nullptr) == utils::ServerNameError::kEmpty);
}

TEST_CASE("utils: kMaxServerNameLen leaves room for both platform prefixes", "[utils][name]")
{
    // Windows: \\.\pipe\<name>  前缀 9 字符，整条路径限 256
    // Linux:   \0tyke_<name>    前缀 6 字节，sun_path 限 108
    // 64 必须同时满足两者，这样同一个名字在两个平台上都能用。
    CHECK(utils::kMaxServerNameLen == 64);
    CHECK(9 + utils::kMaxServerNameLen < 256);
    CHECK(6 + utils::kMaxServerNameLen < 108);
}

// =========================================================================
// 测试辅助自身
// =========================================================================

TEST_CASE("util: UniqueServerName is legal and unique", "[util][selftest]")
{
    std::vector<std::string> names;
    for (int i = 0; i < 200; ++i)
    {
        const auto name = tyke_test_util::UniqueServerName("proto");
        CHECK(utils::ValidateServerName(name) == utils::ServerNameError::kOk);
        names.push_back(name);
    }
    std::sort(names.begin(), names.end());
    CHECK(std::adjacent_find(names.begin(), names.end()) == names.end());
}

TEST_CASE("util: Fnv1a32 matches the reference vectors", "[util][selftest]")
{
    CHECK(tyke_test_util::Fnv1a32(nullptr, 0) == 0x811C9DC5u);

    // "a" -> 0xe40c292c，"foobar" -> 0xbf9cf968（公开参考值）
    const std::string a = "a";
    CHECK(tyke_test_util::Fnv1a32(reinterpret_cast<const uint8_t *>(a.data()), a.size()) ==
          0xe40c292cu);

    const std::string foobar = "foobar";
    CHECK(tyke_test_util::Fnv1a32(reinterpret_cast<const uint8_t *>(foobar.data()),
                                  foobar.size()) == 0xbf9cf968u);
}

TEST_CASE("util: WaitUntil times out instead of hanging", "[util][selftest]")
{
    CHECK_FALSE(tyke_test_util::WaitUntil([] {
        return false;
    },
                                          50, 5));
    CHECK(tyke_test_util::WaitUntil([] {
        return true;
    },
                                    50, 5));
}
