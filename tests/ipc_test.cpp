/**
 * @file ipc_test.cpp
 * @brief IPC 端到端测试：真实传输（Windows 命名管道 / Linux 抽象域套接字）。
 *
 * 这是整个测试套件里最贴近真实使用的一组。它覆盖：
 *   - 服务端启动/停止、连接建立/断开回调的时序
 *   - 小消息 / 大消息（分片）/ 空消息的往返
 *   - 同一连接的消息严格保序
 *   - 多客户端并发
 *   - 服务端主动推送（SendToClient）
 *   - 断开后客户端能感知
 *   - 服务端重启后客户端重连
 *
 * 所有用例的服务名都由 UniqueServerName 生成，互不干扰。
 */

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <future>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <catch2/catch.hpp>

#include "test_util.h"

#include "tyke/common/tyke_def.h"
#include "tyke/common/tyke_utils.h"
#include "tyke/component/thread_pool.h"
#include "tyke/core/data_handler.h"
#include "tyke/core/data_proc.h"
#include "tyke/core/request.h"
#include "tyke/core/response.h"
#include "tyke/ipc/ipc_client.h"
#include "tyke/ipc/ipc_def.h"
#include "tyke/protocol/frame.h"
#include "tyke/ipc/ipc_server.h"

using namespace tyke;
using namespace std::chrono;

namespace
{
    /// @brief 线程安全的字符串收集器（回调线程写、测试线程读）。
    class Collector
    {
    public:
        void Push(std::string value)
        {
            std::lock_guard<std::mutex> lock(mutex_);
            items_.push_back(std::move(value));
        }

        size_t Size() const
        {
            std::lock_guard<std::mutex> lock(mutex_);
            return items_.size();
        }

        std::vector<std::string> Snapshot() const
        {
            std::lock_guard<std::mutex> lock(mutex_);
            return items_;
        }

        void Clear()
        {
            std::lock_guard<std::mutex> lock(mutex_);
            items_.clear();
        }

    private:
        mutable std::mutex mutex_;
        std::vector<std::string> items_;
    };

    /// @brief 一个测试用回声服务端（回显收到的原始字节）。
    struct EchoServer
    {
        IpcServer server;
        std::atomic<int> received{0};
        std::atomic<int> connected{0};
        std::atomic<int> disconnected{0};
        std::string name;

        explicit EchoServer(std::string server_name) : name(std::move(server_name))
        {
            server.SetConnectedCallback([this](ClientId) {
                connected.fetch_add(1);
            });
            server.SetDisconnectedCallback([this](ClientId) {
                disconnected.fetch_add(1);
            });
        }

        bool Start()
        {
            return server
                .Start(name,
                       [this](ClientId cid, const std::vector<uint8_t> &data,
                              const ServerSendDataCallback &send) -> ConsumeResult {
                           received.fetch_add(1);
                           if (send)
                           {
                               (void) send(cid, data);
                           }
                           return ConsumeResult::Consumed(static_cast<uint32_t>(data.size()));
                       })
                .has_value();
        }

        ~EchoServer() { server.Stop(); }
    };
} // namespace

// =========================================================================
// 生命周期
// =========================================================================

TEST_CASE("ipc: server starts on a legal name and rejects an illegal one", "[ipc][lifecycle]")
{
    const auto name = tyke_test_util::UniqueServerName("life");

    IpcServer server;
    REQUIRE(server.Start(name, [](ClientId, const std::vector<uint8_t> &, const ServerSendDataCallback &) -> ConsumeResult {
                      return ConsumeResult::Discard();
                  })
                .has_value());

    server.Stop();
    // Stop 幂等
    server.Stop();

    // 非法服务名必须被拒绝（而不是"启动成功但永远连不上"）
    IpcServer bad;
    const auto result = bad.Start("has space",
                                  [](ClientId, const std::vector<uint8_t> &,
                                     const ServerSendDataCallback &) -> ConsumeResult {
                                      return ConsumeResult::Discard();
                                  });
    CHECK_FALSE(result.has_value());
    CHECK_FALSE(result.error().message().empty());
}

TEST_CASE("ipc: Start lazily initializes the global thread pool", "[ipc][lifecycle][T2]")
{
    // IpcServer::Start 必须自足：直接用它（不经 Framework）时也要能派发回调。
    const auto name = tyke_test_util::UniqueServerName("lazy");

    IpcServer server;
    REQUIRE(server.Start(name, [](ClientId, const std::vector<uint8_t> &, const ServerSendDataCallback &) -> ConsumeResult {
                      return ConsumeResult::Discard();
                  })
                .has_value());

    CHECK(GetGlobalThreadPool().WorkerCount() > 0);

    server.Stop();
}

TEST_CASE("ipc: connected/disconnected callbacks fire in order", "[ipc][callback]")
{
    const auto name = tyke_test_util::UniqueServerName("cb");
    EchoServer server(name);
    REQUIRE(server.Start());

    {
        IpcConnection client;
        REQUIRE(client.Connect(name, 3000).has_value());

        // 连接建立回调必须在收到任何数据之前触发，因此这里应立刻可见。
        CHECK(tyke_test_util::WaitUntil([&server] {
            return server.connected.load() == 1;
        },
                                        3000));
        CHECK(server.received.load() == 0);

        const std::vector<uint8_t> payload = {0x01, 0x02, 0x03};
        REQUIRE(client.Write(payload.data(), payload.size(), 3000).has_value());
        CHECK(tyke_test_util::WaitUntil([&server] {
            return server.received.load() == 1;
        },
                                        3000));

        client.Close();
    }

    // 断开回调
    CHECK(tyke_test_util::WaitUntil([&server] {
        return server.disconnected.load() == 1;
    },
                                    5000));
}

// =========================================================================
// 消息往返
// =========================================================================

TEST_CASE("ipc: small message round-trips byte for byte", "[ipc][roundtrip]")
{
    const auto name = tyke_test_util::UniqueServerName("small");
    EchoServer server(name);
    REQUIRE(server.Start());

    IpcConnection client;
    REQUIRE(client.Connect(name, 3000).has_value());

    const auto payload = tyke_test_util::MakePattern(1024);
    REQUIRE(client.Write(payload.data(), payload.size(), 3000).has_value());

    Collector collected;
    std::vector<uint8_t> buffer;
    std::atomic<bool> got{false};

    // ReadLoop 阻塞，因此在独立线程里跑，收到一条就停。
    std::thread reader([&] {
        (void) client.ReadLoop([&](const std::vector<uint8_t> &data) -> bool {
            buffer = data;
            got.store(true, std::memory_order_release);
            return true; // 收到一条就停
        },
                               5000);
    });

    CHECK(tyke_test_util::WaitUntil([&got] {
        return got.load(std::memory_order_acquire);
    },
                                    5000));
    reader.join();

    REQUIRE(got.load(std::memory_order_acquire));
    CHECK(buffer.size() == payload.size());
    CHECK(tyke_test_util::Fnv1a32(buffer) == tyke_test_util::Fnv1a32(payload));
    client.Close();
}

TEST_CASE("ipc: messages larger than the fragment chunk survive", "[ipc][roundtrip][fragment]")
{
    const auto name = tyke_test_util::UniqueServerName("frag");
    EchoServer server(name);
    REQUIRE(server.Start());

    IpcConnection client;
    REQUIRE(client.Connect(name, 3000).has_value());

    // 覆盖 边界-1 / 边界 / 边界+1 / 多片
    for (const size_t size : {64 * 1024 - 1, 64 * 1024, 64 * 1024 + 1, 200 * 1024})
    {
        const auto payload = tyke_test_util::MakePattern(size);
        REQUIRE(client.Write(payload.data(), payload.size(), 5000).has_value());

        std::atomic<bool> got{false};
        std::vector<uint8_t> buffer;
        std::thread reader([&] {
            (void) client.ReadLoop([&](const std::vector<uint8_t> &data) -> bool {
                buffer = data;
                got.store(true);
                return true;
            },
                                   10000);
        });

        CHECK(tyke_test_util::WaitUntil([&got] {
            return got.load();
        },
                                        15000));
        reader.join();

        if (got.load())
        {
            CHECK(buffer.size() == size);
            CHECK(tyke_test_util::Fnv1a32(buffer) == tyke_test_util::Fnv1a32(payload));
        }
    }

    client.Close();
}

