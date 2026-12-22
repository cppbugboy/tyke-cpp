/**
 * @file connection_pool.cpp
 * @brief IPC 连接池实现。管理到指定服务端的连接复用，支持最大连接数限制、空闲连接复用、健康检查和优雅关闭。
 *
 * 核心流程：
 * - Acquire：从 idle 队列取连接 -> 创建新连接（不超过 max） -> 阻塞等待归还
 * - Release：归还健康连接到 idle 队列，或标记重连/销毁
 * - CleanupLoop：周期性回收超时空闲连接，并把空闲数补足到 min_idle
 *
 * @author Nick
 * @date 2026/04/20
 */

#include "tyke/ipc/connection_pool.h"

#include <algorithm>

#include "tyke/common/log_def.h"

namespace tyke
{
    /** @brief PooledConnection 自定义删除器：优先归还到仍存活的池，否则直接销毁。 */
    void ConnectionDeleter::operator()(IpcConnection *conn) const
    {
        if (!conn)
        {
            return;
        }
        // 工厂池：keep_alive 持有池的强引用，即使工厂已 RemovePool/Shutdown，
        // 池对象也一定活着，可以安全归还。栈上池：keep_alive 为空，按下述
        // 约定"池必须晚于连接析构"，直接还给 pool 指针；指针为空则销毁。
        if (keep_alive)
        {
            keep_alive->Release(conn);
            return;
        }
        if (pool)
        {
            pool->Release(conn);
            return;
        }
        delete conn;
    }

    /**
     * @brief 构造连接池。
     */
    ConnectionPool::ConnectionPool(const std::string_view server_uuid, const ConnectionPoolConfig &config)
        : server_uuid_(server_uuid), config_(config)
    {
        LOG_INFO("Connection pool created, server={}, max={}, min_idle={}, idle_timeout={}ms",
                 server_uuid_, config_.max_connections, config_.min_idle_connections, config_.idle_timeout_ms);
        // idle_timeout_ms == 0 表示"不回收"，此时不起线程，省一个常驻线程。
        if (config_.idle_timeout_ms > 0)
        {
            cleanup_thread_ = std::thread(&ConnectionPool::CleanupLoop, this);
        }
    }

    /** @brief 析构时停止池。 */
    ConnectionPool::~ConnectionPool()
    {
        Stop();
    }

    /**
     * @brief 从池中获取一个连接。
     *
     * 获取顺序：
     * 1. 从 idle 队列取连接（若有效则返回，无效则销毁）
     * 2. 若未达最大连接数，创建新连接
     * 3. 若已达上限，阻塞等待（最长 acquire_timeout_ms）直到有连接归还
     *
     * @return PooledConnection（RAII 包装，析构时自动归还）或错误。
     *
     * @note 在锁内递增 total_connections_ 预留配额，避免"检查-创建" TOCTOU 竞态。
     */
    TResult<PooledConnection> ConnectionPool::Acquire()
    {
        std::unique_lock<std::mutex> lock(mutex_);

        if (stopped_.load(std::memory_order_acquire))
        {
            return Status::Err("connection pool is stopped");
        }

        while (true)
        {
            // 1. 尝试从 idle 队列获取（idle 连接已计入 total_connections_）
            while (!connections_vec_.empty())
            {
                auto entry = std::move(connections_vec_.back());
                connections_vec_.pop_back();
                lock.unlock();

                if (entry.conn && entry.conn->IsValid())
                {
                    IpcConnection *raw = entry.conn.release();
                    auto keep_alive    = self_weak_.lock();
                    return TResult<PooledConnection>::Ok(PooledConnection(raw, ConnectionDeleter{this, std::move(keep_alive)}));
                }

                LOG_WARN("Idle connection invalid, destroying, server={}", server_uuid_);
                entry.conn.reset();
                total_connections_.fetch_sub(1, std::memory_order_relaxed);
                lock.lock();
            }

            // 2. 检查是否可创建新连接（锁内递增预留配额）
            if (config_.max_connections == 0 ||
                total_connections_.load(std::memory_order_relaxed) < config_.max_connections)
            {
                total_connections_.fetch_add(1, std::memory_order_relaxed);
                lock.unlock();

                IpcConnection *conn = CreateConnection();
                if (conn)
                {
                    auto keep_alive = self_weak_.lock();
                    return TResult<PooledConnection>::Ok(PooledConnection(conn, ConnectionDeleter{this, std::move(keep_alive)}));
                }
                // 创建失败，归还配额
                lock.lock();
                total_connections_.fetch_sub(1, std::memory_order_relaxed);
                return Status::Err("failed to create connection for pool");
            }

            // 3. 达到上限，等待归还或停止
            if (!acquire_cv_.wait_for(lock, std::chrono::milliseconds(config_.acquire_timeout_ms),
                                      [this] {
                                          return stopped_.load(std::memory_order_acquire) ||
                                                 !connections_vec_.empty() ||
                                                 total_connections_.load(std::memory_order_relaxed) <
                                                     config_.max_connections;
                                      }))
            {
                return Status::Err(
                    "connection pool exhausted, max=" + std::to_string(config_.max_connections));
            }

            if (stopped_.load(std::memory_order_acquire))
            {
                return Status::Err("connection pool is stopped");
            }
        }
    }

