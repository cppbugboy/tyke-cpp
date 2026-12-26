/**
 * @file wire_runner.cpp
 * @brief 三方对拍用的 C++ runner（协议层，零 I/O）。
 *
 * ## CLI 契约（与 Go/Rust runner 逐字一致）
 *
 * ```
 * wire_runner decode --hex <HEX>
 * wire_runner semantic --hex <HEX>
 * ```
 *
 * `decode` 输出单行 JSON：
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
 * `semantic`（PROTOCOL.md §6）：按线协议头 `msg_type` 选择方向（5–8 为
 * Response，其余为 Request），用真实解码器解码、经 Request/Response 业务对象
 * 再经真实编码器编码，输出单行 JSON：
 *
 * ```
 * {"outcome":"ok","msg_type":1,"consumed":47,"discard":0,"reencoded_hex":"…"}
 * {"outcome":"encode_failed","msg_type":1,"consumed":47,"discard":0,
 *  "encode_error_code":18,"encode_error_reason":"…"}
 * {"outcome":"invalid","msg_type":1,"consumed":0,"discard":47,"reason":"…"}
 * {"outcome":"incomplete","msg_type":0,"consumed":0,"discard":0}
 * ```
 *
 * 退出码：0 正常；2 用法错误；3 hex 非法。
 *
 * stdout 只输出结果 JSON（启动时关闭 spdlog 日志，且 `reason` 字符串把非 ASCII
 * 原始字节转义为 `\u00XX`），与 Go/Rust runner 的 stdout 契约一致。
 */

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include <spdlog/spdlog.h>

#include "tyke/core/data_proc.h"
#include "tyke/core/request.h"
#include "tyke/core/response.h"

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
                    else if (static_cast<unsigned char>(c) >= 0x80)
                    {
                        // 错误消息可能夹带原始字节（如非法 UTF-8 的输入片段），
                        // 按字节转义成 \u00XX，保证 stdout 上的 JSON 始终是合法 UTF-8。
                        char buf[8];
                        std::snprintf(buf, sizeof(buf), "\\u%04x",
                                      static_cast<unsigned>(static_cast<unsigned char>(c)));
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
    std::string HexEncode(const std::vector<uint8_t> &data)
    {
        static const char kDigits[] = "0123456789abcdef";
        std::string out(data.size() * 2, '0');
        for (size_t i = 0; i < data.size(); ++i)
        {
            out[2 * i]     = kDigits[data[i] >> 4];
            out[2 * i + 1] = kDigits[data[i] & 0x0F];
        }
        return out;
    }

    /// 语义/往返模式（PROTOCOL.md §6）：解码 → Request/Response 业务对象 → 再编码。
    int RunSemantic(const std::vector<uint8_t> &bytes)
    {
        const uint32_t wire_type = bytes.size() >= kHeaderSize ? LeU32(bytes, 4) : 0;
        const bool is_response   = wire_type >= 5 && wire_type <= 8;

        tyke::Request request;
        tyke::Response response;
        const tyke::DecodeResult result = is_response ? tyke::DataProc::DecodeResponse(bytes, response)
                                                      : tyke::DataProc::DecodeRequest(bytes, request);

        using tyke::DecodeState;
        if (result.state == DecodeState::kIncomplete)
        {
            std::printf("{\"outcome\":\"incomplete\",\"msg_type\":%u,\"consumed\":0,\"discard\":0}\n",
                        wire_type);
            return 0;
        }
        if (result.state == DecodeState::kInvalid)
        {
            std::printf("{\"outcome\":\"invalid\",\"msg_type\":%u,\"consumed\":0,\"discard\":%u,"
                        "\"reason\":%s}\n",
                        wire_type, result.consumed, JsonEscape(result.message).c_str());
            return 0;
        }

        std::vector<uint8_t> out;
        const tyke::Status status = is_response ? tyke::DataProc::EncodeResponse(response, out)
                                                : tyke::DataProc::EncodeRequest(request, out);
        if (!status)
        {
            std::printf("{\"outcome\":\"encode_failed\",\"msg_type\":%u,\"consumed\":%u,"
                        "\"discard\":0,\"encode_error_code\":%u,\"encode_error_reason\":%s}\n",
                        wire_type, result.consumed, static_cast<unsigned>(status.error().code()),
                        JsonEscape(status.error().message()).c_str());
            return 0;
        }
        const std::string hex = HexEncode(out);
        std::printf("{\"outcome\":\"ok\",\"msg_type\":%u,\"consumed\":%u,\"discard\":0,"
                    "\"reencoded_hex\":\"%s\"}\n",
                    wire_type, result.consumed, hex.c_str());
        return 0;
    }
} // namespace

int main(int argc, char **argv)
{
    // stdout 是机器可读的 JSON 契约（Go/Rust runner 同样只写 JSON）：关闭 tyke 默认
    // 日志，避免 DataProc 的 LOG_ERROR 行与 JSON 交错，也避免 Windows 上 spdlog
    // （WriteFile 直写句柄）与 printf（CRT 缓冲）之间的刷出顺序竞争。
    spdlog::set_level(spdlog::level::off);
    const bool is_decode   = argc >= 4 && std::strcmp(argv[1], "decode") == 0;
    const bool is_semantic = argc >= 4 && std::strcmp(argv[1], "semantic") == 0;
    if ((!is_decode && !is_semantic) || std::strcmp(argv[2], "--hex") != 0)
    {
        std::fprintf(stderr, "usage: wire_runner <decode|semantic> --hex <HEX>\n");
        return 2;
    }

    std::vector<uint8_t> bytes;
    if (!HexToBytes(argv[3], bytes))
    {
        std::fprintf(stderr, "invalid hex\n");
        return 3;
    }

    if (is_semantic)
    {
        return RunSemantic(bytes);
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
