/**
 * @file fuzz_decode.cpp
 * @brief libFuzzer 目标：请求/响应解码器。
 *
 * ## 为什么需要它
 *
 * `Decode` 是整条链路上唯一"把任意不可信字节交给 JSON 与长度字段解析"的地方。
 * 单元测试只能覆盖已知的边界值；随机输入才能找出"某个长度组合会让 dataSize
 * 越界"这类问题——Go 侧的同类 fuzz 就真的抓到过一次越界。
 *
 * ## 不变量（任何输入都必须满足）
 *
 * 1. 不崩溃、不抛异常逃逸；
 * 2. 返回值的 `data_size` 永远不超过输入长度（调用方据此推进读缓冲）；
 * 3. 解码成功时，重新编码必须成功（不产生非法状态）。
 *
 * ## 构建与运行
 *
 * 只在 clang + libFuzzer 下可用（单独 target，不进 ctest）：
 *
 *     cmake -S . -B build-fuzz -DTYKE_BUILD_FUZZERS=ON \
 *           -DCMAKE_CXX_COMPILER=clang++
 *     cmake --build build-fuzz --target tyke_fuzz_decode
 *     ./build-fuzz/fuzz/tyke_fuzz_decode -max_total_time=60
 *
 * 也支持单次执行（用于 CI/冒烟）：`./tyke_fuzz_decode <file>`
 */

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "tyke/core/data_proc.h"
#include "tyke/core/request.h"
#include "tyke/core/response.h"

using namespace tyke;

namespace
{
    /// 生成一条合法请求作为种子，便于 fuzzer 从"结构正确"的输入开始变异。
    std::vector<uint8_t> SeedRequest()
    {
        auto request = Request::Acquire();
        request->SetModule("m").SetRoute("/r").SetMsgUuid("fuzz-uuid");
        request->SetContent(ContentType::kText, std::string("payload"));
        std::vector<uint8_t> out;
        (void) DataProc::EncodeRequest(*request, out);
        return out;
    }

    std::vector<uint8_t> SeedResponse()
    {
        auto response = Response::Acquire();
        response->SetResult(StatusCode::kSuccess, "ok").SetTopic("t");
        response->SetContent(ContentType::kText, std::string("payload"));
        std::vector<uint8_t> out;
        (void) DataProc::EncodeResponse(*response, out);
        return out;
    }
} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, const size_t size)
{
    const std::vector<uint8_t> input(data, data + size);

    // ---- 请求解码 ----
    {
        const auto request = Request::Acquire();
        const auto decoded = DataProc::DecodeRequest(input, *request);

        // 不变量 2：consumed 不得超过输入长度（否则调用方会越界推进缓冲）。
        if (decoded.consumed > input.size())
        {
            std::abort();
        }

        // 不变量 3：解码成功 → 重新编码必须成功。
        if (decoded.ok())
        {
            std::vector<uint8_t> reencoded;
            if (!DataProc::EncodeRequest(*request, reencoded).ok())
            {
                std::abort();
            }
        }
    }

    // ---- 响应解码 ----
    {
        const auto response = Response::Acquire();
        const auto decoded  = DataProc::DecodeResponse(input, *response);

        if (decoded.consumed > input.size())
        {
            std::abort();
        }

        if (decoded.ok())
        {
            std::vector<uint8_t> reencoded;
            if (!DataProc::EncodeResponse(*response, reencoded).ok())
            {
                std::abort();
            }
        }
    }

    return 0;
}

#ifdef TYKE_FUZZ_STANDALONE
// 不链接 libFuzzer 时的冒烟入口：跑内置种子，或用参数指定一个文件。
// （libFuzzer 自带 main，因此这个入口默认不编译。）
int main(int argc, char **argv)
{
    if (argc > 1)
    {
        std::FILE *f = std::fopen(argv[1], "rb");
        if (!f)
        {
            return 2;
        }
        std::vector<uint8_t> buffer;
        uint8_t chunk[4096];
        size_t n = 0;
        while ((n = std::fread(chunk, 1, sizeof(chunk), f)) > 0)
        {
            buffer.insert(buffer.end(), chunk, chunk + n);
        }
        std::fclose(f);
        return LLVMFuzzerTestOneInput(buffer.data(), buffer.size());
    }

    const auto request_seed  = SeedRequest();
    const auto response_seed = SeedResponse();
    (void) LLVMFuzzerTestOneInput(request_seed.data(), request_seed.size());
    (void) LLVMFuzzerTestOneInput(response_seed.data(), response_seed.size());
    std::printf("fuzz_decode: seed smoke ok (%zu + %zu bytes)\n", request_seed.size(), response_seed.size());
    return 0;
}
#endif