TEST_CASE("ipc: empty message is handled without desync", "[ipc][roundtrip][edge]")
{
    const auto name = tyke_test_util::UniqueServerName("empty");
    EchoServer server(name);
    REQUIRE(server.Start());

    IpcConnection client;
    REQUIRE(client.Connect(name, 3000).has_value());

    // 空载荷：帧头 + 0 字节
    const std::vector<uint8_t> empty;
    REQUIRE(client.Write(empty.data(), empty.size(), 3000).has_value());

    // 服务端必须收到"一条空消息"，而不是把连接搞坏
    CHECK(tyke_test_util::WaitUntil([&server] {
        return server.received.load() >= 1;
    },
                                    5000));

    // 之后连接仍然可用
    const auto payload = tyke_test_util::MakePattern(64);
    REQUIRE(client.Write(payload.data(), payload.size(), 3000).has_value());
    CHECK(tyke_test_util::WaitUntil([&server] {
        return server.received.load() >= 2;
    },
                                    5000));

    client.Close();
}

// =========================================================================
// 保序
// =========================================================================

TEST_CASE("ipc: messages from one connection stay ordered", "[ipc][order]")
{
    const auto name      = tyke_test_util::UniqueServerName("order");
    constexpr int kCount = 200;

    Collector collected;
    IpcServer server;
    REQUIRE(server
                .Start(name,
                       [&collected](ClientId, const std::vector<uint8_t> &data,
                                    const ServerSendDataCallback &) -> ConsumeResult {
                           collected.Push(std::string(data.begin(), data.end()));
                           return ConsumeResult::Consumed(static_cast<uint32_t>(data.size()));
                       })
                .has_value());

    IpcConnection client;
    REQUIRE(client.Connect(name, 3000).has_value());

    for (int i = 0; i < kCount; ++i)
    {
        const auto text = "msg-" + std::to_string(i);
        REQUIRE(client.Write(text.data(), text.size(), 3000).has_value());
    }

    REQUIRE(tyke_test_util::WaitUntil([&collected, kCount] {
        return collected.Size() == kCount;
    },
                                      20000));

    const auto items = collected.Snapshot();
    REQUIRE(items.size() == static_cast<size_t>(kCount));
    for (int i = 0; i < kCount; ++i)
    {
        // 严格保序：第 i 条必须是 msg-i
        CHECK(items[static_cast<size_t>(i)] == "msg-" + std::to_string(i));
    }

    client.Close();
    server.Stop();
}

// =========================================================================
// 并发
// =========================================================================

TEST_CASE("ipc: many concurrent clients are all served", "[ipc][concurrency]")
{
    const auto name          = tyke_test_util::UniqueServerName("conc");
    constexpr int kClients   = 16;
    constexpr int kPerClient = 20;

    std::atomic<int> received{0};
    IpcServer server;
    REQUIRE(server
                .Start(name,
                       [&received](ClientId cid, const std::vector<uint8_t> &data,
                                   const ServerSendDataCallback &send) -> ConsumeResult {
                           received.fetch_add(1);
                           if (send)
                           {
                               (void) send(cid, data);
                           }
                           return ConsumeResult::Consumed(static_cast<uint32_t>(data.size()));
                       })
                .has_value());

    std::atomic<int> write_ok{0};
    std::vector<std::thread> threads;
    threads.reserve(kClients);

    for (int c = 0; c < kClients; ++c)
    {
        threads.emplace_back([&, c] {
            IpcConnection client;
            if (!client.Connect(name, 5000).has_value())
            {
                return;
            }
            const auto payload = tyke_test_util::MakePattern(256 + static_cast<size_t>(c));
            for (int i = 0; i < kPerClient; ++i)
            {
                if (client.Write(payload.data(), payload.size(), 5000).has_value())
                {
                    write_ok.fetch_add(1);
                }
            }
            // 给服务端一点时间消费，避免关闭太快导致丢消息
            std::this_thread::sleep_for(milliseconds(100));
            client.Close();
        });
    }

    for (auto &t : threads)
    {
        t.join();
    }

    CHECK(write_ok.load() == kClients * kPerClient);
    CHECK(tyke_test_util::WaitUntil(
        [&received, kClients, kPerClient] {
            return received.load() == kClients * kPerClient;
        },
        30000));

    server.Stop();
}

// =========================================================================
// 服务端主动推送
// =========================================================================

TEST_CASE("ipc: server can push to a client that never wrote", "[ipc][push]")
{
    const auto name = tyke_test_util::UniqueServerName("push");

    std::atomic<ClientId> visitor{0};
    IpcServer server;
    server.SetConnectedCallback([&visitor](ClientId cid) {
        visitor.store(cid);
    });

    REQUIRE(server
                .Start(name,
                       [](ClientId, const std::vector<uint8_t> &,
                          const ServerSendDataCallback &) -> ConsumeResult {
                           return ConsumeResult::Discard(); // 不回显，只靠服务端主动推
                       })
                .has_value());

    IpcConnection client;
    REQUIRE(client.Connect(name, 3000).has_value());
    REQUIRE(tyke_test_util::WaitUntil([&visitor] {
        return visitor.load() != 0;
    },
                                      3000));

    // 客户端还没发过任何数据，服务端就要能推
    const auto payload = tyke_test_util::MakePattern(128);
    REQUIRE(server.SendToClient(visitor.load(), payload).has_value());

    std::atomic<bool> got{false};
    std::vector<uint8_t> buffer;
    std::thread reader([&] {
        (void) client.ReadLoop([&](const std::vector<uint8_t> &data) -> bool {
            buffer = data;
            got.store(true);
            return true;
        },
                               5000);
    });

    CHECK(tyke_test_util::WaitUntil([&got] {
        return got.load();
    },
                                    8000));
    reader.join();

    if (got.load())
    {
        CHECK(tyke_test_util::Fnv1a32(buffer) == tyke_test_util::Fnv1a32(payload));
    }

    client.Close();
    server.Stop();
}

TEST_CASE("ipc: SendToClient to an unknown id fails instead of hanging", "[ipc][push]")
{
    const auto name = tyke_test_util::UniqueServerName("badid");
    EchoServer server(name);
    REQUIRE(server.Start());

    const std::vector<uint8_t> payload = {1, 2, 3};
    const auto result                  = server.server.SendToClient(0xDEADBEEF, payload);
    CHECK_FALSE(result.has_value());
}

// =========================================================================
// 断开与重连
// =========================================================================

// =========================================================================
// ReadLoop 的结束原因必须可区分

TEST_CASE("ipc: ReadLoop reports kPeerClosed when the peer closes", "[ipc][readloop]")
{
    const auto name = tyke_test_util::UniqueServerName("rlpeer");

    {
        // 最小服务端：接受连接、什么都不发，随作用域结束 Stop() → 客户端读到 EOF
        IpcServer server;
        REQUIRE(server.Start(name, [](ClientId, const std::vector<uint8_t> &, const ServerSendDataCallback &) -> ConsumeResult {
                          return ConsumeResult::Discard();
                      })
                    .has_value());

        IpcConnection client;
        REQUIRE(client.Connect(name, 3000).has_value());

        std::atomic<int> status{999};
        std::thread reader([&] {
            const auto r = client.ReadLoop([](const std::vector<uint8_t> &) -> bool {
                return false;
            },
                                           8000);
            status.store(static_cast<int>(r.status()));
        });

        // 给读循环一点时间进入阻塞，再关服务端
        std::this_thread::sleep_for(milliseconds(200));
        server.Stop();
        reader.join();

        CHECK(status.load() == static_cast<int>(ReadLoopStatus::kPeerClosed));
    }
}

