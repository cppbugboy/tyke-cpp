/**
 * @file wire_runner.cpp
 * @brief 三方对拍用的 C++ runner（协议层，零 I/O）。
 *
 * ## CLI 契约（与 Go/Rust runner 逐字一致）
 *
 * ```
 * wire_runner decode --hex <HEX>
 * ```
 *
 * 输出单行 JSON：
 *
 * ```
 * {"outcome":"ok","consumed":47,"discard":0,"msg_type":1,
 *  "metadata_len":17,"metadata_fnv":"0x…","content_len":10,"content_fnv":"0x…"}
 * {"outcome":"incomplete","consumed":0,"discard":0}
 * {"outcome":"invalid","consumed":0,"discard":28,"reason":"…"}
 * ```
 *
 * 判定**只来自** `DataProc::DecodeRequest`（被测的真实解码器）；
 * 指纹（FNV-1a 64）按 PROTOCOL.md 的布局对**输入原始切片**计算，
 * 不做重新序列化——否则会把 Go 的 JSON 转义/浮点格式差异混进来。
 *
 * 退出码：0 正常；2 用法错误；3 hex 非法。
 */

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "tyke/core/data_proc.h"
#include "tyke/core/request.h"

namespace
{
    constexpr uint32_t kHeaderSize = 28;

    bool HexToBytes(const std::string &hex, std::vector<uint8_t> &out)
    {
        std::string clean;
        clean.reserve(hex.size());
        for (const char c : hex)
        {
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r')
            {
                continue;
            }
            clean.push_back(c);
        }
        if (clean.size() % 2 != 0)
        {
            return false;
        }
        out.clear();
        out.reserve(clean.size() / 2);
        for (size_t i = 0; i < clean.size(); i += 2)
        {
            const auto nibble = [](const char c) -> int {
                if (c >= '0' && c <= '9')
                    return c - '0';
                if (c >= 'a' && c <= 'f')
                    return c - 'a' + 10;
                if (c >= 'A' && c <= 'F')
                    return c - 'A' + 10;
                return -1;
            };
            const int hi = nibble(clean[i]);
            const int lo = nibble(clean[i + 1]);
            if (hi < 0 || lo < 0)
            {
                return false;
            }
            out.push_back(static_cast<uint8_t>((hi << 4) | lo));
        }
        return true;
    }

    /// FNV-1a 64：三套实现各自十行，跨语言一致。
    uint64_t Fnv1a64(const uint8_t *data, const size_t size)
    {
        uint64_t hash = 0xcbf29ce484222325ULL;
        for (size_t i = 0; i < size; ++i)
        {
            hash ^= static_cast<uint64_t>(data[i]);
            hash *= 0x00000100000001b3ULL;
        }
        return hash;
    }

    uint32_t LeU32(const std::vector<uint8_t> &buf, const size_t offset)
    {
        return static_cast<uint32_t>(buf[offset]) | (static_cast<uint32_t>(buf[offset + 1]) << 8) |
               (static_cast<uint32_t>(buf[offset + 2]) << 16) |
               (static_cast<uint32_t>(buf[offset + 3]) << 24);
    }

    std::string JsonEscape(const std::string &s)
    {
        std::string out = "\"";
        for (const char c : s)
        {
            switch (c)
            {
                case '"':
                    out += "\\\"";
                    break;
                case '\\':
                    out += "\\\\";
                    break;
                case '\n':
                    out += "\\n";
                    break;
                case '\r':
                    out += "\\r";
                    break;
                case '\t':
                    out += "\\t";
                    break;
                default:
                    if (static_cast<unsigned char>(c) < 0x20)
                    {
                        char buf[8];
                        std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                        out += buf;
                    }
                    else
                    {
                        out += c;
                    }
                    break;
            }
        }
        out += "\"";
        return out;
    }
} // namespace

int main(int argc, char **argv)
{
    if (argc < 4 || std::strcmp(argv[1], "decode") != 0 || std::strcmp(argv[2], "--hex") != 0)
    {
        std::fprintf(stderr, "usage: wire_runner decode --hex <HEX>\n");
        return 2;
    }

    std::vector<uint8_t> bytes;
    if (!HexToBytes(argv[3], bytes))
    {
        std::fprintf(stderr, "invalid hex\n");
        return 3;
    }

    tyke::Request request;
    const auto result = tyke::DataProc::DecodeRequest(bytes, request);

    using tyke::DecodeState;
    if (result.state == DecodeState::kOk)
    {
        // 指纹取输入原始切片（布局由 PROTOCOL.md 固定）。
        const uint32_t meta_len    = LeU32(bytes, 20);
        const uint32_t content_len = LeU32(bytes, 24);
        const size_t meta_start    = kHeaderSize;
        const size_t meta_end      = meta_start + meta_len;
        const size_t content_end   = meta_end + content_len;
        std::printf(
            "{\"outcome\":\"ok\",\"consumed\":%u,\"discard\":0,\"msg_type\":%u,"
            "\"metadata_len\":%u,\"metadata_fnv\":\"0x%016llx\","
            "\"content_len\":%u,\"content_fnv\":\"0x%016llx\"}\n",
            result.consumed, LeU32(bytes, 4), meta_len,
            static_cast<unsigned long long>(Fnv1a64(bytes.data() + meta_start, meta_len)), content_len,
            static_cast<unsigned long long>(Fnv1a64(bytes.data() + meta_end, content_len)));
        (void) content_end;
        return 0;
    }

    if (result.state == DecodeState::kIncomplete)
    {
        std::printf("{\"outcome\":\"incomplete\",\"consumed\":0,\"discard\":0}\n");
        return 0;
    }

    std::printf("{\"outcome\":\"invalid\",\"consumed\":0,\"discard\":%u,\"reason\":%s}\n", result.consumed,
                JsonEscape(result.message).c_str());
    return 0;
}
