/**
 * @file request_stub.cpp
 * @brief 请求存根实现。管理异步请求的回调函数、Future 对象及超时清理逻辑。
 *
 * 维护两组 UUID 映射：
 * - Future 映射：uuid -> promise<Response>，用于 SendAsyncWithFuture 模式
 * - Func 映射：uuid -> function<void(Response)>，用于 SendAsyncWithFunc 模式
 *
 * 每组映射配有独立的过期时间表，由框架的时间轮周期性触发 CleanupExpired 清理。
 *
 * @author Nick
 * @date 2026/04/19
 */

#include "tyke/core/request_stub.h"

#include <mutex>
#include <unordered_map>
#include <utility>
#include <vector>

#include "tyke/common/log_def.h"
#include "tyke/component/timing_wheel.h"
#include "tyke/core/response.h"

namespace tyke::stub
{
    namespace
    {
        /// @brief 带归属信息的 future 条目
        struct FutureEntry
        {
            std::promise<Response> promise;
            StubOwner owner = kNoOwner;
        };

        /// @brief 带归属信息的回调条目
        struct FuncEntry
        {
            std::function<void(const Response &)> func;
            StubOwner owner = kNoOwner;
        };

        std::unordered_map<std::string, FutureEntry> uuid_future_map_;
        std::mutex uuid_future_map_mutex_;
        std::unordered_map<std::string, std::chrono::steady_clock::time_point> uuid_future_expire_map_;
        std::mutex uuid_future_expire_map_mutex_;

        std::unordered_map<std::string, FuncEntry> uuid_func_map_;
        std::mutex uuid_func_map_mutex_;
        std::unordered_map<std::string, std::chrono::steady_clock::time_point> uuid_func_expire_map_;
        std::mutex uuid_func_expire_map_mutex_;

        /// @brief 一次 set_value 的封装：把"已超时/已断开"的响应交给等待方。
        void FulfillWithStatus(std::promise<Response> &promise, const std::string &uuid, const StatusCode status,
                               const char *reason)
        {
            Response resp;
            resp.SetResult(status, reason);
            resp.SetMsgUuid(uuid);
            try
            {
                promise.set_value(std::move(resp));
            }
            catch (const std::future_error &e)
            {
                LOG_WARN("promise set_value failed, uuid={}, error={}", uuid, e.what());
            }
        }
    } // namespace

    /**
     * @brief 注册 Future 条目。
     *
     * @param uuid 消息 UUID
     * @param promise 待设置的 promise（会被 move）
     * @param timeout_ms 超时时间（毫秒）
     * @param owner 归属，kNoOwner 表示进程级、不随连接断开回收
     */
    void AddFuture(const std::string &uuid, std::promise<Response> &promise, const uint32_t timeout_ms,
                   const StubOwner owner)
    {
        {
            std::lock_guard<std::mutex> lock(uuid_future_map_mutex_);
            uuid_future_map_[uuid] = FutureEntry{std::move(promise), owner};
        }
        {
            std::lock_guard<std::mutex> lock(uuid_future_expire_map_mutex_);
            uuid_future_expire_map_[uuid] = std::chrono::steady_clock::now() +
                                            std::chrono::milliseconds(timeout_ms);
        }
        LOG_DEBUG("Future entry added, uuid={}, timeout={}ms, owner={}", uuid, timeout_ms, owner);
    }

    /**
     * @brief 设置 Future 结果并向等待者通知。
     *
     * 根据响应的 msg_uuid 查找对应的 promise 并调用 set_value。
     * 同时清除过期时间条目。
     *
     * @note promise.set_value 可能抛出 future_error（promise 已设置），捕获并记录警告。
     */
    void SetFuture(Response response)
    {
        std::promise<Response> extracted_promise;
        bool found = false;
        {
            std::lock_guard<std::mutex> lock(uuid_future_map_mutex_);
            if (const auto it = uuid_future_map_.find(response.GetMsgUuid()); it != uuid_future_map_.end())
            {
                extracted_promise = std::move(it->second.promise);
                uuid_future_map_.erase(it);
                found = true;
                LOG_DEBUG("Future result set, uuid={}", response.GetMsgUuid());
            }
            else
            {
                LOG_WARN("Future entry not found for response, uuid={}", response.GetMsgUuid());
            }
        }
        if (found)
        {
            {
                std::lock_guard<std::mutex> lock(uuid_future_expire_map_mutex_);
                uuid_future_expire_map_.erase(response.GetMsgUuid());
            }
            try
            {
                extracted_promise.set_value(std::move(response));
            }
            catch (const std::future_error &e)
            {
                LOG_WARN("SetFuture promise already satisfied, uuid={}, error={}", response.GetMsgUuid(), e.what());
            }
        }
    }

    /** @brief 强制删除 Future 条目（同时清除映射和过期时间）。 */
    void DeleteFuture(const std::string &uuid)
    {
        {
            std::lock_guard<std::mutex> lock(uuid_future_map_mutex_);
            uuid_future_map_.erase(uuid);
        }
        {
            std::lock_guard<std::mutex> lock(uuid_future_expire_map_mutex_);
            uuid_future_expire_map_.erase(uuid);
        }
        LOG_DEBUG("Future entry deleted, uuid={}", uuid);
    }