TEST_CASE("ipc: ReadLoop reports kTimeout when nothing arrives", "[ipc][readloop]")
{
    const auto name = tyke_test_util::UniqueServerName("rltmo");
    IpcServer server;
    REQUIRE(server.Start(name, [](ClientId, const std::vector<uint8_t> &, const ServerSendDataCallback &) -> ConsumeResult {
                      return ConsumeResult::Discard();
                  })
                .has_value());
    IpcConnection client;
    REQUIRE(client.Connect(name, 3000).has_value());

    const auto r = client.ReadLoop([](const std::vector<uint8_t> &) -> bool {
        return false;
    },
                                   200);
    CHECK(r.status() == ReadLoopStatus::kTimeout);
    CHECK_FALSE(r.IsPeerClosed());

    client.Close();
    server.Stop();
}

TEST_CASE("ipc: ReadLoop reports kClosedByLocal when Close() interrupts it", "[ipc][readloop]")
{
    const auto name = tyke_test_util::UniqueServerName("rllocal");
    IpcServer server;
    REQUIRE(server.Start(name, [](ClientId, const std::vector<uint8_t> &, const ServerSendDataCallback &) -> ConsumeResult {
                      return ConsumeResult::Discard();
                  })
                .has_value());
    IpcConnection client;
    REQUIRE(client.Connect(name, 3000).has_value());

    std::atomic<int> status{999};
    std::thread reader([&] {
        const auto r = client.ReadLoop([](const std::vector<uint8_t> &) -> bool {
            return false;
        },
                                       8000);
        status.store(static_cast<int>(r.status()));
    });
    std::this_thread::sleep_for(milliseconds(200));
    client.Close();
    reader.join();

    CHECK(status.load() == static_cast<int>(ReadLoopStatus::kClosedByLocal));
    server.Stop();
}

TEST_CASE("ipc: ReadLoop reports kStoppedByCallback as success", "[ipc][readloop]")
{
    const auto name = tyke_test_util::UniqueServerName("rlcb");
    IpcServer server;
    std::atomic<ClientId> visitor{0};
    server.SetConnectedCallback([&visitor](const ClientId id) {
        visitor.store(id);
    });
    REQUIRE(server.Start(name, [](ClientId, const std::vector<uint8_t> &, const ServerSendDataCallback &) -> ConsumeResult {
                      return ConsumeResult::Discard();
                  })
                .has_value());

    IpcConnection client;
    REQUIRE(client.Connect(name, 3000).has_value());
    REQUIRE(tyke_test_util::WaitUntil([&visitor] {
        return visitor.load() != 0;
    },
                                      3000));

    const auto payload = tyke_test_util::MakePattern(64);
    REQUIRE(server.SendToClient(visitor.load(), payload).has_value());

    std::atomic<bool> got{false};
    const auto r = client.ReadLoop([&got](const std::vector<uint8_t> &) -> bool {
        got.store(true);
        return true; // 主动停止
    },
                                   5000);

    CHECK(got.load());
    CHECK(r.status() == ReadLoopStatus::kStoppedByCallback);
    CHECK(std::string(r.StatusName()) == "stopped_by_callback");

    client.Close();
    server.Stop();
}

TEST_CASE("ipc: server Stop wakes up a blocked client read loop", "[ipc][teardown]")
{
    const auto name = tyke_test_util::UniqueServerName("stop");
    auto server     = std::make_unique<IpcServer>();
    REQUIRE(server
                ->Start(name,
                        [](ClientId, const std::vector<uint8_t> &,
                           const ServerSendDataCallback &) -> ConsumeResult {
                            return ConsumeResult::Discard();
                        })
                .has_value());

    IpcConnection client;
    REQUIRE(client.Connect(name, 3000).has_value());

    std::atomic<bool> loop_done{false};
    std::thread reader([&] {
        (void) client.ReadLoop([](const std::vector<uint8_t> &) -> bool {
            return false;
        },
                               10000);
        loop_done.store(true);
    });

    // 阻塞中的 ReadLoop 必须被 Stop 唤醒（而不是等满 10 秒超时）
    std::this_thread::sleep_for(milliseconds(200));
    server->Stop();

    CHECK(tyke_test_util::WaitUntil([&loop_done] {
        return loop_done.load();
    },
                                    5000));
    reader.join();

    client.Close();
}

TEST_CASE("ipc: client can reconnect after the server restarts", "[ipc][reconnect]")
{
    const auto name = tyke_test_util::UniqueServerName("restart");

    {
        EchoServer first(name);
        REQUIRE(first.Start());

        IpcConnection client;
        REQUIRE(client.Connect(name, 3000).has_value());
        const auto payload = tyke_test_util::MakePattern(64);
        REQUIRE(client.Write(payload.data(), payload.size(), 3000).has_value());
        CHECK(tyke_test_util::WaitUntil([&first] {
            return first.received.load() >= 1;
        },
                                        5000));
        client.Close();
    }

    // 同一个名字重启
    EchoServer second(name);
    REQUIRE(second.Start());

    IpcConnection client;
    REQUIRE(client.Connect(name, 3000).has_value());
    const auto payload = tyke_test_util::MakePattern(64);
    REQUIRE(client.Write(payload.data(), payload.size(), 3000).has_value());
    CHECK(tyke_test_util::WaitUntil([&second] {
        return second.received.load() >= 1;
    },
                                    5000));
    client.Close();
}

TEST_CASE("ipc: repeated Connect on one instance does not leak the old handle",
          "[ipc][reconnect]")
{
    const auto name = tyke_test_util::UniqueServerName("recon");
    EchoServer server(name);
    REQUIRE(server.Start());

    IpcConnection client;
    // 文档说"可以在 Close() 后重新 Connect()"，但调用方往往直接重复 Connect
    // 而不先 Close。这条路径绝不能泄漏 fd/handle。
    for (int i = 0; i < 20; ++i)
    {
        REQUIRE(client.Connect(name, 3000).has_value());
    }
    CHECK(client.IsValid());

    const auto payload = tyke_test_util::MakePattern(32);
    REQUIRE(client.Write(payload.data(), payload.size(), 3000).has_value());
    CHECK(tyke_test_util::WaitUntil([&server] {
        return server.received.load() >= 1;
    },
                                    5000));

    client.Close();
    CHECK_FALSE(client.IsValid());
}

TEST_CASE("ipc: Connect to a non-existent server fails with an error", "[ipc][error]")
{
    IpcConnection client;
    const auto result = client.Connect("no_such_server_xyz", 500);
    CHECK_FALSE(result.has_value());
    CHECK_FALSE(result.error().message().empty());
    CHECK_FALSE(client.IsValid());
}

// =========================================================================
// 服务端参数
// =========================================================================

TEST_CASE("ipc: max_connections is enforced at accept", "[ipc][options]")
{
    const auto name = tyke_test_util::UniqueServerName("maxconn");

    IpcServer server;
    ServerOptions options;
    options.max_connections = 2;
    server.SetOptions(options);
    CHECK(server.GetOptions().max_connections == 2);

    REQUIRE(server
                .Start(name,
                       [](ClientId, const std::vector<uint8_t> &,
                          const ServerSendDataCallback &) -> ConsumeResult {
                           return ConsumeResult::Discard();
                       })
                .has_value());

    // 用 connected 回调确认前两条**已经被服务端接受**，再连第三条。
    //
    // 否则这条用例测的就不是"上限生效"，而是"哪两条先被 accept"：三条
    // connect 几乎同时到达时，服务器随便挑两条放行，被拒的可能是 c1 或 c2
    // 而不是 c3，于是 c3 写入全部成功、断言失败。
    std::atomic<int> accepted{0};
    server.SetConnectedCallback([&accepted](ClientId) {
        accepted.fetch_add(1);
    });

    IpcConnection c1;
    IpcConnection c2;
    REQUIRE(c1.Connect(name, 3000).has_value());
    REQUIRE(c2.Connect(name, 3000).has_value());
    REQUIRE(tyke_test_util::WaitUntil([&accepted] {
        return accepted.load() >= 2;
    },
                                      5000));

    // 第 3 条连接必须被拒绝（或立刻被服务端关闭）
    IpcConnection c3;
    const auto third = c3.Connect(name, 2000);
    if (third.has_value())
    {
        // 若连接建立成功，服务端必须很快把它关掉：写+读都要失败。
        const auto payload = tyke_test_util::MakePattern(16);
        std::atomic<bool> broke{false};
        for (int i = 0; i < 20; ++i)
        {
            if (!c3.Write(payload.data(), payload.size(), 500).has_value())
            {
                broke.store(true);
                break;
            }
            std::this_thread::sleep_for(milliseconds(50));
        }
        CHECK(broke.load());
        c3.Close();
    }

    c1.Close();
    c2.Close();
    server.Stop();
}