    /**
     * @brief 归还连接到池。
     *
     * @param conn 连接指针（接管所有权）
     * @param should_reconnect 若为 true 或连接无效，销毁连接而非归还到 idle 队列
     */
    void ConnectionPool::Release(IpcConnection *conn, bool should_reconnect)
    {
        if (!conn)
            return;

        std::lock_guard<std::mutex> lock(mutex_);

        std::unique_ptr<IpcConnection> guard(conn);

        if (stopped_.load(std::memory_order_acquire))
        {
            total_connections_.fetch_sub(1, std::memory_order_relaxed);
            return;
        }

        if (should_reconnect || !conn->IsValid())
        {
            LOG_WARN("Releasing broken connection, reconnecting, server={}", server_uuid_);
            total_connections_.fetch_sub(1, std::memory_order_relaxed);
        }
        else
        {
            // 记录进入空闲队列的时刻，供 CleanupLoop 判定超时。
            connections_vec_.push_back(IdleEntry{std::move(guard), std::chrono::steady_clock::now()});
            LOG_DEBUG("Released connection to pool, server={}", server_uuid_);
        }

        acquire_cv_.notify_one();
    }

    const std::string &ConnectionPool::GetServerUuid() const
    {
        return server_uuid_;
    }

    /**
     * @brief 空闲回收线程
     *
     * 周期按 `idle_timeout_ms / 2` 扫描（采样两次超时时间，避免刚好在边界上
     * 漏掉一条），做两件事：
     *   1. 关闭空闲超过 `idle_timeout_ms` 的连接；
     *   2. 若空闲数低于 `min_idle_connections`，补足到该值。
     *
     * 与 Go 侧 `connection_pool.go` 的 `cleanupIdleConnections` 语义对齐。
     */
    void ConnectionPool::CleanupLoop()
    {
        const auto interval = std::chrono::milliseconds(
            std::max<uint32_t>(100, config_.idle_timeout_ms / 2));
        const auto idle_timeout = std::chrono::milliseconds(config_.idle_timeout_ms);

        std::unique_lock<std::mutex> lock(mutex_);
        while (!stopped_.load(std::memory_order_acquire))
        {
            // 等待一个扫描周期，或 stop 通知（用 wait_for 而非 sleep，
            // 保证 Stop() 能立刻打断，不用等满一个周期）。
            cleanup_cv_.wait_for(lock, interval, [this] {
                return stopped_.load(std::memory_order_acquire);
            });
            if (stopped_.load(std::memory_order_acquire))
                break;

            // 1. 回收超时空闲连接
            const auto now   = std::chrono::steady_clock::now();
            size_t reclaimed = 0;
            for (auto it = connections_vec_.begin(); it != connections_vec_.end();)
            {
                if (now - it->idle_since >= idle_timeout)
                {
                    // 在锁内 Close 是安全的：IpcConnection::Close 只操作自己的
                    // fd，不回调本池。
                    if (it->conn)
                        it->conn->Close();
                    it = connections_vec_.erase(it);
                    total_connections_.fetch_sub(1, std::memory_order_relaxed);
                    ++reclaimed;
                }
                else
                {
                    ++it;
                }
            }
            if (reclaimed > 0)
            {
                LOG_DEBUG("Reclaimed {} idle connections, server={}", reclaimed, server_uuid_);
                acquire_cv_.notify_all();
            }

            // 2. 补足 min_idle
            while (connections_vec_.size() < config_.min_idle_connections)
            {
                if (config_.max_connections != 0 &&
                    total_connections_.load(std::memory_order_relaxed) >= config_.max_connections)
                {
                    break;
                }
                total_connections_.fetch_add(1, std::memory_order_relaxed);
                lock.unlock();
                IpcConnection *conn = CreateConnection();
                lock.lock();
                if (!conn)
                {
                    total_connections_.fetch_sub(1, std::memory_order_relaxed);
                    break;
                }
                connections_vec_.push_back(IdleEntry{
                    std::unique_ptr<IpcConnection>(conn), std::chrono::steady_clock::now()});
                acquire_cv_.notify_one();
            }
        }
    }

    /** @brief 停止连接池：唤醒所有等待者，关闭并清空所有连接。 */
    void ConnectionPool::Stop()
    {
        if (stopped_.exchange(true, std::memory_order_acq_rel))
            return;

        acquire_cv_.notify_all();
        cleanup_cv_.notify_all();
        if (cleanup_thread_.joinable())
        {
            cleanup_thread_.join();
        }

        std::lock_guard<std::mutex> lock(mutex_);
        for (auto &entry : connections_vec_)
        {
            if (entry.conn)
                entry.conn->Close();
        }
        connections_vec_.clear();
        total_connections_.store(0, std::memory_order_relaxed);
    }

    /**
     * @brief 创建并连接到服务端的新连接。
     *
     * @note total_connections_ 的递增已由调用方在锁内完成（预留配额），此处不重复递增。
     * @return 成功返回连接裸指针（调用方接管所有权），失败返回 nullptr。
     */
    IpcConnection *ConnectionPool::CreateConnection()
    {
        auto conn = std::make_unique<IpcConnection>();
        if (auto result = conn->Connect(server_uuid_, config_.connect_timeout_ms, config_.rw_timeout_ms); !result)
        {
            LOG_ERROR("Failed to connect new connection, server={}, error={}", server_uuid_, result.error());
            return nullptr;
        }
        LOG_DEBUG("Created and connected new connection, server={}", server_uuid_);
        return conn.release();
    }
} // namespace tyke
