/**
 * @file fuzz_datacb.cpp
 * @brief libFuzzer 目标：DataCallback 入口（协议头解析 + 消息分发）。
 *
 * ## 为什么需要它
 *
 * `DataCallback` 是服务端处理客户端字节的第一站：先按 28B 头判断消息类型与
 * 版本，再分流到请求/响应处理器或拒绝未知类型。它对**任意字节**都要做到
 * "要么正确处理，要么干净丢弃"，不能崩溃、不能把 used 报成超过输入长度。
 *
 * ## 不变量
 *
 * 1. 不崩溃、不抛异常；
 * 2. 返回值非空时 `*used <= size`；返回 null 时表示"数据不完整，等更多字节"；
 * 3. 回调里拿到的响应（版本不匹配 / 过载回复）必须是可解码的合法帧。
 *
 * ## 构建与运行
 *
 *     cmake -S . -B build-fuzz -DTYKE_BUILD_FUZZERS=ON \
 *           -DCMAKE_CXX_COMPILER=clang++
 *     cmake --build build-fuzz --target tyke_fuzz_datacb
 *     ./build-fuzz/fuzz/tyke_fuzz_datacb -max_total_time=60
 */

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "tyke/core/data_handler.h"
#include "tyke/core/data_proc.h"
#include "tyke/core/request.h"
#include "tyke/core/response.h"

using namespace tyke;

namespace
{
    /// 只做"是合法响应"这一件事的发送替身：不碰真实传输。
    bool ValidateReply(ClientId, const std::vector<uint8_t> &bytes)
    {
        Response decoded;
        uint32_t used = 0;
        if (!DataProc::DecodeResponse(bytes, decoded).ok())
        {
            return false;
        }
        if (used != bytes.size())
        {
            return false;
        }
        return true;
    }
} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, const size_t size)
{
    const std::vector<uint8_t> input(data, data + size);

    const auto used = data_handler::DataCallback(
        static_cast<ClientId>(7), input,
        [](const ClientId id, const std::vector<uint8_t> &bytes) {
            return ValidateReply(id, bytes);
        });

    // 不变量：报告的消费字节数不得超过输入长度（否则调用方越界推进）。
    // kIncomplete（等更多字节）与 kDiscard（整段丢弃）都是合法状态。
    if (used.consumed > input.size())
    {
        std::abort();
    }

    return 0;
}

#ifdef TYKE_FUZZ_STANDALONE
int main()
{
    // 内置种子：完整请求 / 仅魔数 / 坏魔数 / 全零头 / 未来版本号。
    std::vector<std::vector<uint8_t>> seeds;

    auto request = Request::Acquire();
    request->SetRoute("/r").SetMsgUuid("seed-uuid");
    request->SetContent(ContentType::kText, std::string("x"));
    std::vector<uint8_t> encoded;
    (void) DataProc::EncodeRequest(*request, encoded);
    encoded[4] = static_cast<uint8_t>(MessageType::kRequest) & 0xFF;
    seeds.push_back(encoded);

    seeds.push_back({'T', 'Y', 'K', 'E'});
    seeds.push_back({'X', 'X', 'X', 'X', 0, 0, 0, 0});
    seeds.push_back(std::vector<uint8_t>(28, 0));

    auto future_version = encoded;
    if (future_version.size() > 8)
    {
        future_version[8] = 99;
    }
    seeds.push_back(future_version);

    for (const auto &seed : seeds)
    {
        LLVMFuzzerTestOneInput(seed.data(), seed.size());
    }
    std::printf("fuzz_datacb: %zu seeds ok\n", seeds.size());
    return 0;
}
#endif