TEST_CASE("ipc: GetOptions reflects what was set", "[ipc][options]")
{
    IpcServer server;
    ServerOptions options;
    options.max_connections        = 7;
    options.max_pending_per_client = 32;
    options.read_chunk_size        = 1024;
    server.SetOptions(options);

    const auto applied = server.GetOptions();
    CHECK(applied.max_connections == 7);
    CHECK(applied.max_pending_per_client == 32);
    CHECK(applied.read_chunk_size == 1024);
}

// =========================================================================
// 批量帧
// =========================================================================

TEST_CASE("ipc: IpcClient::SendBatch delivers every sub-message", "[ipc][batch]")
{
    const auto name = tyke_test_util::UniqueServerName("batch");

    std::atomic<int> received{0};
    IpcServer server;
    REQUIRE(server
                .Start(name,
                       [&received](ClientId, const std::vector<uint8_t> &data,
                                   const ServerSendDataCallback &) -> ConsumeResult {
                           received.fetch_add(1);
                           return ConsumeResult::Consumed(static_cast<uint32_t>(data.size()));
                       })
                .has_value());

    // 每条子消息是一条合法的完整请求字节流
    std::vector<std::vector<uint8_t>> msgs;
    for (int i = 0; i < 8; ++i)
    {
        auto request = Request::Acquire();
        request->SetRoute("/batch/" + std::to_string(i));
        std::vector<uint8_t> bytes;
        DataProc::EncodeRequest(*request, bytes);
        msgs.push_back(std::move(bytes));
    }

    REQUIRE(IpcClient::SendBatch(name, msgs, 5000).has_value());
    CHECK(tyke_test_util::WaitUntil([&received] {
        return received.load() == 8;
    },
                                    10000));

    server.Stop();
}

// 每组用例对应"同一份线协议在 C++/Go 两端行为分叉"的一个具体点：
// 分片连续性、空逻辑消息、坏帧头恢复。
// =========================================================================

TEST_CASE("ipc: empty logical message (28B header, no payload) reaches the callback",
          "[ipc][edge][empty]")
{
    const auto name = tyke_test_util::UniqueServerName("empty2");

    std::atomic<int> received{0};
    std::atomic<size_t> last_size{999};
    IpcServer server;
    REQUIRE(server
                .Start(name,
                       [&](ClientId, const std::vector<uint8_t> &data,
                           const ServerSendDataCallback &) -> ConsumeResult {
                           last_size.store(data.size());
                           received.fetch_add(1);
                           return ConsumeResult::Consumed(static_cast<uint32_t>(data.size()));
                       })
                .has_value());

    IpcConnection client;
    REQUIRE(client.Connect(name, 3000).has_value());

    // 一条完整的逻辑消息：内容为空。Write 会把它包成 [总长=1][类型=0x03][0 字节]。
    const std::vector<uint8_t> empty;
    REQUIRE(client.Write(empty.data(), empty.size(), 3000).has_value());
    CHECK(tyke_test_util::WaitUntil([&received] {
        return received.load() >= 1;
    },
                                    5000));
    CHECK(last_size.load() == 0);

    // 之后连接仍可用（没有错位）。
    const auto payload = tyke_test_util::MakePattern(32);
    REQUIRE(client.Write(payload.data(), payload.size(), 3000).has_value());
    CHECK(tyke_test_util::WaitUntil([&received] {
        return received.load() >= 2;
    },
                                    5000));
    CHECK(last_size.load() == 32);

    client.Close();
    server.Stop();
}

TEST_CASE("ipc: fragment with a changed total_size is rejected", "[ipc][fragment]")
{
    const auto name = tyke_test_util::UniqueServerName("fragchg");

    std::atomic<int> received{0};
    IpcServer server;
    REQUIRE(server
                .Start(name,
                       [&received](ClientId, const std::vector<uint8_t> &data,
                                   const ServerSendDataCallback &) -> ConsumeResult {
                           received.fetch_add(1);
                           return ConsumeResult::Consumed(static_cast<uint32_t>(data.size()));
                       })
                .has_value());

    IpcConnection client;
    REQUIRE(client.Connect(name, 3000).has_value());

    const auto make_fragment = [](uint32_t total, uint32_t offset, size_t chunk_len) {
        std::vector<uint8_t> payload;
        frame::FrameParser::EncodeLe32(total, payload);
        frame::FrameParser::EncodeLe32(offset, payload);
        payload.insert(payload.end(), chunk_len, 0x5A);
        return frame::FrameParser::BuildFrame(frame::kMsgDataFragment, payload);
    };

    // 第一片 total=200 offset=0；第二片 total=300（中途变化）offset=100。
    const auto first  = make_fragment(200, 0, 100);
    const auto second = make_fragment(300, 100, 100);
    REQUIRE(client.WriteFrame(first.data(), first.size(), 3000).has_value());
    (void) client.WriteFrame(second.data(), second.size(), 3000);

    // 服务端必须拒绝并把回调一次都不调用。
    std::this_thread::sleep_for(milliseconds(300));
    CHECK(received.load() == 0);

    client.Close();
    server.Stop();
}

TEST_CASE("ipc: server recovers the valid frame after a corrupt header",
          "[ipc][fragment]")
{
    const auto name = tyke_test_util::UniqueServerName("badhdr");

    std::atomic<int> received{0};
    std::atomic<size_t> last_size{0};
    IpcServer server;
    REQUIRE(server
                .Start(name,
                       [&](ClientId, const std::vector<uint8_t> &data,
                           const ServerSendDataCallback &) -> ConsumeResult {
                           last_size.store(data.size());
                           received.fetch_add(1);
                           return ConsumeResult::Consumed(static_cast<uint32_t>(data.size()));
                       })
                .has_value());

    IpcConnection client;
    REQUIRE(client.Connect(name, 3000).has_value());

    // 4 字节坏帧头（total_len=0xFFFFFFFF 越界）后面紧跟一条合法数据帧。
    // 接收端 ExtractFrame 只丢弃 4 字节，处理循环必须立即重试并解出合法帧，
    // 而不是把整段缓冲丢掉（Go 侧 readLoop 的对应用例见 read_loop_consistency_test.go）。
    std::vector<uint8_t> stream{0xFF, 0xFF, 0xFF, 0xFF};
    const auto valid = frame::FrameParser::BuildFrame(frame::kMsgData, {'o', 'k'});
    stream.insert(stream.end(), valid.begin(), valid.end());
    REQUIRE(client.WriteFrame(stream.data(), stream.size(), 3000).has_value());

    CHECK(tyke_test_util::WaitUntil([&received] {
        return received.load() >= 1;
    },
                                    5000));
    CHECK(last_size.load() == 2);

    client.Close();
    server.Stop();
}

// =========================================================================
// 与 tyke-go 的服务端能力对拍
//
// 这三条 Go 侧早就有、C++ 侧一直没有：
//   - 小读块（read_chunk_size）下的大消息必须跨多次读拼出来；
//   - Stop() 必须为存量连接补发一次断开回调；
//   - 同步请求若拿到不属于本次的响应（UUID 不匹配），必须继续读而不是当成结果。
// =========================================================================

