/**
 * @file main.cpp
 * @brief ipc 层最小回显服务端（不经过 Framework）。
 *
 * ============================================================================
 * 这个示例想说明什么
 * ============================================================================
 * 如果不需要路由/编解码/异步响应这些"高层能力"，可以只用 `ipc` 层：
 * 它只认字节，收到一段就回调一次，适合做自定义协议的基座。
 *
 * 演示点：
 *   1. `IpcServer` 的 Start/Stop 与 `ServerOptions`（连接数、背压上限）。
 *   2. 三个回调：连接建立 / 连接断开 / 对端身份（pid/uid/gid）。
 *   3. 数据回调如何在同一条连接上"原样回发"（`ServerSendDataCallback`）。
 *   4. 传输选择：Windows 默认 AF_UNIX + IOCP，`-transport pipe` 强制
 *      命名管道 + IOCP；启动时打印实际使用的传输。
 *   5. I/O worker 按需扩容：`-io-threshold` / `-io-max` 控制
 *      `GetIoWorkerCount()` 随连接数增长，连接回调里会打印当前 worker 数。
 *   6. Ctrl+C 后按正常顺序 Stop。
 *
 * ============================================================================
 * 运行方式
 * ============================================================================
 *   终端 A： tyke_echo_server -addr tyke_demo_echo
 *   终端 B： tyke_echo_client -addr tyke_demo_echo -mode long
 *
 *   # 观察 worker 扩容（阈值 2、上限 4）：并发连上几条连接后 worker 数增长
 *   终端 A： tyke_echo_server -addr tyke_demo_echo -io-threshold 2 -io-max 4
 *   终端 B： tyke_echo_client -addr tyke_demo_echo -mode long -count 20
 *
 *   # 强制命名管道（用于对比回退路径）
 *   终端 A： tyke_echo_server -addr tyke_demo_echo -transport pipe
 *
 * 注意：`ipc` 层不做编解码，发送/接收的都是**原始字节**。要让 tyke 与对端
 * 解释这些字节（msg_uuid、路由、状态码），请改用 Framework（见 server 示例）。
 */

#include <atomic>
#include <cstdio>
#include <optional>
#include <string>
#include <vector>

#include "tyke/ipc/ipc_def.h"
#include "tyke/ipc/ipc_server.h"
#include "args.h"
#include "transport.h"

using namespace tyke;

int main(int const argc, char **argv)
{
    const tyke_example::Args args(argc, argv);
    const std::string addr = args.Get("-addr", "tyke_demo_echo");
    const int max_conn     = args.GetInt("-max-conn", 64);
    const int io_threshold = args.GetInt("-io-threshold", 16);
    const int io_max       = args.GetInt("-io-max", 0);

    // 传输选择必须在创建任何 IpcServer 之前完成：探测结果在进程内缓存。
    const std::string transport = tyke_example::SelectTransport(args.Get("-transport", "auto"));

    // ========================================================================
    // 服务端参数
    // ========================================================================
    IpcServer server;
    ServerOptions options;
    options.max_connections = max_conn == 0 ? 0 : static_cast<size_t>(max_conn);
    // I/O worker 按需扩容：worker 数 = ceil(已建立连接数 / 阈值)，
    // 夹到 [1, 上限]；0 表示"CPU 核数"。阈值是"每个 worker 承载多少条连接"，
    // 不是连接上限。
    options.io_worker_threshold   = io_threshold > 0 ? static_cast<uint32_t>(io_threshold) : 0;
    options.io_worker_max_workers = io_max > 0 ? static_cast<uint32_t>(io_max) : 0;
    // 其余字段保持默认：每连接待派发 4096 条 / 64MB、待写 4MB、读块 64KB。
    // 0 表示"不限制"——示例里千万不要把整份 ServerOptions 写成 0，
    // 那会关闭全部背压保护。
    server.SetOptions(options);

    // ========================================================================
    // 生命周期回调（都可选）
    // ========================================================================
    std::atomic<int64_t> message_count{0};

    server.SetConnectedCallback(
        [&server](const ClientId id) {
            std::printf("[echo_server] connected id=%llu (workers=%u, clients=%zu)\n",
                        static_cast<unsigned long long>(id), server.GetIoWorkerCount(),
                        server.GetConnectedClientCount());
        });

    server.SetDisconnectedCallback(
        [](const ClientId id) {
            // 连接销毁后触发（含服务端自身 Stop 关闭存量连接）。
            std::printf("[echo_server] disconnected id=%llu\n", static_cast<unsigned long long>(id));
        });

    server.SetCredentialsCallback(
        [](const ClientId id, const PeerCredentials &creds) {
            // Linux: SO_PEERCRED；Windows AF_UNIX: SIO_AF_UNIX_GETPEERPID；
            // Windows 命名管道: GetNamedPipeClientProcessId。
            // tyke 不做认证，是否据此放行由业务决定。
            std::printf("[echo_server] credentials id=%llu pid=%u uid=%u gid=%u\n",
                        static_cast<unsigned long long>(id), creds.pid, creds.uid, creds.gid);
        });

    // ========================================================================
    // 数据回调：收到一段字节 → 原样发回
    // ========================================================================
    //
    // 返回值是 ConsumeResult（显式三态）：
    //   - Consumed(n)：已消费 n 字节（n < 长度时保留剩余）；
    //   - Discard：整段丢弃；
    //   - Incomplete：数据不完整，等下一批字节再拼。
    // 这里 ipc 层拿到的是**已经完整的一条逻辑消息**，所以直接全消费。
    const auto started = server.Start(
        addr,
        [&message_count](const ClientId id, const std::vector<uint8_t> &data,
                         const ServerSendDataCallback &send) -> ConsumeResult {
            const int64_t n = message_count.fetch_add(1) + 1;
            std::printf("[echo_server] #%lld from id=%llu size=%zu\n", static_cast<long long>(n),
                        static_cast<unsigned long long>(id), data.size());
            if (send)
            {
                // send 失败通常意味着对端已断开，示例里忽略即可。
                (void) send(id, data);
            }
            return ConsumeResult::Consumed(static_cast<uint32_t>(data.size()));
        });
    if (!started.has_value())
    {
        std::fprintf(stderr, "start failed: %s\n", started.error().message().c_str());
        return 1;
    }

    std::printf("[echo_server] listening on \"%s\" (max_conn=%d)\n", addr.c_str(), max_conn);
    std::printf("[echo_server] transport=%s workers=%u threshold=%d max=%d\n",
                transport.c_str(), server.GetIoWorkerCount(), io_threshold, io_max);
    std::printf("[echo_server] -transport auto|afunix|pipe 可切换传输；"
                "worker 数随连接数按阈值增长\n");
    std::fflush(stdout);

    tyke_example::InstallStopHandler();
    tyke_example::WaitForStop();

    // Stop 会关闭监听并断开所有存量连接（每个连接都会触发一次断开回调）。
    server.Stop();
    std::printf("[echo_server] stopped, served %lld messages\n",
                static_cast<long long>(message_count.load()));
    return 0;
}
