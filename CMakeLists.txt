cmake_minimum_required(VERSION 3.16)

project(tyke-cpp VERSION 1.0.0 LANGUAGES CXX)

# ---------------------------------------------------------------------------
# 顶层构建脚本：既可独立构建（本仓库），也可被宿主工程 add_subdirectory 引入。
#
# 独立构建：
#   cmake -S . -B build -DCMAKE_INSTALL_PREFIX=<install_dir>
#   cmake --build build --config Release
#   cmake --install build --config Release
#   # 使用方工程：
#   find_package(tyke CONFIG REQUIRED)      # 指向 <install_dir>
#   target_link_libraries(app PRIVATE tyke::tyke)
#
# 作为子目录引入：
#   add_subdirectory(third_party/tyke-cpp)
#   target_link_libraries(app PRIVATE tyke::tyke)   # 同样是这个 target 名
# ---------------------------------------------------------------------------

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if (NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release)
endif ()

# 顶层构建时默认勾选示例；被 add_subdirectory 引入时默认不构建示例，
# 避免把 tyke 拖进宿主的构建图（T6）。
if (CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    set(_tyke_is_top_level ON)
else ()
    set(_tyke_is_top_level OFF)
endif ()

option(TYKE_BUILD_EXAMPLES "Build tyke examples" ${_tyke_is_top_level})
option(TYKE_BUILD_TESTS "Build tyke tests" ${_tyke_is_top_level})
# fuzz 目标只在需要时构建（libFuzzer 需要 clang）。SMOKE 模式用普通编译器
# 各跑一遍种子，用于在 MSVC/GCC 上验证目标本身可编译。
option(TYKE_BUILD_FUZZERS "Build libFuzzer targets (requires clang)" OFF)
option(TYKE_BUILD_FUZZERS_SMOKE "Build fuzz targets as plain smoke executables" OFF)

# ---------------------------------------------------------------------------
# Sanitizer 开关
#
#   cmake -S . -B build-asan -DTYKE_SANITIZE=address
#   cmake -S . -B build-tsan -DTYKE_SANITIZE=thread
#
# 只对 GCC/Clang 生效；MSVC 只支持 AddressSanitizer，这里同样接上
# (/fsanitize=address)。可选值：OFF | address | thread | undefined | leak。
# 注意 ASan 与 TSan/LeakSanitizer 不能同时开启（运行时互斥）。
# ---------------------------------------------------------------------------
set(TYKE_SANITIZE "OFF" CACHE STRING "Enable sanitizer: OFF|address|thread|undefined|leak")
set_property(CACHE TYKE_SANITIZE PROPERTY STRINGS OFF address thread undefined leak)
if (NOT TYKE_SANITIZE STREQUAL "OFF")
    string(TOLOWER "${TYKE_SANITIZE}" _tyke_san)
    if (MSVC)
        if (NOT _tyke_san STREQUAL "address")
            message(FATAL_ERROR "MSVC only supports TYKE_SANITIZE=address")
        endif ()
        add_compile_options(/fsanitize=address)
        add_link_options(/fsanitize=address)
        # MSVC 的 ASan 需要调试信息才能给出符号化栈。
        add_compile_options($<$<CONFIG:Release>:/Zi>)
    else ()
        add_compile_options(-fsanitize=${_tyke_san} -fno-omit-frame-pointer -g)
        add_link_options(-fsanitize=${_tyke_san})
        if (_tyke_san STREQUAL "address")
            add_link_options(-fno-omit-frame-pointer)
        endif ()
    endif ()
    message(STATUS "TYKE_SANITIZE: ${_tyke_san}")
endif ()

# 兼容旧脚本里引用的变量（指向本仓库 third_party，而不是宿主工程根目录）。
set(THIRD_PARTY_INCLUDE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/include")

add_subdirectory(tyke)

if (TYKE_BUILD_EXAMPLES)
    add_subdirectory(examples)
endif ()

if (TYKE_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif ()

if (TYKE_BUILD_FUZZERS OR TYKE_BUILD_FUZZERS_SMOKE)
    add_subdirectory(fuzz)
endif ()

message(STATUS "=== Tyke Build Configuration ===")
message(STATUS "CMAKE_SYSTEM_NAME: ${CMAKE_SYSTEM_NAME}")
message(STATUS "CMAKE_CXX_STANDARD: ${CMAKE_CXX_STANDARD}")
message(STATUS "CMAKE_BUILD_TYPE: ${CMAKE_BUILD_TYPE}")
message(STATUS "CMAKE_INSTALL_PREFIX: ${CMAKE_INSTALL_PREFIX}")
message(STATUS "TYKE_BUILD_EXAMPLES: ${TYKE_BUILD_EXAMPLES}")
message(STATUS "TYKE_BUILD_TESTS: ${TYKE_BUILD_TESTS}")
message(STATUS "TYKE_BUILD_FUZZERS: ${TYKE_BUILD_FUZZERS}")
message(STATUS "=================================")
