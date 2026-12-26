# ---------------------------------------------------------------------------
# tyke-cpp 测试套件
#
# 每个可执行目标单独编译一份 test_main.cpp（Catch2 v2 要求 CATCH_CONFIG_MAIN
# 只能在一个翻译单元里定义）。
#
# 设计约定：
#   - 每个 .cpp 对应一个测试项，互不依赖，可单独运行；
#   - 断言写成"改坏就红"的形式，不做"覆盖代码"式的无意义调用；
#   - 涉及真实 IPC 传输的用例一律用后缀名区分，避免与其它用例抢同一管道名。
# ---------------------------------------------------------------------------

set(TYKE_TEST_SUPPORT_SOURCES test_main.cpp test_util.h)

# tyke_test_util 是 header-only 的辅助函数集合，这里只保证它能被编译到。
function (tyke_add_test target_name)
    add_executable(${target_name} ${ARGN} ${TYKE_TEST_SUPPORT_SOURCES})
    target_link_libraries(${target_name} PRIVATE tyke::tyke)
    target_include_directories(${target_name} PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}
            ${THIRD_PARTY_INCLUDE_DIR})
    if (MSVC)
        target_compile_options(${target_name} PRIVATE /utf-8 /W3)
    endif ()
    add_test(NAME ${target_name} COMMAND ${target_name})
    # 真实 IPC 用例需要一点余量：单测通常 <20s，perf_test 最慢，这里给 300s 上限。
    set_tests_properties(${target_name} PROPERTIES TIMEOUT 300)
endfunction ()

tyke_add_test(tyke_protocol_test     protocol_test.cpp)
tyke_add_test(tyke_codec_test        codec_test.cpp)
tyke_add_test(tyke_utils_test        utils_test.cpp)
tyke_add_test(tyke_component_test    component_test.cpp)
tyke_add_test(tyke_core_test         core_test.cpp)
tyke_add_test(tyke_ipc_test          ipc_test.cpp)
tyke_add_test(tyke_pool_test         pool_test.cpp)
tyke_add_test(tyke_arch_test         arch_test.cpp)
tyke_add_test(tyke_threading_knobs_test threading_knobs_test.cpp)
tyke_add_test(tyke_io_worker_mode_test  io_worker_mode_test.cpp)
# 这个用例测的是 **IOCP** 的 I/O worker 按需扩容模型（GetIoWorkerCount 随
# 连接数增长）。Windows 上 AF_UNIX 传输同样走 IOCP，因此默认传输直接覆盖；
# 再额外注册一条强制命名管道的用例，保证回退路径的扩容语义也被覆盖。
if (WIN32)
    add_test(NAME tyke_io_worker_mode_test_namedpipe
            COMMAND tyke_io_worker_mode_test)
    set_tests_properties(tyke_io_worker_mode_test_namedpipe PROPERTIES
            TIMEOUT 300
            ENVIRONMENT "TYKE_DISABLE_AFUNIX=1")
endif ()
# 覆盖 ThreadPool 锁序/门控/SubmitCb 与派发器回滚/生命周期/字节账本。
# 派发器不对外安装，但头文件在 include/tyke/ipc/ 下（内部头，构建期可见）。
tyke_add_test(tyke_dispatch_test dispatch_test.cpp)
# 容量预算端到端：服务端级/进程级预算、豁免、小配额多租户与占满业务池后的续跑。
tyke_add_test(tyke_budget_e2e_test budget_e2e_test.cpp)
if (WIN32)
    # Windows 默认传输为 AF_UNIX（支持时）；再注册一条强制命名管道的用例，
    # 覆盖命名管道后端没有过载回包半关闭语义时的关闭与额度归还路径。
    add_test(NAME tyke_budget_e2e_test_namedpipe
            COMMAND tyke_budget_e2e_test)
    set_tests_properties(tyke_budget_e2e_test_namedpipe PROPERTIES
            TIMEOUT 300
            ENVIRONMENT "TYKE_DISABLE_AFUNIX=1")
endif ()
tyke_add_test(tyke_perf_test         perf_test.cpp)

# ---------------------------------------------------------------------------
# 三方字节级对拍用的 runner（不是测试目标，由 tests/wire_driver.py 驱动）
#
# 只跑"解码"判定：同一段字节，C++ / Go / Rust 必须给出相同的
# outcome / discard / consumed / msg_type / 指纹。CLI 契约见 wire/README.md。
# ---------------------------------------------------------------------------
add_executable(tyke_wire_runner wire_runner.cpp)
target_link_libraries(tyke_wire_runner PRIVATE tyke::tyke)
target_include_directories(tyke_wire_runner PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${THIRD_PARTY_INCLUDE_DIR})
if (MSVC)
    target_compile_options(tyke_wire_runner PRIVATE /utf-8 /W3)
endif ()
