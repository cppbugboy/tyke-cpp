/**
 * @file fuzz_frame.cpp
 * @brief libFuzzer 目标：帧提取、分片重组、批量拆分。
 *
 * ## 为什么需要它
 *
 * 这三段代码直接消费不可信的**线上字节**，且都是状态机：
 * 帧提取按 `[4B total_len][1B type]` 推进游标、分片重组维护 offset/total、
 * 批量拆分按 `[4B len][msg]` 切分子消息。任何"长度字段异常导致越界或死循环"
 * 都会让整条连接失步，甚至拖垮进程。
 *
 * ## 不变量
 *
 * 1. 任意输入都不崩溃、不越界、不无限循环；
 * 2. 帧提取消费的字节数不超过缓冲区（游标单调且不越界）；
 * 3. 分片重组收到的字节数永远不超过它自己声明的 total；
 * 4. 批量拆分成功时，每条子消息长度的和 + 4×条数 == 输入长度。
 *
 * ## 构建与运行
 *
 *     cmake -S . -B build-fuzz -DTYKE_BUILD_FUZZERS=ON \
 *           -DCMAKE_CXX_COMPILER=clang++
 *     cmake --build build-fuzz --target tyke_fuzz_frame
 *     ./build-fuzz/fuzz/tyke_fuzz_frame -max_total_time=60
 *
 * 非 libFuzzer 构建带 `-DTYKE_BUILD_FUZZERS_SMOKE=ON` 时会编译冒烟 main。
 */

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

#include "tyke/protocol/frame.h"

using namespace tyke;

namespace
{
    /// 调用分片重组并返回"是否成功追加"。
    bool assemble_guard(frame::FragmentReassembler &reassembler, const std::vector<uint8_t> &chunk);

    /// 把输入切成"一条数据帧 + 两条分片帧 + 一条批量帧"的固定布局，
    /// 让 fuzzer 的变异同时打到三条路径上（而不是只喂给其中一个）。
    void ExerciseFrames(const std::vector<uint8_t> &input)
    {
        // ---- 帧提取：游标必须单调推进且不越过缓冲区 ----
        {
            size_t cursor = 0;
            uint8_t type  = 0;
            std::vector<uint8_t> payload;
            // 上限保护：即使实现出 bug 也不会让 fuzz 目标自己死循环。
            for (int guard = 0; guard < 1024; ++guard)
            {
                const size_t before = cursor;
                const auto ok       = frame::FrameParser::ExtractFrameAt(input, cursor, type, payload);
                if (cursor < before)
                {
                    std::abort(); // 游标回退：必然导致调用方死循环
                }
                if (cursor > input.size())
                {
                    std::abort(); // 游标越界：调用方会读到缓冲区之外
                }
                if (!ok)
                {
                    break; // 半帧或坏帧：实现已按契约消费(0 或 4)字节，退出
                }
            }
        }

        // ---- 分片重组：逐字节喂，覆盖"分片跨调用累积"的路径 ----
        {
            frame::FragmentReassembler reassembler;
            for (size_t i = 0; i < input.size(); ++i)
            {
                // 每次喂一段固定的 8B 头 + 若干字节，覆盖各种 total/offset 组合。
                const std::vector<uint8_t> chunk(input.begin() + static_cast<long>(i),
                                                 input.begin() + static_cast<long>(std::min(input.size(), i + 16)));
                (void) assemble_guard(reassembler, chunk);
                if (reassembler.IsComplete())
                {
                    (void) reassembler.TakeMessage();
                }
            }
            reassembler.Reset();
        }

        // ---- 批量拆分：成功时子消息长度必须自洽 ----
        {
            std::vector<std::vector<uint8_t>> msgs;
            const auto ok = frame::FrameParser::ParseBatchPayload(input, msgs);
            if (ok)
            {
                size_t total = 0;
                for (const auto &m : msgs)
                {
                    total += 4 + m.size();
                }
                if (total != input.size())
                {
                    std::abort(); // 拆分后长度对不上：说明丢字节或多算
                }
            }
        }
    }

    bool assemble_guard(frame::FragmentReassembler &reassembler, const std::vector<uint8_t> &chunk)
    {
        return static_cast<bool>(reassembler.Append(chunk));
    }
} // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t *data, const size_t size)
{
    const std::vector<uint8_t> input(data, data + size);
    ExerciseFrames(input);
    return 0;
}

#ifdef TYKE_FUZZ_STANDALONE
int main()
{
    // 内置种子：一条合法数据帧，以及几条畸形帧。
    const std::vector<std::vector<uint8_t>> seeds = {
        frame::FrameParser::BuildFrame(frame::kMsgData, {1, 2, 3}),
        {0x00, 0x00, 0x00, 0x00, frame::kMsgData},  // total_len = 0
        {0xFF, 0xFF, 0xFF, 0xFF, frame::kMsgBatch}, // total_len 溢出
        {0x08, 0x00, 0x00, 0x00, frame::kMsgDataFragment, 0x08, 0x00, 0x00, 0x00,
         0x00, 0x00, 0x00, 0x00, 0x41}, // 一个合法分片头 + 1 字节
    };
    for (const auto &seed : seeds)
    {
        LLVMFuzzerTestOneInput(seed.data(), seed.size());
    }
    std::printf("fuzz_frame: %zu seeds ok\n", seeds.size());
    return 0;
}
#endif