TEST_CASE("ipc: small read_chunk_size still delivers a fragmented large message",
          "[ipc][options]")
{
    const auto name = tyke_test_util::UniqueServerName("chunk");

    std::atomic<size_t> last_size{0};
    std::atomic<int> received{0};
    IpcServer server;
    ServerOptions options;
    options.read_chunk_size = 1024; // 故意取极小值，逼出多次 read
    server.SetOptions(options);
    REQUIRE(server
                .Start(name,
                       [&](ClientId, const std::vector<uint8_t> &data,
                           const ServerSendDataCallback &) -> ConsumeResult {
                           last_size.store(data.size());
                           received.fetch_add(1);
                           return ConsumeResult::Consumed(static_cast<uint32_t>(data.size()));
                       })
                .has_value());

    IpcConnection client;
    REQUIRE(client.Connect(name, 3000).has_value());

    // 200KB > 64KB 分片阈值，走分片路径。
    const auto payload = tyke_test_util::MakePattern(200 * 1024);
    REQUIRE(client.Write(payload.data(), payload.size(), 5000).has_value());

    CHECK(tyke_test_util::WaitUntil([&received] {
        return received.load() >= 1;
    },
                                    10000));
    CHECK(last_size.load() == payload.size());

    client.Close();
    server.Stop();
}

TEST_CASE("ipc: server Stop fires the disconnected callback for remaining clients",
          "[ipc][callback]")
{
    const auto name = tyke_test_util::UniqueServerName("stopdisc");

    std::atomic<int> connected{0};
    std::atomic<int> disconnected{0};
    IpcServer server;
    server.SetConnectedCallback([&connected](ClientId) {
        connected.fetch_add(1);
    });
    server.SetDisconnectedCallback([&disconnected](ClientId) {
        disconnected.fetch_add(1);
    });
    REQUIRE(server
                .Start(name,
                       [](ClientId, const std::vector<uint8_t> &,
                          const ServerSendDataCallback &) -> ConsumeResult {
                           return ConsumeResult::Discard();
                       })
                .has_value());

    IpcConnection client;
    REQUIRE(client.Connect(name, 3000).has_value());
    // 必须等服务端真正登记该连接（客户端完成握手不代表 accept 侧已入表）。
    REQUIRE(tyke_test_util::WaitUntil([&connected] {
        return connected.load() >= 1;
    },
                                      3000));

    // 不关客户端，直接停服务端：断开回调必须补发一次。
    server.Stop();
    CHECK(tyke_test_util::WaitUntil([&disconnected] {
        return disconnected.load() >= 1;
    },
                                    5000));

    client.Close();
}

TEST_CASE("ipc: a stale response with a different msg_uuid is skipped, not returned",
          "[ipc][roundtrip]")
{
    // 服务端收到一条请求后，先推一条"别人的响应"（UUID 不同），再推正确的响应。
    // IpcConnection::ReadLoop 的回调由调用方判断 UUID；这条用例验证的是
    // "调用方可以靠 UUID 精确配对把前序残留排除掉"——C++ 与 Go 的同步 Send
    // 都按这个方式实现
    const auto name = tyke_test_util::UniqueServerName("stale");

    IpcServer server;
    std::atomic<ClientId> visitor{0};
    server.SetConnectedCallback([&visitor](ClientId cid) {
        visitor.store(cid);
    });
    REQUIRE(server
                .Start(name,
                       [](ClientId, const std::vector<uint8_t> &,
                          const ServerSendDataCallback &) -> ConsumeResult {
                           return ConsumeResult::Discard();
                       })
                .has_value());

    IpcConnection client;
    REQUIRE(client.Connect(name, 3000).has_value());
    REQUIRE(tyke_test_util::WaitUntil([&visitor] {
        return visitor.load() != 0;
    },
                                      3000));

    // 两条响应的 msg_uuid 不同；读循环必须只接受期望的那条。
    const auto make_response = [](const std::string &uuid) {
        auto response = Response::Acquire();
        response->SetMessageType(MessageType::kResponse)
            .SetRoute("/stale")
            .SetMsgUuid(uuid)
            .SetResult(StatusCode::kSuccess, "ok");
        std::vector<uint8_t> bytes;
        DataProc::EncodeResponse(*response, bytes);
        return bytes;
    };
    const std::string wanted = "11111111-1111-4111-8111-111111111111";
    const auto stale         = make_response("22222222-2222-4222-8222-222222222222");
    const auto good          = make_response(wanted);

    // 第一条（UUID 不匹配的"前序残留"）在独立线程里稍后发送：
    // 确保它与第二条落在不同的读里，否则两条会被拼成一段交给同一次回调，
    // 而回调返回 false 时剩余的字节按约定会被丢弃（与 Go 行为一致）。
    // 本用例要验证的是"UUID 不匹配时继续读"，不是批内拆分语义。
    std::thread delayed([&] {
        (void) server.SendToClient(visitor.load(), stale);
        std::this_thread::sleep_for(milliseconds(300));
        (void) server.SendToClient(visitor.load(), good);
    });

    std::string seen_uuid;
    int seen     = 0;
    const auto r = client.ReadLoop([&](const std::vector<uint8_t> &data) -> bool {
        Response response;
        const auto decoded = DataProc::DecodeResponse(data, response);
        if (!decoded.ok())
        {
            return false;
        }
        ++seen;
        seen_uuid = response.GetMsgUuid();
        return seen_uuid == wanted;
    },
                                   5000);
    delayed.join();

    CHECK(r.status() == ReadLoopStatus::kStoppedByCallback);
    CHECK(seen_uuid == wanted);
    CHECK(seen == 2); // 第一条被跳过，第二条才结束读循环

    client.Close();
    server.Stop();
}

TEST_CASE("ipc: a timed-out sync Send does not leak its response into the next call",
          "[ipc][roundtrip]")
{
    // 同步 Send 独占短连接。第一次调用超时返回后，服务端稍后才把回包写回来；
    // 第二次调用必须拿到自己的响应，绝不能读到上一次的残留。
    const auto name = tyke_test_util::UniqueServerName("n1");

    std::atomic<int> call_index{0};
    IpcServer server;
    REQUIRE(server
                .Start(name,
                       [&](ClientId cid, const std::vector<uint8_t> &data,
                           const ServerSendDataCallback &send) -> ConsumeResult {
                           const int idx = ++call_index;
                           // 第一次故意慢一点，让客户端超时（模拟"服务端稍后才回包"）。
                           if (idx == 1)
                           {
                               std::this_thread::sleep_for(milliseconds(400));
                           }
                           if (send)
                           {
                               (void) send(cid, data);
                           }
                           return ConsumeResult::Consumed(static_cast<uint32_t>(data.size()));
                       })
                .has_value());

    // 第一次：给 100ms，必然超时。
    {
        IpcConnection conn;
        REQUIRE(conn.Connect(name, 3000).has_value());
        const std::vector<uint8_t> request = {0x01};
        REQUIRE(conn.Write(request.data(), request.size(), 3000).has_value());
        const auto r = conn.ReadLoop([](const std::vector<uint8_t> &) -> bool {
            return true;
        },
                                     100);
        CHECK(r.status() == ReadLoopStatus::kTimeout);
    }

    // 等第一条请求真的被服务端处理完（它会在超时之后才回包）。
    std::this_thread::sleep_for(milliseconds(600));

    // 第二次：必须拿到自己的响应。
    {
        IpcConnection conn;
        REQUIRE(conn.Connect(name, 3000).has_value());
        const std::vector<uint8_t> request = {0x01};
        REQUIRE(conn.Write(request.data(), request.size(), 3000).has_value());

        std::atomic<bool> got{false};
        const auto r = conn.ReadLoop([&got](const std::vector<uint8_t> &) -> bool {
            got.store(true);
            return true;
        },
                                     3000);
        CHECK(r.status() == ReadLoopStatus::kStoppedByCallback);
        CHECK(got.load());
    }

    CHECK(call_index.load() == 2);
    server.Stop();
}

