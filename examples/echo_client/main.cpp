/**
 * @file main.cpp
 * @brief echo_server 的配对客户端：同一条连接收发的三种用法。
 *
 * ============================================================================
 * 这个示例想说明什么
 * ============================================================================
 * `ipc` 层客户端只有三个原语：
 *   Connect(name, timeout)  建立连接
 *   Write(bytes, timeout)   发一段字节（超过 64 KiB 自动分片）
 *   ReadLoop(cb, timeout)   读，直到回调返回 true 或出错/超时
 *
 * 三种用法：
 *   long   一条连接连续收发 N 条 —— 最接近真实的长连接 RPC
 *   short  每条消息独占一条连接  —— 请求少、偶尔用一次时更简单
 *   large  覆盖分片边界（<64KB / =64KB / >64KB / 1MB）——验证自动分片与重组
 *
 * 传输由服务端决定（Windows 默认 AF_UNIX + IOCP，不支持时回退命名管道）；
 * 客户端可以传 `-transport afunix|pipe` 强制与服务端一致的那一种，启动时
 * 会打印实际使用的传输。
 *
 * ============================================================================
 * 运行方式
 * ============================================================================
 *   终端 A： tyke_echo_server -addr tyke_demo_echo
 *   终端 B： tyke_echo_client -addr tyke_demo_echo -mode long -count 20
 *
 *   # 与服务端一致地强制命名管道
 *   终端 B： tyke_echo_client -addr tyke_demo_echo -transport pipe
 */

#include <cstdio>
#include <string>
#include <vector>

#include "tyke/ipc/ipc_client.h"
#include "tyke/ipc/ipc_def.h"
#include "args.h"
#include "transport.h"

using namespace tyke;

namespace
{
    /// 在一条连接上做一次"发一条、收一条"。
    ///
    /// ReadLoop 的回调返回 true 表示"读到想要的就停"；回调收到的参数是该次
    /// 读到的**完整逻辑消息**（分片已重组、批量已拆分）。
    bool RoundTrip(IpcConnection &conn, const std::vector<uint8_t> &payload, std::vector<uint8_t> &received)
    {
        if (const auto written = conn.Write(payload.data(), payload.size(), 5000); !written)
        {
            std::printf("[echo_client] write failed: %s\n", written.error().message().c_str());
            return false;
        }

        received.clear();
        const auto result = conn.ReadLoop(
            [&received](const std::vector<uint8_t> &data) -> bool {
                received = data;
                return true; // 拿到一条就结束本次 ReadLoop
            },
            5000);
        if (result.status() != ReadLoopStatus::kStoppedByCallback)
        {
            // 用 status() 区分结束原因，不要用错误串做匹配。
            std::printf("[echo_client] read failed: %s (%s)\n", result.StatusName(), result.error().c_str());
            return false;
        }
        return true;
    }

    /// 生成 size 字节可校验内容（第 i 字节 = i % 251 + 1，永不为 0）。
    std::vector<uint8_t> MakePayload(const size_t size)
    {
        std::vector<uint8_t> out(size);
        for (size_t i = 0; i < size; ++i)
        {
            out[i] = static_cast<uint8_t>(i % 251 + 1);
        }
        return out;
    }

    // ========================================================================
    // long：一条连接连续收发
    // ========================================================================
    int RunLong(const std::string &addr, const int count)
    {
        std::printf("[long] one connection, %d messages\n", count);

        IpcConnection conn;
        if (const auto connected = conn.Connect(addr, 5000); !connected)
        {
            std::printf("[long] connect failed: %s\n", connected.error().message().c_str());
            return 1;
        }

        int passed = 0;
        for (int i = 0; i < count; ++i)
        {
            const std::string text = "long-" + std::to_string(i);
            const std::vector<uint8_t> payload(text.begin(), text.end());
            std::vector<uint8_t> received;
            if (RoundTrip(conn, payload, received) && received == payload)
            {
                ++passed;
            }
        }
        std::printf("[long] verified %d/%d\n", passed, count);
        return passed == count ? 0 : 1;
    }

    // ========================================================================
    // short：每条消息独占连接
    // ========================================================================
    int RunShort(const std::string &addr, const int count)
    {
        std::printf("[short] one connection per message, %d messages\n", count);
        int passed = 0;
        for (int i = 0; i < count; ++i)
        {
            IpcConnection conn;
            if (const auto connected = conn.Connect(addr, 5000); !connected)
            {
                continue;
            }
            const std::string text = "short-" + std::to_string(i);
            const std::vector<uint8_t> payload(text.begin(), text.end());
            std::vector<uint8_t> received;
            if (RoundTrip(conn, payload, received) && received == payload)
            {
                ++passed;
            }
            conn.Close();
        }
        std::printf("[short] verified %d/%d\n", passed, count);
        return passed == count ? 0 : 1;
    }

    // ========================================================================
    // large：覆盖分片边界
    // ========================================================================
    //
    // 协议规定单帧载荷上限 1 MiB、分片块 64 KiB。这里特意选了边界值：
    //   64K-1 / 64K / 64K+1 走不同的分片路径，1 MiB 是上限本身。
    int RunLarge(const std::string &addr)
    {
        const std::vector<size_t> sizes = {1, 1024, 64 * 1024 - 1, 64 * 1024,
                                           64 * 1024 + 1, 256 * 1024, 1024 * 1024};

        IpcConnection conn;
        if (const auto connected = conn.Connect(addr, 10000); !connected)
        {
            std::printf("[large] connect failed: %s\n", connected.error().message().c_str());
            return 1;
        }

        int passed = 0;
        for (const auto size : sizes)
        {
            const std::vector<uint8_t> payload = MakePayload(size);
            std::vector<uint8_t> received;
            if (RoundTrip(conn, payload, received) && received == payload)
            {
                ++passed;
                std::printf("[large] size=%zu ok\n", size);
            }
            else
            {
                std::printf("[large] size=%zu mismatch (%zu bytes back)\n", size, received.size());
            }
        }
        std::printf("[large] verified %d/%zu\n", passed, sizes.size());
        return passed == static_cast<int>(sizes.size()) ? 0 : 1;
    }
} // namespace

int main(int const argc, char **argv)
{
    const tyke_example::Args args(argc, argv);
    const std::string addr = args.Get("-addr", "tyke_demo_echo");
    const std::string mode = args.Get("-mode", "long");
    const int count        = args.GetInt("-count", 20);

    // 必须在创建任何 IpcConnection 之前选择传输：探测结果在进程内缓存。
    const std::string transport = tyke_example::SelectTransport(args.Get("-transport", "auto"));
    std::printf("[echo_client] transport=%s\n", transport.c_str());
    std::fflush(stdout);

    if (mode == "long")
    {
        return RunLong(addr, count);
    }
    if (mode == "short")
    {
        return RunShort(addr, count);
    }
    if (mode == "large")
    {
        return RunLarge(addr);
    }

    std::fprintf(stderr, "unknown mode: %s (expected long|short|large)\n", mode.c_str());
    return 2;
}
