/**
 * @file main.cpp
 * @brief 批量帧（kMsgBatch）服务端。
 *
 * ============================================================================
 * 这个示例想说明什么
 * ============================================================================
 * 批量帧对**服务端是透明的**：ipc 层收到一整帧后，会按 `[4B len][msg]`
 * 拆成多条消息，再逐条调用数据回调。所以本服务端与 echo_server 几乎一样，
 * 唯一区别是日志里多打一个"子消息序号"，方便核对条数与顺序。
 *
 * 想验证"帧是原子的"：客户端发 8 条，这里就应该看到连续 8 条回调；
 * 中途不会出现其他连接的子消息穿插（不同连接之间仍然并行）。
 *
 * ============================================================================
 * 运行方式
 * ============================================================================
 *   终端 A： tyke_batch_server -addr tyke_demo_batch
 *   终端 B： tyke_batch_client -addr tyke_demo_batch -count 8
 */

#include <atomic>
#include <cstdio>
#include <optional>
#include <string>
#include <vector>

#include "tyke/ipc/ipc_def.h"
#include "tyke/ipc/ipc_server.h"
#include "args.h"

using namespace tyke;

int main(int const argc, char **argv)
{
    const tyke_example::Args args(argc, argv);
    const std::string addr = args.Get("-addr", "tyke_demo_batch");

    IpcServer server;
    std::atomic<int64_t> message_count{0};

    // ipc 层已经把批量帧拆好，这里收到的每次 data 都是一条完整逻辑消息。
    const auto started = server.Start(
        addr,
        [&message_count](const ClientId id, const std::vector<uint8_t> &data,
                         const ServerSendDataCallback &send) -> ConsumeResult {
            const int64_t n = message_count.fetch_add(1) + 1;
            std::printf("[batch_server] sub-message #%lld from id=%llu size=%zu\n", static_cast<long long>(n),
                        static_cast<unsigned long long>(id), data.size());
            if (send)
            {
                (void) send(id, data);
            }
            return ConsumeResult::Consumed(static_cast<uint32_t>(data.size()));
        });
    if (!started.has_value())
    {
        std::fprintf(stderr, "start failed: %s\n", started.error().message().c_str());
        return 1;
    }

    std::printf("[batch_server] listening on \"%s\"\n", addr.c_str());
    std::fflush(stdout);

    tyke_example::InstallStopHandler();
    tyke_example::WaitForStop();

    server.Stop();
    std::printf("[batch_server] stopped, total sub-messages=%lld\n",
                static_cast<long long>(message_count.load()));
    return 0;
}