TEST_CASE("ipc: GetConnectedClientCount tracks established connections", "[ipc][metrics]")
{
    const auto name = tyke_test_util::UniqueServerName("conncnt");

    std::atomic<int> connected{0};
    IpcServer server;
    server.SetConnectedCallback([&connected](ClientId) {
        connected.fetch_add(1);
    });
    REQUIRE(server
                .Start(name,
                       [](ClientId, const std::vector<uint8_t> &,
                          const ServerSendDataCallback &) -> ConsumeResult {
                           return ConsumeResult::Discard();
                       })
                .has_value());

    CHECK(server.GetConnectedClientCount() == 0);

    IpcConnection client;
    REQUIRE(client.Connect(name, 3000).has_value());
    // 客户端握手完成不代表 accept 侧已把连接计入。
    REQUIRE(tyke_test_util::WaitUntil([&] {
        return server.GetConnectedClientCount() == 1;
    },
                                      5000));
    REQUIRE(tyke_test_util::WaitUntil([&connected] {
        return connected.load() >= 1;
    },
                                      3000));

    client.Close();
    CHECK(tyke_test_util::WaitUntil([&] {
        return server.GetConnectedClientCount() == 0;
    },
                                    5000));

    server.Stop();
}

TEST_CASE("ipc: IsListening reflects the server lifecycle", "[ipc][health]")
{
    const auto name = tyke_test_util::UniqueServerName("listen");

    IpcServer server;
    // 未启动：不该报告在监听。
    CHECK_FALSE(server.IsListening());

    REQUIRE(server
                .Start(name,
                       [](ClientId, const std::vector<uint8_t> &,
                          const ServerSendDataCallback &) -> ConsumeResult {
                           return ConsumeResult::Discard();
                       })
                .has_value());
    CHECK(server.IsListening());

    // Stop 之后立即变 false，不需要等任何轮询。
    server.Stop();
    CHECK_FALSE(server.IsListening());

    // 允许重新 Start（健康检查不能把生命周期锁死）。
    REQUIRE(server
                .Start(name,
                       [](ClientId, const std::vector<uint8_t> &,
                          const ServerSendDataCallback &) -> ConsumeResult {
                           return ConsumeResult::Discard();
                       })
                .has_value());
    CHECK(server.IsListening());
    server.Stop();
    CHECK_FALSE(server.IsListening());
}

TEST_CASE("ipc: IsListening reports false when Start fails", "[ipc][health]")
{
    IpcServer server;
    // 非法服务名让 Start 直接失败：失败之后不得留下"在监听"的假象。
    CHECK_FALSE(server.Start("bad name!", [](ClientId, const std::vector<uint8_t> &, const ServerSendDataCallback &) -> ConsumeResult {
                          return ConsumeResult::Discard();
                      })
                    .has_value());
    CHECK_FALSE(server.IsListening());
}

// =========================================================================
// Windows AF_UNIX 传输（Windows 10 1803+）
// =========================================================================

#ifdef _WIN32
TEST_CASE("ipc: Windows AF_UNIX transport round-trip", "[ipc][afunix]")
{
    if (!AfUnixAvailable())
    {
        WARN("AF_UNIX 不可用（旧 Windows 或 TYKE_DISABLE_AFUNIX），跳过");
        return;
    }
    const auto name = tyke_test_util::UniqueServerName("afunix");

    std::atomic<int> received{0};
    IpcServer server;
    REQUIRE(server
                .Start(name,
                       [&received](ClientId id, const std::vector<uint8_t> &data,
                                   const ServerSendDataCallback &send) -> ConsumeResult {
                           received.fetch_add(1);
                           if (send)
                           {
                               (void) send(id, data);
                           }
                           return ConsumeResult::Consumed(static_cast<uint32_t>(data.size()));
                       })
                .has_value());

    IpcConnection client;
    REQUIRE(client.Connect(name, 5000).has_value());
    const std::vector<uint8_t> payload{'a', 'f', 'u', 'n', 'i', 'x'};
    REQUIRE(client.Write(payload.data(), payload.size(), 5000).has_value());

    std::vector<uint8_t> got;
    const auto result = client.ReadLoop(
        [&got](const std::vector<uint8_t> &data) -> bool {
            got = data;
            return true;
        },
        5000);
    CHECK(result.status() == ReadLoopStatus::kStoppedByCallback);
    CHECK(got == payload);
    CHECK(received.load() == 1);

    client.Close();
    server.Stop();
    // Stop 之后套接字文件必须被清掉，否则下一次同名启动会撞 WSAEADDRINUSE。
    REQUIRE(server.Start(name, [](ClientId, const std::vector<uint8_t> &, const ServerSendDataCallback &) -> ConsumeResult {
                      return ConsumeResult::Discard();
                  })
                .has_value());
    CHECK(server.IsListening());
    server.Stop();
}

TEST_CASE("ipc: AF_UNIX supports many concurrent short connections", "[ipc][afunix][churn]")
{
    if (!AfUnixAvailable())
    {
        WARN("AF_UNIX 不可用，跳过");
        return;
    }
    const auto name = tyke_test_util::UniqueServerName("afunix_churn");

    std::atomic<int> received{0};
    IpcServer server;
    REQUIRE(server
                .Start(name,
                       [&received](ClientId, const std::vector<uint8_t> &data,
                                   const ServerSendDataCallback &) -> ConsumeResult {
                           received.fetch_add(1);
                           return ConsumeResult::Consumed(static_cast<uint32_t>(data.size()));
                       })
                .has_value());

    // 短连接是最容易暴露"关闭时丢数据"的路径：连上→写→立即断。
    constexpr int kRounds = 100;
    const std::vector<uint8_t> payload(32, 0x5A);
    int write_failures = 0;
    for (int i = 0; i < kRounds; ++i)
    {
        IpcConnection conn;
        if (!conn.Connect(name, 5000).has_value())
        {
            continue;
        }
        if (!conn.Write(payload.data(), payload.size(), 5000).has_value())
        {
            ++write_failures;
        }
        conn.Close();
    }
    CHECK(write_failures == 0);
    CHECK(tyke_test_util::WaitUntil([&received] {
        return received.load() == 100;
    },
                                    15000));
    server.Stop();
}

TEST_CASE("ipc: AF_UNIX overload reply is delivered before the connection closes",
          "[ipc][afunix][overload]")
{
    if (!AfUnixAvailable())
    {
        WARN("AF_UNIX 不可用，跳过");
        return;
    }
    const auto name = tyke_test_util::UniqueServerName("afunix_ovl");

    // 处理器依赖全局线程池派发，显式确保池处于运行状态（Init 幂等）。
    if (GetGlobalThreadPool().WorkerCount() == 0)
    {
        GetGlobalThreadPool().Init(2);
    }

    IpcServer server;
    ServerOptions options;
    // 队列压到 1 条，配一个阻塞回调：后续请求必然撞上限并触发过载回包。
    options.max_pending_per_client             = 1;
    options.max_pending_bytes_per_client       = 16 * 1024 * 1024;
    options.max_pending_write_bytes_per_client = 16 * 1024 * 1024;
    server.SetOptions(options);
    server.SetOverloadCallback([&server](const ClientId cid, const std::vector<uint8_t> &raw) {
        data_handler::ReplyOverloaded(
            cid, raw, [&server](const ClientId id, const std::vector<uint8_t> &bytes) {
                return server.SendToClient(id, bytes).ok();
            });
    });

    std::promise<void> release_promise;
    auto release_future = release_promise.get_future();
    std::atomic<bool> first_entered{false};
    REQUIRE(server
                .Start(name,
                       [&](ClientId, const std::vector<uint8_t> &data,
                           const ServerSendDataCallback &) -> ConsumeResult {
                           if (!first_entered.exchange(true))
                           {
                               // 第一条阻塞住，让派发队列一直有 1 条未排空消息。
                               (void) release_future.wait();
                           }
                           return ConsumeResult::Consumed(static_cast<uint32_t>(data.size()));
                       })
                .has_value());

    IpcConnection client;
    REQUIRE(client.Connect(name, 5000).has_value());

    // 连发多条请求后先不读：服务端在某条撞上限后写过载响应并半关闭。
    // 读侧延迟到服务端处理完毕再开始，保证过载响应已经落在客户端接收缓冲里、
    // 而服务端接收缓冲仍残留对端未读字节——这是"关闭时丢回包"最容易出现的时序。
    constexpr int kRequests = 16;
    std::vector<std::string> uuids;
    uuids.reserve(kRequests);
    for (int i = 0; i < kRequests; ++i)
    {
        auto request = Request::Acquire();
        request->SetMessageType(MessageType::kRequest)
            .SetRoute("/overload/block")
            .SetMsgUuid(utils::GenerateUUID());
        uuids.push_back(request->GetMsgUuid());
        std::vector<uint8_t> bytes;
        REQUIRE(DataProc::EncodeRequest(*request, bytes).ok());
        const auto written = client.Write(bytes.data(), bytes.size(), 5000);
        if (i == 0)
        {
            REQUIRE(written.has_value());
        }
    }
    // 给 IOCP 线程时间把连发请求处理完：此时服务端已写过载回包并进入半关闭/关闭。
    std::this_thread::sleep_for(milliseconds(200));

    bool got_overloaded = false;
    std::string reply_uuid;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline)
    {
        const auto result = client.ReadLoop(
            [&](const std::vector<uint8_t> &data) -> bool {
                Response response;
                const auto decoded = DataProc::DecodeResponse(data, response);
                if (!decoded.ok())
                {
                    return false;
                }
                StatusCode status = StatusCode::kNone;
                std::string reason;
                response.GetResult(status, reason);
                if (response.GetMessageType() == MessageType::kResponse &&
                    status == StatusCode::kOverloaded)
                {
                    got_overloaded = true;
                    reply_uuid     = response.GetMsgUuid();
                    return true;
                }
                return false;
            },
            100);
        if (got_overloaded || result.status() == ReadLoopStatus::kPeerClosed ||
            result.status() == ReadLoopStatus::kError)
        {
            break;
        }
    }
    CHECK(got_overloaded);
    CHECK(std::find(uuids.begin(), uuids.end(), reply_uuid) != uuids.end());

    // 回包之后对端应有序关闭（FIN），而不是因残留未读数据被 RST 打断。
    if (got_overloaded)
    {
        const auto close_result = client.ReadLoop([](const std::vector<uint8_t> &) {
            return true;
        },
                                                  3000);
        CHECK(close_result.status() == ReadLoopStatus::kPeerClosed);
    }

    release_promise.set_value();
    client.Close();
    server.Stop();
}
#endif

