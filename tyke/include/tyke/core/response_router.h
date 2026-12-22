/**
 * @file response_router.h
 * @brief 响应路由器声明。继承RouterBase，管理响应路由表。
 * @author Nick
 * @date 2026/04/19
 */

#pragma once

#include "tyke/common/tyke_export.h"

#include "tyke/core/router_base.h"
#include "tyke/core/response_router_group.h"

namespace tyke
{
    /** @brief 响应路由器。管理响应路由表，支持分组路由和过滤器链。 */
    class TYKE_API ResponseRouter : public RouterBase<ResponseRouterGroup>
    {
        friend class RouterBase<ResponseRouterGroup>;

    public:
        ResponseRouter() : RouterBase<ResponseRouterGroup>()
        {
        }

        ~ResponseRouter() = default;
    };

    /** @brief 获取全局响应路由器单例。 */
    inline ResponseRouter &GetGlobalResponseRouter()
    {
        // 故意泄漏（其它子系统单例同理），避免退出阶段析构顺序问题。
        static ResponseRouter *instance = new ResponseRouter();
        return *instance;
    }
} // namespace tyke
