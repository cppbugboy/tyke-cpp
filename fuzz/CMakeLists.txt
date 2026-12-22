# ---------------------------------------------------------------------------
# Tyke fuzz 目标（libFuzzer）
#
# 默认**不参与构建**：libFuzzer 需要 clang 的 `-fsanitize=fuzzer`，MSVC 与
# 普通 GCC 都不支持。打开方式：
#
#   cmake -S . -B build-fuzz -DTYKE_BUILD_FUZZERS=ON -DCMAKE_CXX_COMPILER=clang++
#   cmake --build build-fuzz --target tyke_fuzz_decode
#   ./build-fuzz/fuzz/tyke_fuzz_decode -max_total_time=60
#
# 另提供一个"冒烟模式"：`-DTYKE_BUILD_FUZZERS_SMOKE=ON` 会把三个目标编成
# 普通可执行文件（各跑一遍内置种子），这样在 MSVC/GCC 上也能验证 fuzz 目标
# 本身是编译通过、种子可跑的——不替代真正的 fuzz 运行。
# ---------------------------------------------------------------------------

set(TYKE_FUZZ_TARGETS tyke_fuzz_decode tyke_fuzz_frame tyke_fuzz_datacb)

if (TYKE_BUILD_FUZZERS_SMOKE)
    message(STATUS "tyke fuzz: smoke mode (no libFuzzer main)")
    foreach (target IN LISTS TYKE_FUZZ_TARGETS)
        string(REPLACE "tyke_fuzz_" "" stem "${target}")
        add_executable(${target} fuzz_${stem}.cpp)
        target_link_libraries(${target} PRIVATE tyke::tyke)
        target_compile_definitions(${target} PRIVATE TYKE_FUZZ_STANDALONE=1)
        target_include_directories(${target} PRIVATE ${THIRD_PARTY_INCLUDE_DIR})
        if (MSVC)
            target_compile_options(${target} PRIVATE /utf-8 /W3)
        endif ()
    endforeach ()
    return()
endif ()

if (NOT TYKE_BUILD_FUZZERS)
    return()
endif ()

# 真正的 libFuzzer 构建：clang + -fsanitize=fuzzer,address。
# 同时打开 ASan：fuzz 的价值很大一部分来自"越界读写能被立刻抓到"。
if (MSVC)
    message(WARNING "tyke fuzz: MSVC 不支持 -fsanitize=fuzzer，已跳过（用 clang 构建）")
    return()
endif ()

# 检测方式不能用 check_cxx_compiler_flag：它会编译一个带 main() 的程序，
# 而 -fsanitize=fuzzer 会链接 libFuzzer 自带的 main，导致 "multiple definition
# of main"，被误判为"不支持"。正确做法是编译一个**带 fuzz 入口、不带 main**
# 的源文件，能链接成功才算支持。
include(CheckCXXSourceCompiles)
set(CMAKE_REQUIRED_FLAGS "-fsanitize=fuzzer,address")
set(CMAKE_REQUIRED_LINK_OPTIONS "-fsanitize=fuzzer,address")
# 注意：测试源**不能**带 main()——libFuzzer 自带 main，两者会冲突。
check_cxx_source_compiles("
extern \"C\" int LLVMFuzzerTestOneInput(const unsigned char*, unsigned long);
extern \"C\" int LLVMFuzzerTestOneInput(const unsigned char*, unsigned long) { return 0; }
" TYKE_HAVE_LIBFUZZER)
unset(CMAKE_REQUIRED_FLAGS)
unset(CMAKE_REQUIRED_LINK_OPTIONS)
if (NOT TYKE_HAVE_LIBFUZZER)
    message(WARNING "tyke fuzz: 编译器不支持 -fsanitize=fuzzer（需要 clang），已跳过")
    return()
endif ()

foreach (target IN LISTS TYKE_FUZZ_TARGETS)
    string(REPLACE "tyke_fuzz_" "" stem "${target}")
    add_executable(${target} fuzz_${stem}.cpp)
    target_link_libraries(${target} PRIVATE tyke::tyke)
    target_compile_options(${target} PRIVATE -fsanitize=fuzzer,address -g -O1)
    target_link_options(${target} PRIVATE -fsanitize=fuzzer,address)
    target_include_directories(${target} PRIVATE ${THIRD_PARTY_INCLUDE_DIR})
    # 语料 / 崩溃样本放到固定目录，方便累积与复现。
    add_custom_target(${target}_run
            COMMAND ${target} "-max_total_time=60" "-artifact_prefix=${CMAKE_CURRENT_BINARY_DIR}/"
            DEPENDS ${target}
            WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
endforeach ()