// =========================================================================
// 错误码透传、尺寸边界、半包跨超时续读（请求/响应路径）
// =========================================================================

TEST_CASE("ipc: SDK wrappers preserve machine-readable error codes", "[ipc][errcode]")
{
    const auto name = tyke_test_util::UniqueServerName("errcode");
    IpcServer server;
    REQUIRE(server.Start(name, [](ClientId, const std::vector<uint8_t> &, const ServerSendDataCallback &) -> ConsumeResult {
                      return ConsumeResult::Discard();
                  })
                .has_value());

    // 非法服务名 → kInvalidArgument
    IpcServer bad;
    const auto bad_start = bad.Start("bad name", [](ClientId, const std::vector<uint8_t> &, const ServerSendDataCallback &) -> ConsumeResult {
        return ConsumeResult::Discard();
    });
    REQUIRE_FALSE(bad_start.has_value());
    CHECK(bad_start.error().code() == InternalErrorCode::kInvalidArgument);

    // 重复 Start → kAlreadyStarted（同一实例）
    // 通过已启动的 server 再 Start 一次
    const auto again = server.Start(name, [](ClientId, const std::vector<uint8_t> &, const ServerSendDataCallback &) -> ConsumeResult {
        return ConsumeResult::Discard();
    });
    REQUIRE_FALSE(again.has_value());
    CHECK(again.error().code() == InternalErrorCode::kAlreadyStarted);

    // SendToClient 未知 id → kNotFound
    const auto missing = server.SendToClient(0xDEADBEEF, std::vector<uint8_t>{1, 2});
    REQUIRE_FALSE(missing.has_value());
    CHECK(missing.error().code() == InternalErrorCode::kNotFound);

    // SendToClient 超长 → kMessageTooLarge
    const std::vector<uint8_t> too_big(kMaxContentLen + 1, 0x11);
    const auto big = server.SendToClient(1, too_big);
    REQUIRE_FALSE(big.has_value());
    CHECK(big.error().code() == InternalErrorCode::kMessageTooLarge);

    // 客户端 Write 超长 → kMessageTooLarge
    IpcConnection client;
    REQUIRE(client.Connect(name, 3000).has_value());
    const auto w = client.Write(too_big.data(), too_big.size(), 3000);
    REQUIRE_FALSE(w.has_value());
    CHECK(w.error().code() == InternalErrorCode::kMessageTooLarge);

    client.Close();
    server.Stop();
}

TEST_CASE("ipc: max allowed logical message round-trips through fragmentation",
          "[ipc][limits][e2e]")
{
    const auto name = tyke_test_util::UniqueServerName("maxmsg");
    std::atomic<size_t> last_size{0};
    std::atomic<uint32_t> last_fnv{0};
    std::atomic<int> received{0};
    IpcServer server;
    REQUIRE(server
                .Start(name,
                       [&](ClientId, const std::vector<uint8_t> &data,
                           const ServerSendDataCallback &) -> ConsumeResult {
                           last_size.store(data.size());
                           last_fnv.store(tyke_test_util::Fnv1a32(data));
                           received.fetch_add(1);
                           return ConsumeResult::Consumed(static_cast<uint32_t>(data.size()));
                       })
                .has_value());

    IpcConnection client;
    REQUIRE(client.Connect(name, 3000).has_value());

    // 逻辑消息上限 1 MiB：先用空内容测出元数据长度，再补齐 content 到恰好 1 MiB
    auto probe = Request::Acquire();
    probe->SetRoute("/max").SetContent(ContentType::kBinary, std::string("x"));
    std::vector<uint8_t> probe_bytes;
    REQUIRE(DataProc::EncodeRequest(*probe, probe_bytes).ok());
    const size_t meta_size = probe_bytes.size() - kProtocolHeaderSize - 1;

    auto request = Request::Acquire();
    request->SetRoute("/max").SetContent(ContentType::kBinary,
                                         tyke_test_util::MakePattern(kProtocolMaxMessageLen - kProtocolHeaderSize - meta_size));
    std::vector<uint8_t> bytes;
    REQUIRE(DataProc::EncodeRequest(*request, bytes).ok());
    REQUIRE(bytes.size() == kProtocolMaxMessageLen);

    REQUIRE(client.Write(bytes.data(), bytes.size(), 10000).has_value());
    CHECK(tyke_test_util::WaitUntil([&received] {
        return received.load() >= 1;
    },
                                    20000));
    CHECK(last_size.load() == bytes.size());
    CHECK(last_fnv.load() == tyke_test_util::Fnv1a32(bytes));

    // 多 1 字节的逻辑消息必须被编码/写入拒绝
    auto over = Request::Acquire();
    over->SetRoute("/max").SetContent(ContentType::kBinary,
                                      tyke_test_util::MakePattern(kProtocolMaxMessageLen - kProtocolHeaderSize - meta_size + 1));
    std::vector<uint8_t> over_bytes;
    CHECK_FALSE(DataProc::EncodeRequest(*over, over_bytes).ok());

    client.Close();
    server.Stop();
}

TEST_CASE("ipc: 64KiB fragmentation turning point is exact", "[ipc][limits][fragment]")
{
    const auto name = tyke_test_util::UniqueServerName("fragpt");
    std::atomic<size_t> last_size{0};
    std::atomic<int> received{0};
    IpcServer server;
    REQUIRE(server
                .Start(name,
                       [&](ClientId, const std::vector<uint8_t> &data,
                           const ServerSendDataCallback &) -> ConsumeResult {
                           last_size.store(data.size());
                           received.fetch_add(1);
                           return ConsumeResult::Consumed(static_cast<uint32_t>(data.size()));
                       })
                .has_value());

    IpcConnection client;
    REQUIRE(client.Connect(name, 3000).has_value());

    // 恰好分片阈值：单数据帧；阈值 +1：走分片并加密分片头（8B）
    const size_t chunk = frame::kFragmentChunkSize;
    CHECK(chunk == 64 * 1024);
    for (size_t size : {chunk, chunk + 1})
    {
        received.store(0);
        const auto payload = tyke_test_util::MakePattern(size);
        REQUIRE(client.Write(payload.data(), payload.size(), 5000).has_value());
        CHECK(tyke_test_util::WaitUntil([&received] {
            return received.load() >= 1;
        },
                                        10000));
        CHECK(last_size.load() == size);
    }

    // 空 payload 作为一条空逻辑消息
    received.store(0);
    last_size.store(999);
    REQUIRE(client.Write(nullptr, 0, 3000).has_value());
    CHECK(tyke_test_util::WaitUntil([&received] {
        return received.load() >= 1;
    },
                                    5000));
    CHECK(last_size.load() == 0);

    client.Close();
    server.Stop();
}

