cmake_minimum_required(VERSION 3.16)

# 版本号单一来源：顶层 CMakeLists.txt 的 `project(tyke-cpp VERSION x.y.z)`。
# 本子目录**不重复声明** project()——两处各写一份 VERSION 时它们必然漂移，
# 而安装在 lib/cmake/tyke 里的 tykeConfigVersion.cmake 只认一处。
#
# 若单独构建本目录（没有父 project），下面的 PROJECT_VERSION 会为空；
# 这是刻意不支持的用法：tyke 子目录依赖 ../third_party 的布局。

# L1：线程库是硬依赖，必须在配置阶段就解析出来并找到。
#
# 用 CMake 的 Threads 模块而不是脚本里注入 -pthread：前者是"可移植的线程
# 使用契约"，会随导出目标一起传播给使用方；后者只对当前构建生效。
find_package(Threads REQUIRED)

# GNUInstallDirs 必须在目标定义之前引入：target_include_directories 的
# INSTALL_INTERFACE、install() 与 pkg-config 生成都引用它的变量，三处必须
# 来自同一组 CMAKE_INSTALL_INCLUDEDIR / CMAKE_INSTALL_LIBDIR。
include(GNUInstallDirs)

# R5 重构：显式源文件列表（不用 GLOB_RECURSE——新增文件不触发重新配置），
# 平台相关源文件按 CMAKE_SYSTEM_NAME 条件编译，强制平台隔离。
set(TYKE_CORE_SOURCES
        src/tyke/common/result.cpp
        src/tyke/common/tyke_utils.cpp
        src/tyke/component/context.cpp
        src/tyke/component/thread_pool.cpp
        src/tyke/component/timing_wheel.cpp
        src/tyke/core/context_factory.cpp
        src/tyke/core/data_handler.cpp
        src/tyke/core/data_proc.cpp
        src/tyke/core/dispatcher.cpp
        src/tyke/core/error_mapping.cpp
        src/tyke/core/framework.cpp
        src/tyke/core/log_config.cpp
        src/tyke/core/metrics.cpp
        src/tyke/core/request.cpp
        src/tyke/core/request_metadata.cpp
        src/tyke/core/request_stub.cpp
        src/tyke/core/response.cpp
        src/tyke/core/response_metadata.cpp
        src/tyke/core/transceiver.cpp
        src/tyke/ipc/connection_pool.cpp
        src/tyke/ipc/connection_pool_factory.cpp
        src/tyke/ipc/ipc_client.cpp
        src/tyke/ipc/ipc_transport_hook.cpp
        src/tyke/ipc/ipc_budget.cpp
        src/tyke/protocol/frame.cpp
        src/tyke/protocol/frame_consumer.cpp
        src/tyke/ipc/ipc_server.cpp
        src/tyke/ipc/read_loop_result.cpp
)

if (WIN32)
    list(APPEND TYKE_CORE_SOURCES
            src/tyke/ipc/ipc_platform_win.cpp
            src/tyke/ipc/ipc_platform_win_afunix.cpp)
elseif (CMAKE_SYSTEM_NAME STREQUAL "Linux")
    # ipc_platform_linux.cpp 是 Linux epoll + 抽象命名空间套接字实现，只在
    # Linux 上成立；其它 POSIX 系统（macOS/BSD）没有 epoll/eventfd，不能
    # 复用该源文件。有意支持的平台目前是 Windows 与 Linux，新平台需要新增
    # 独立后端（例如 kqueue）后再在这里显式列出。
    list(APPEND TYKE_CORE_SOURCES src/tyke/ipc/ipc_platform_linux.cpp)
else ()
    message(FATAL_ERROR
            "Unsupported platform for tyke IPC: ${CMAKE_SYSTEM_NAME}. "
            "Supported platforms: Windows (AF_UNIX / named pipe), Linux (epoll).")
endif ()

# 内部头（ipc_internal_platform.h / ipc_dispatch_queue.h 在 include/tyke/ipc/，
# protocol/frame_pipeline.h 在 include/tyke/protocol/）与公开头放在同一棵树里，
# 由下面的安装规则排除，使用方看不到它们。

