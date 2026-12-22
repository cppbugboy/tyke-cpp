/**
 * @file tyke_export.h
 * @brief 动态库导出/导入宏定义。根据编译配置自动选择TYKE_API的导出或导入属性。
 * @author Nick
 * @date 2026/04/19
 */

#pragma once

#if defined(_WIN32) || defined(__CYGWIN__)
    /// @brief Windows平台：在构建DLL时定义TYKE_BUILDING_DLL以导出符号
    #ifdef TYKE_BUILDING_DLL
        #define TYKE_API __declspec(dllexport)
    /// @brief Windows平台：在使用DLL时定义TYKE_USING_DLL以导入符号
    #elif defined(TYKE_USING_DLL)
        #define TYKE_API __declspec(dllimport)
    /// @brief 静态链接时TYKE_API为空（无需导出/导入）
    #else
        #define TYKE_API
    #endif
#else
    #if __GNUC__ >= 4
        #define TYKE_API __attribute__((visibility("default")))
    #else
        #define TYKE_API
    #endif
#endif