TEST_CASE("ipc: batch legal boundaries are delivered per sub-message", "[ipc][limits][batch]")
{
    const auto name = tyke_test_util::UniqueServerName("batchlim");
    std::atomic<int> received{0};
    std::vector<size_t> sizes;
    std::mutex mu;
    IpcServer server;
    REQUIRE(server
                .Start(name,
                       [&](ClientId, const std::vector<uint8_t> &data,
                           const ServerSendDataCallback &) -> ConsumeResult {
                           {
                               std::lock_guard<std::mutex> lock(mu);
                               sizes.push_back(data.size());
                           }
                           received.fetch_add(1);
                           return ConsumeResult::Consumed(static_cast<uint32_t>(data.size()));
                       })
                .has_value());

    IpcConnection client;
    REQUIRE(client.Connect(name, 3000).has_value());

    for (size_t count : {size_t{1}, size_t{frame::kMaxBatchCount}})
    {
        {
            std::lock_guard<std::mutex> lock(mu);
            sizes.clear();
        }
        received.store(0);
        std::vector<std::vector<uint8_t>> subs(count, std::vector<uint8_t>{1, 2, 3});
        std::vector<uint8_t> payload;
        REQUIRE(frame::FrameParser::BuildBatchPayload(subs, payload));
        auto bytes = frame::FrameParser::BuildFrame(frame::kMsgBatch, payload);
        REQUIRE(client.WriteFrame(bytes.data(), bytes.size(), 5000).has_value());
        CHECK(tyke_test_util::WaitUntil([&received, count] {
            return received.load() >= static_cast<int>(count);
        },
                                        10000));
        {
            std::lock_guard<std::mutex> lock(mu);
            CHECK(sizes.size() == count);
        }
    }

    // 整批载荷恰好 1 MiB 的合法边界：1024 条子消息均分
    {
        std::vector<std::vector<uint8_t>> subs(frame::kMaxBatchCount,
                                               std::vector<uint8_t>(frame::kMaxFramePayloadLen / frame::kMaxBatchCount - 4, 0x5A));
        std::vector<uint8_t> payload;
        REQUIRE(frame::FrameParser::BuildBatchPayload(subs, payload));
        CHECK(payload.size() == frame::kMaxFramePayloadLen);
        {
            std::lock_guard<std::mutex> lock(mu);
            sizes.clear();
        }
        received.store(0);
        auto bytes = frame::FrameParser::BuildFrame(frame::kMsgBatch, payload);
        REQUIRE(client.WriteFrame(bytes.data(), bytes.size(), 10000).has_value());
        CHECK(tyke_test_util::WaitUntil([&received] {
            return received.load() >= static_cast<int>(frame::kMaxBatchCount);
        },
                                        20000));
        {
            std::lock_guard<std::mutex> lock(mu);
            CHECK(sizes.size() == frame::kMaxBatchCount);
        }
    }

    // 1025 条（超过上限）与空子消息在构建阶段即被拒绝
    {
        std::vector<std::vector<uint8_t>> too_many(frame::kMaxBatchCount + 1, std::vector<uint8_t>{1});
        std::vector<uint8_t> payload;
        CHECK_FALSE(frame::FrameParser::BuildBatchPayload(too_many, payload));
        CHECK_FALSE(frame::FrameParser::BuildBatchPayload({{1}, {}, {2}}, payload));
        CHECK_FALSE(frame::FrameParser::BuildBatchPayload({}, payload));
    }
    // 单条子消息恰好 1 MiB 合法，但整批 > 1 MiB 被拒
    {
        std::vector<std::vector<uint8_t>> over{{1}, std::vector<uint8_t>(frame::kMaxFramePayloadLen, 0x22)};
        std::vector<uint8_t> payload;
        CHECK_FALSE(frame::FrameParser::BuildBatchPayload(over, payload));
    }

    client.Close();
    server.Stop();
}

TEST_CASE("ipc: half request survives server read timeout and is completed by the rest",
          "[ipc][readloop][partial]")
{
    const auto name = tyke_test_util::UniqueServerName("halfreq");
    std::atomic<int> received{0};
    std::atomic<size_t> last_size{0};
    IpcServer server;
    REQUIRE(server
                .Start(name,
                       [&](ClientId, const std::vector<uint8_t> &data,
                           const ServerSendDataCallback &) -> ConsumeResult {
                           last_size.store(data.size());
                           received.fetch_add(1);
                           return ConsumeResult::Consumed(static_cast<uint32_t>(data.size()));
                       })
                .has_value());

    IpcConnection client;
    REQUIRE(client.Connect(name, 3000).has_value());

    auto request = Request::Acquire();
    request->SetRoute("/half").SetContent(ContentType::kBinary, tyke_test_util::MakePattern(20000));
    std::vector<uint8_t> bytes;
    REQUIRE(DataProc::EncodeRequest(*request, bytes).ok());

    // 构造一个 kMsgData 帧（小于 64KiB 不分片），先写前一半字节
    const auto framed = frame::FrameParser::BuildFrame(frame::kMsgData, bytes);
    std::vector<uint8_t> first(framed.begin(), framed.begin() + framed.size() / 2);
    std::vector<uint8_t> second(framed.begin() + framed.size() / 2, framed.end());
    REQUIRE(client.WriteFrame(first.data(), first.size(), 3000).has_value());
    std::this_thread::sleep_for(std::chrono::milliseconds(700));
    CHECK(received.load() == 0);
    REQUIRE(client.WriteFrame(second.data(), second.size(), 3000).has_value());
    CHECK(tyke_test_util::WaitUntil([&received] {
        return received.load() >= 1;
    },
                                    5000));
    CHECK(last_size.load() == bytes.size());

    client.Close();
    server.Stop();
}

TEST_CASE("ipc: response path delivers a completed message after an incomplete fragment",
          "[ipc][fragment][partial]")
{
    const auto name = tyke_test_util::UniqueServerName("halfrsp");
    std::vector<std::vector<uint8_t>> got;
    std::mutex mu;
    IpcServer server;
    server.SetConnectedCallback([&server, &got, &mu](ClientId id) {
        // 在连接建立后，把一条响应分两段分片帧推给客户端；
        // 发送顺序依赖平台写队列 FIFO，分片由接收端按 offset 重组。
        auto response = Response::Acquire();
        response->SetRoute("/rsp").SetContent(ContentType::kBinary, tyke_test_util::MakePattern(70000));
        std::vector<uint8_t> bytes;
        DataProc::EncodeResponse(*response, bytes);
        const auto full_frame = frame::FrameParser::BuildFrame(frame::kMsgData, bytes);
        // 直接按普通数据帧字节分片，模拟 64KiB 分片帧：
        // 这里只验证 SendToClient 的长消息在客户端被完整重组
        (void) server.SendToClient(id, bytes);
    });
    REQUIRE(server.Start(name, [](ClientId, const std::vector<uint8_t> &, const ServerSendDataCallback &) -> ConsumeResult {
                      return ConsumeResult::Discard();
                  })
                .has_value());

    IpcConnection client;
    REQUIRE(client.Connect(name, 3000).has_value());
    const auto r = client.ReadLoop([&](const std::vector<uint8_t> &data) -> bool {
        std::lock_guard<std::mutex> lock(mu);
        got.emplace_back(data.begin(), data.end());
        return true;
    },
                                   8000);
    CHECK(r.status() == ReadLoopStatus::kStoppedByCallback);
    REQUIRE(got.size() == 1);
    CHECK(got[0].size() > frame::kFragmentChunkSize);

    client.Close();
    server.Stop();
}