# ---------------------------------------------------------------------------
# 把 tyke 做成可独立使用的三方库
#
# 约定：
#   1. 公开头文件依赖 spdlog / nlohmann，这些头文件必须随
#      tyke 一起 install，否则 find_package(tyke) 的使用方无法编译。
#   2. 提供 tykeConfig.cmake，使用方可用 find_package(tyke CONFIG)；
#      add_subdirectory 与 find_package 两种接入方式导出同一个 target 名
#      tyke::tyke。
#   3. 所有路径以 CMAKE_CURRENT_SOURCE_DIR 为基准，被 add_subdirectory
#      引入时不会指向宿主工程根目录。
#   4. 第三方 lib 目录只在构建期使用，不作为 PUBLIC 依赖传播给使用方。
# ---------------------------------------------------------------------------
set(TYKE_THIRD_PARTY_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/include")
get_filename_component(TYKE_THIRD_PARTY_INCLUDE_DIR "${TYKE_THIRD_PARTY_INCLUDE_DIR}" ABSOLUTE)

# 公开头文件所依赖的第三方头文件目录：必须随 tyke 一起安装，否则使用方无法编译。
set(TYKE_PUBLIC_THIRD_PARTY_HEADERS
        "${TYKE_THIRD_PARTY_INCLUDE_DIR}/spdlog"
        "${TYKE_THIRD_PARTY_INCLUDE_DIR}/fmt"
        "${TYKE_THIRD_PARTY_INCLUDE_DIR}/nlohmann"
)

# 单/双库目标共用配置函数，避免 BUILD_BOTH_LIBS 分支的重复。
function (tyke_configure_target target_name lib_type)
    add_library(${target_name} ${lib_type} ${TYKE_CORE_SOURCES})
    target_include_directories(${target_name}
            PUBLIC
            $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
            $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>
            # 公开头文件（log_def.h / metadata_base.h / tyke_def.h）需要 spdlog、
            # nlohmann 的头文件，使用方必须能看到它们。
            $<BUILD_INTERFACE:${TYKE_THIRD_PARTY_INCLUDE_DIR}>
            PRIVATE
            ${TYKE_THIRD_PARTY_INCLUDE_DIR}
    )
    # FMT_HEADER_ONLY 只在**构建 tyke 自己**时需要：它让 spdlog 使用头文件版
    # fmt（不需要链接 libfmt）。这属于 tyke 的构建细节，不是使用契约。
    #
    # 曾经的 PUBLIC 传播会污染宿主：宿主若自己链接了**编译版** fmt，同时又在
    # 编译期被定义 FMT_HEADER_ONLY，fmt 会同时以 inline 定义和外部符号存在，
    # 出现 ODR 冲突（链接错误或行为未定义）。改成 PRIVATE 后，宿主的编译选项
    # 不受影响。
    #
    # 注意：spdlog/fmt/fmt.h 在 `!SPDLOG_COMPILED_LIB && !FMT_HEADER_ONLY` 时
    # 会自己定义 FMT_HEADER_ONLY，所以**只 include spdlog 头**的宿主无需任何
    # 额外定义；本改动不会让这类宿主出问题。
    target_compile_definitions(${target_name}
            PRIVATE FMT_HEADER_ONLY
    )
    # 版本号注入：单一来源是顶层 project(VERSION)。这里同时生成
    # TYKE_VERSION_STRING，避免在头文件里手写 "1.0.0" 与 CMake 漂移。
    target_compile_definitions(${target_name}
            PUBLIC
            TYKE_VERSION_MAJOR=${PROJECT_VERSION_MAJOR}
            TYKE_VERSION_MINOR=${PROJECT_VERSION_MINOR}
            TYKE_VERSION_PATCH=${PROJECT_VERSION_PATCH}
            TYKE_VERSION_STRING="${PROJECT_VERSION}"
    )
    # 把线程库作为**使用契约**传播给消费方。
    #
    # 必须用 PUBLIC 而不是 PRIVATE：静态库不会把 libpthread 打进自己体内，
    # 使用方链接时仍会缺符号，因此使用方也需要链接 Threads::Threads。
    #
    # Threads::Threads 而不是裸 `-pthread`：它同时处理编译期（-pthread 会定义
    # _REENTRANT）与链接期，并且对 MSVC / GCC / Clang 各自给出正确写法。
    target_link_libraries(${target_name} PUBLIC Threads::Threads)
    if (WIN32)
        # AF_UNIX 走 Winsock API（socket/bind/select/recv/send）。
        target_link_libraries(${target_name} PUBLIC ws2_32)
        # AF_UNIX 从 Windows 10 1803 起可用；声明目标版本以便 winsock2.h
        # 暴露相关常量（不影响旧系统运行期回退——运行期由探测决定）。
        target_compile_definitions(${target_name} PRIVATE _WIN32_WINNT=0x0A00)
    endif ()
    # 把 C++17 作为**使用契约**传播给消费方。
    #
    # tyke 的公开头里用了 std::optional / std::string_view / inline 变量等
    # C++17 特性，因此导出的 target 必须声明所需的 C++ 标准；否则只
    # find_package + link 的使用方若默认标准更低（例如 MSVC 的 /std:c++14），
    # 编译 tyke 的头会失败。
    #
    # 用 target_compile_features(PUBLIC) 而不是 INTERFACE_COMPILE_OPTIONS 传
    # /std:c++17：前者与生成器/编译器无关，CMake 会为 MSVC/GCC/Clang 各自选出
    # 正确的开关，也不会和消费方已有的标准设置打架（取较高者）。
    target_compile_features(${target_name} PUBLIC cxx_std_17)
    if (MSVC)
        # Release 优化用生成器表达式，兼容 VS 多配置生成器（CMAKE_BUILD_TYPE 为空）。
        target_compile_options(${target_name} PRIVATE /utf-8 /W4 $<$<CONFIG:Release>:/O2>)
        # tyke 的公开头文件（metadata_base.h / request.h / response.h / tyke_def.h
        # 等）全部含中文注释，且以**无 BOM 的 UTF-8** 保存。MSVC 默认按系统代码页
        # 解析源文件，会把 UTF-8 的中文注释字节误判成标识符/字符串，报出
        # "C2059: 语法错误: namespace" 之类的错误，且报错位置往往指向被 include
        # 的第三方头。
        #
        # 因此使用方的 TU 只要 include 了 tyke 的头，也必须带 /utf-8：用
        # INTERFACE 把这个要求传给使用方（静态库与共享库都需要）。
        target_compile_options(${target_name} INTERFACE $<$<COMPILE_LANGUAGE:CXX>:/utf-8>)
    else ()
        target_compile_options(${target_name} PRIVATE -Wall -Wextra -Wpedantic
                $<$<CONFIG:Release>:-O2>)
    endif ()
    # 注意：不加全局 -fvisibility=hidden。静态库场景下它不影响符号可见性，
    # 而共享库场景下 tyke 并未在所有类/函数上标注 TYKE_API，隐藏全部符号会让
    # 共享库导出为空表（使用方链接期 "undefined symbol"）。
    set_target_properties(${target_name} PROPERTIES
            VERSION ${PROJECT_VERSION}
            # 2.0.0：公开 API 与元数据布局变化，导出类 ABI 变更，
            # SOVERSION 由 2 升到 3（见 docs/PROTOCOL-SDK-VERSIONS.md）。
            SOVERSION 3
            POSITION_INDEPENDENT_CODE ON
            CXX_STANDARD 17
            CXX_STANDARD_REQUIRED ON
            CXX_EXTENSIONS OFF
    )
endfunction ()

option(BUILD_SHARED_LIBS "Build shared libraries" OFF)
option(BUILD_BOTH_LIBS "Build both static and shared libraries" OFF)
# 关闭后不安装 third_party 头文件（使用方需自行提供 spdlog/nlohmann/expected）。
option(TYKE_INSTALL_THIRD_PARTY_HEADERS "Install bundled third-party headers" ON)

if (BUILD_BOTH_LIBS)
    tyke_configure_target(tyke_static STATIC)
    tyke_configure_target(tyke_shared SHARED)
    # 库本体标 dllexport，使用方必须标 dllimport——两侧成对才成立。
    # 用 PRIVATE/INTERFACE 分开，是为了不让使用方误把 TYKE_BUILDING_DLL 也带进去
    # （那会让使用方把头里的类当成"要导出"，链接期报重复定义）。
    target_compile_definitions(tyke_shared PRIVATE TYKE_BUILDING_DLL)
    target_compile_definitions(tyke_shared INTERFACE TYKE_USING_DLL)
    set_target_properties(tyke_static PROPERTIES
            ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib/static"
            OUTPUT_NAME tyke
    )
    set_target_properties(tyke_shared PROPERTIES
            LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib/shared"
            RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
            ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib/shared"
            OUTPUT_NAME tyke
    )
    if (WIN32)
        # Windows 的静态库与共享库导入库都是 .lib 且安装进同一个 libdir，
        # 两者同名会互相覆盖（或安装时冲突）。双库模式给它们不冲突的文件名：
        #   tyke_static.lib / tyke_shared.dll + tyke_shared.lib
        # 单库模式（BUILD_SHARED_LIBS=ON/OFF 之一）仍保持 tyke.lib / tyke.dll，
        # 旧使用方不受影响。
        set_target_properties(tyke_static PROPERTIES OUTPUT_NAME tyke_static)
        set_target_properties(tyke_shared PROPERTIES OUTPUT_NAME tyke_shared)
    endif ()
    # 双库模式的稳定 target 名：tyke::tyke_static / tyke::tyke_shared；同时
    # 保留 tyke::tyke 指向静态库（兼容旧的单 target 用法）。
    add_library(tyke::tyke_static ALIAS tyke_static)
    add_library(tyke::tyke_shared ALIAS tyke_shared)
    add_library(tyke::tyke ALIAS tyke_static)
    add_library(tyke ALIAS tyke_static)
elseif (BUILD_SHARED_LIBS)
    tyke_configure_target(tyke SHARED)
    # 同上：PRIVATE 给库本体（dllexport），INTERFACE 给使用方（dllimport）。
    target_compile_definitions(tyke PRIVATE TYKE_BUILDING_DLL)
    target_compile_definitions(tyke INTERFACE TYKE_USING_DLL)
    set_target_properties(tyke PROPERTIES
            LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib"
            RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
            OUTPUT_NAME tyke
    )
    add_library(tyke::tyke ALIAS tyke)
else ()
    tyke_configure_target(tyke STATIC)
    set_target_properties(tyke PROPERTIES
            ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/lib"
            RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
            OUTPUT_NAME tyke
    )
    add_library(tyke::tyke ALIAS tyke)
endif ()

if (BUILD_BOTH_LIBS)
    install(TARGETS tyke_static tyke_shared
            EXPORT tykeTargets
            ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
            LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
            RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    )
else ()
    install(TARGETS tyke
            EXPORT tykeTargets
            ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
            LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
            RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
    )
endif ()

# 公开头文件。私有头（见上面的 TYKE_PRIVATE_HEADERS）不随安装导出——
# 它们是平台实现的细节，使用方不应依赖。
install(DIRECTORY include/
        DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
        FILES_MATCHING PATTERN "*.h" PATTERN "*.hpp"
        PATTERN "ipc_internal_platform.h" EXCLUDE
        PATTERN "ipc_dispatch_queue.h" EXCLUDE
        PATTERN "ipc_budget.h" EXCLUDE
        PATTERN "frame_pipeline.h" EXCLUDE
)

# 随包安装公开头文件所需的第三方头文件（spdlog/fmt/nlohmann），
# 这样使用方 find_package(tyke) 后无需另配依赖即可编译。
if (TYKE_INSTALL_THIRD_PARTY_HEADERS)
    foreach (dir ${TYKE_PUBLIC_THIRD_PARTY_HEADERS})
        if (IS_DIRECTORY "${dir}")
            install(DIRECTORY "${dir}"
                    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
                    FILES_MATCHING PATTERN "*.h" PATTERN "*.hpp" PATTERN "*.inl")
        else ()
            message(WARNING "tyke: third-party header dir not found: ${dir}")
        endif ()
    endforeach ()
endif ()

install(EXPORT tykeTargets
        FILE tykeTargets.cmake
        NAMESPACE tyke::
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/tyke
)

# find_package(tyke CONFIG) 的入口文件 + 版本文件。
include(CMakePackageConfigHelpers)

write_basic_package_version_file(
        "${CMAKE_CURRENT_BINARY_DIR}/tykeConfigVersion.cmake"
        VERSION ${PROJECT_VERSION}
        COMPATIBILITY SameMajorVersion
)

configure_package_config_file(
        "${CMAKE_CURRENT_SOURCE_DIR}/cmake/tykeConfig.cmake.in"
        "${CMAKE_CURRENT_BINARY_DIR}/tykeConfig.cmake"
        INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/tyke
        # PATH_VARS 必须声明，否则模板里的 @PACKAGE_CMAKE_INSTALL_INCLUDEDIR@
        # 会被替换成空串，使用方拿到的 TYKE_INCLUDE_DIR 就是空路径，
        # set_and_check 直接 FATAL_ERROR（T6 自测时踩到过）。
        PATH_VARS CMAKE_INSTALL_INCLUDEDIR CMAKE_INSTALL_LIBDIR
)

install(FILES
        "${CMAKE_CURRENT_BINARY_DIR}/tykeConfig.cmake"
        "${CMAKE_CURRENT_BINARY_DIR}/tykeConfigVersion.cmake"
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/tyke
)

# pkg-config 描述文件：给不走 CMake 的使用方（Makefile / 手写编译命令）用。
#
# Libs.private 必须补上线程库：tyke 的静态库不会把 pthread/winpthread 打进
# 自己体内，使用方在 `pkg-config --libs --static tyke` 时必须能拿到它，
# 否则链接期缺符号（消费方通常无从得知这是 tyke 的依赖）。
#
# 只在非 MSVC 的平台上补：Windows 的 MSVC 没有独立的 pthread 库，
# 写上去反而会让使用方去链接一个不存在的 -lpthread。
set(TYKE_PC_LIBS_PRIVATE "")
if (NOT MSVC)
    set(TYKE_PC_LIBS_PRIVATE "-pthread")
endif ()

# pkg-config 描述文件必须可随安装前缀整体迁移：前缀改为相对 ${pcfiledir}
# 计算（安装目录固定为 <libdir>/pkgconfig），libdir/includedir 沿用同一组
# GNUInstallDirs 变量；若用户把相应目录配成绝对路径则原样使用。
# 用假想前缀求 <prefix>/<libdir>/pkgconfig 到 <prefix> 的相对层数，避免
# 依赖 CMAKE_INSTALL_PREFIX 或把绝对路径拼到 ${prefix} 后面。
set(_tyke_pc_fake_prefix "/__tyke_install_prefix__")
file(RELATIVE_PATH TYKE_PC_PREFIX_REL
        "${_tyke_pc_fake_prefix}/${CMAKE_INSTALL_LIBDIR}/pkgconfig"
        "${_tyke_pc_fake_prefix}")
string(REGEX REPLACE "/$" "" TYKE_PC_PREFIX_REL "${TYKE_PC_PREFIX_REL}")
if (TYKE_PC_PREFIX_REL STREQUAL "")
    set(TYKE_PC_PREFIX "\${pcfiledir}")
else ()
    set(TYKE_PC_PREFIX "\${pcfiledir}/${TYKE_PC_PREFIX_REL}")
endif ()
if (IS_ABSOLUTE "${CMAKE_INSTALL_LIBDIR}")
    set(TYKE_PC_LIBDIR "${CMAKE_INSTALL_LIBDIR}")
else ()
    set(TYKE_PC_LIBDIR "\${prefix}/${CMAKE_INSTALL_LIBDIR}")
endif ()
if (IS_ABSOLUTE "${CMAKE_INSTALL_INCLUDEDIR}")
    set(TYKE_PC_INCLUDEDIR "${CMAKE_INSTALL_INCLUDEDIR}")
else ()
    set(TYKE_PC_INCLUDEDIR "\${prefix}/${CMAKE_INSTALL_INCLUDEDIR}")
endif ()
# 双库模式在 Windows 下同时安装 tyke_static.lib 与 tyke_shared.lib，pkg-config
# 的 -ltyke 无法区分；显式选择共享库。其它平台静态/共享同名，不需要区分。
set(TYKE_PC_LIB_NAME tyke)
if (WIN32 AND BUILD_BOTH_LIBS)
    set(TYKE_PC_LIB_NAME tyke_shared)
endif ()
configure_file(
        "${CMAKE_CURRENT_SOURCE_DIR}/cmake/tyke.pc.in"
        "${CMAKE_CURRENT_BINARY_DIR}/tyke.pc"
        @ONLY
)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/tyke.pc"
        DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig
)

message(STATUS "=== Tyke Library Configuration ===")
message(STATUS "BUILD_SHARED_LIBS: ${BUILD_SHARED_LIBS}")
message(STATUS "BUILD_BOTH_LIBS: ${BUILD_BOTH_LIBS}")
if (BUILD_BOTH_LIBS)
    message(STATUS "Library type: both static and shared")
elseif (BUILD_SHARED_LIBS)
    message(STATUS "Library type: shared")
else ()
    message(STATUS "Library type: static")
endif ()
message(STATUS "Install third-party headers: ${TYKE_INSTALL_THIRD_PARTY_HEADERS}")
message(STATUS "Build type: ${CMAKE_BUILD_TYPE}")
message(STATUS "==================================")