    /**
     * @brief 清理过期的 Future 条目。
     *
     * 遍历过期时间表，对每个过期条目：提取 promise 并设置为超时响应，
     * 然后从两个映射表中移除。
     */
    void CleanupExpiredFutures()
    {
        const auto now = std::chrono::steady_clock::now();
        std::vector<std::string> expired_uuids;
        {
            std::lock_guard<std::mutex> lock(uuid_future_expire_map_mutex_);
            for (const auto &[uuid, expire_time] : uuid_future_expire_map_)
            {
                if (now >= expire_time)
                {
                    expired_uuids.push_back(uuid);
                }
            }
        }
        for (const auto &uuid : expired_uuids)
        {
            std::promise<Response> extracted_promise;
            bool found = false;
            {
                std::lock_guard<std::mutex> lock(uuid_future_map_mutex_);
                if (const auto it = uuid_future_map_.find(uuid); it != uuid_future_map_.end())
                {
                    extracted_promise = std::move(it->second.promise);
                    uuid_future_map_.erase(it);
                    found = true;
                }
            }
            {
                std::lock_guard<std::mutex> lock(uuid_future_expire_map_mutex_);
                uuid_future_expire_map_.erase(uuid);
            }
            if (found)
            {
                FulfillWithStatus(extracted_promise, uuid, StatusCode::kTimeout, "future timeout");
                LOG_WARN("Expired future cleaned up, uuid={}", uuid);
            }
        }
    }

    /**
     * @brief 注册回调函数条目。
     *
     * @param msg_uuid 消息 UUID
     * @param func 响应回调函数
     * @param timeout_ms 超时时间（毫秒）
     * @param owner 归属
     */
    void AddFunc(const std::string &msg_uuid, const std::function<void(const Response &)> &func,
                 const uint32_t timeout_ms, const StubOwner owner)
    {
        {
            std::lock_guard<std::mutex> lock(uuid_func_map_mutex_);
            uuid_func_map_[msg_uuid] = FuncEntry{func, owner};
        }
        {
            std::lock_guard<std::mutex> lock(uuid_func_expire_map_mutex_);
            uuid_func_expire_map_[msg_uuid] = std::chrono::steady_clock::now() +
                                              std::chrono::milliseconds(timeout_ms);
        }
        LOG_DEBUG("Callback entry added, uuid={}, timeout={}ms, owner={}", msg_uuid, timeout_ms, owner);
    }

    /**
     * @brief 执行已注册的回调函数。
     *
     * 根据响应的 msg_uuid 查找对应的回调并执行，然后清除条目。
     */
    void ExecFunc(const Response &response)
    {
        std::function<void(const Response &)> extracted_func;
        bool found = false;
        {
            std::lock_guard<std::mutex> lock(uuid_func_map_mutex_);
            if (const auto it = uuid_func_map_.find(response.GetMsgUuid()); it != uuid_func_map_.end())
            {
                extracted_func = it->second.func;
                uuid_func_map_.erase(it);
                found = true;
            }
            else
            {
                LOG_WARN("Callback entry not found for response, uuid={}", response.GetMsgUuid());
            }
        }
        if (found)
        {
            {
                std::lock_guard<std::mutex> lock(uuid_func_expire_map_mutex_);
                uuid_func_expire_map_.erase(response.GetMsgUuid());
            }
            LOG_DEBUG("Executing callback for response, uuid={}", response.GetMsgUuid());
            try
            {
                extracted_func(response);
            }
            catch (const std::exception &e)
            {
                LOG_ERROR("Stub callback threw: uuid={}, error={}", response.GetMsgUuid(), e.what());
            }
            catch (...)
            {
                LOG_ERROR("Stub callback threw unknown exception: uuid={}", response.GetMsgUuid());
            }
        }
    }

    /** @brief 强制删除回调函数条目。 */
    void DeleteFunc(const std::string &msg_uuid)
    {
        {
            std::lock_guard<std::mutex> lock(uuid_func_map_mutex_);
            uuid_func_map_.erase(msg_uuid);
        }
        {
            std::lock_guard<std::mutex> lock(uuid_func_expire_map_mutex_);
            uuid_func_expire_map_.erase(msg_uuid);
        }
        LOG_DEBUG("Callback entry deleted, uuid={}", msg_uuid);
    }

    /** @brief 清理过期的回调函数条目。
     * 过期时必须**用超时响应调用一次回调**，不能静默删除。
     */
    void CleanupExpiredFuncs()
    {
        const auto now = std::chrono::steady_clock::now();
        std::vector<std::string> expired_uuids;
        {
            std::lock_guard<std::mutex> lock(uuid_func_expire_map_mutex_);
            for (const auto &[uuid, expire_time] : uuid_func_expire_map_)
            {
                if (now >= expire_time)
                {
                    expired_uuids.push_back(uuid);
                }
            }
        }
        for (const auto &uuid : expired_uuids)
        {
            std::function<void(const Response &)> extracted_func;
            bool found = false;
            {
                std::lock_guard<std::mutex> lock(uuid_func_map_mutex_);
                if (const auto it = uuid_func_map_.find(uuid); it != uuid_func_map_.end())
                {
                    extracted_func = it->second.func;
                    uuid_func_map_.erase(it);
                    found = true;
                }
            }
            {
                std::lock_guard<std::mutex> lock(uuid_func_expire_map_mutex_);
                uuid_func_expire_map_.erase(uuid);
            }
            if (!found)
            {
                continue;
            }
            LOG_WARN("Expired callback cleaned up, notifying with timeout, uuid={}", uuid);
            if (extracted_func)
            {
                Response timeout_response;
                timeout_response.SetMsgUuid(uuid);
                timeout_response.SetResult(StatusCode::kTimeout, "func callback timeout");
                try
                {
                    extracted_func(timeout_response);
                }
                catch (const std::exception &e)
                {
                    LOG_ERROR("Expired callback threw: uuid={}, error={}", uuid, e.what());
                }
                catch (...)
                {
                    LOG_ERROR("Expired callback threw unknown exception: uuid={}", uuid);
                }
            }
        }
    }

    /**
     * @brief 批量回收某个归属下的全部 stub 条目
     *
     * 实现要点：
     * 1. 收集要删的 uuid 时**只持有一把锁**，删除动作在锁外做——否则两个
     *    映射表交替加锁会与其它的 SetFuture/ExecFunc 形成锁序冲突；
     * 2. future 条目回收时必须 set_value（kPeerDisconnected），否则等待方
     *    `future.get()` 会永久阻塞——这比泄漏更糟；
     * 3. func 条目直接删除（回调的语义是"响应到达时执行"，不会有人等它）。
     */
    size_t DeleteByOwner(const StubOwner owner)
    {
        if (owner == kNoOwner)
        {
            // kNoOwner 是"进程级条目"的约定，不允许按它批量清理，
            // 否则一次误调就会把全局条目全清掉。
            LOG_WARN("DeleteByOwner called with kNoOwner, ignored");
            return 0;
        }

        std::vector<std::pair<std::string, std::promise<Response>>> futures;
        std::vector<std::string> funcs;
        {
            std::lock_guard<std::mutex> lock(uuid_future_map_mutex_);
            for (auto it = uuid_future_map_.begin(); it != uuid_future_map_.end();)
            {
                if (it->second.owner == owner)
                {
                    futures.emplace_back(it->first, std::move(it->second.promise));
                    it = uuid_future_map_.erase(it);
                }
                else
                {
                    ++it;
                }
            }
        }
        {
            std::lock_guard<std::mutex> lock(uuid_func_map_mutex_);
            for (auto it = uuid_func_map_.begin(); it != uuid_func_map_.end();)
            {
                if (it->second.owner == owner)
                {
                    funcs.push_back(it->first);
                    it = uuid_func_map_.erase(it);
                }
                else
                {
                    ++it;
                }
            }
        }

        if (!futures.empty())
        {
            std::lock_guard<std::mutex> lock(uuid_future_expire_map_mutex_);
            for (const auto &[uuid, promise] : futures)
            {
                uuid_future_expire_map_.erase(uuid);
            }
        }
        if (!funcs.empty())
        {
            std::lock_guard<std::mutex> lock(uuid_func_expire_map_mutex_);
            for (const auto &uuid : funcs)
            {
                uuid_func_expire_map_.erase(uuid);
            }
        }

        for (auto &[uuid, promise] : futures)
        {
            FulfillWithStatus(promise, uuid, StatusCode::kPeerDisconnected, "peer disconnected");
        }

        const auto total = futures.size() + funcs.size();
        if (total > 0)
        {
            LOG_INFO("Stub entries reclaimed by owner={}, count={} (futures={}, funcs={})", owner, total,
                     futures.size(), funcs.size());
        }
        return total;
    }

    /** @brief 当前 stub 条目总数（诊断/测试用）。 */
    size_t PendingCount()
    {
        size_t total = 0;
        {
            std::lock_guard<std::mutex> lock(uuid_future_map_mutex_);
            total += uuid_future_map_.size();
        }
        {
            std::lock_guard<std::mutex> lock(uuid_func_map_mutex_);
            total += uuid_func_map_.size();
        }
        return total;
    }

    /** @brief 某个归属下的 stub 条目数（诊断/测试用）。 */
    size_t PendingCountByOwner(const StubOwner owner)
    {
        size_t total = 0;
        {
            std::lock_guard<std::mutex> lock(uuid_future_map_mutex_);
            for (const auto &[uuid, entry] : uuid_future_map_)
            {
                if (entry.owner == owner)
                {
                    ++total;
                }
            }
        }
        {
            std::lock_guard<std::mutex> lock(uuid_func_map_mutex_);
            for (const auto &[uuid, entry] : uuid_func_map_)
            {
                if (entry.owner == owner)
                {
                    ++total;
                }
            }
        }
        return total;
    }
} // namespace tyke::stub
