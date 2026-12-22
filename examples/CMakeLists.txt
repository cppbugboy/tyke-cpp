# ---------------------------------------------------------------------------
# tyke-cpp 示例
#
# 每个示例对应一个子目录，程序通过命令行参数选择运行模式：
#   server / client                    完整功能（Framework + 路由 + 过滤器 + pubsub）
#   echo_server / echo_client          ipc 层回显（长连接 / 短连接 / 大消息）
#   batch_server / batch_client        批量帧
#   pingpong_client                    同一连接上的保序校验
#   stress_client                      并发压测
#   pool_client                        连接池
#
# 需要外部驱动时序的示例（服务端阻塞）不注册进 ctest，由
# tyke-cpp/tests/run_all.py 统一编排。
# ---------------------------------------------------------------------------

function (tyke_add_example target_name source)
    add_executable(${target_name} ${source})
    # examples/common/ 下是示例共用的小工具（参数解析、Ctrl+C 停止），
    # 不是库的一部分。
    target_include_directories(${target_name} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/common)
    target_link_libraries(${target_name} PRIVATE tyke::tyke)
    if (MSVC)
        target_compile_options(${target_name} PRIVATE /utf-8 /W3)
    endif ()
endfunction ()

tyke_add_example(tyke_server          server/main.cpp)
tyke_add_example(tyke_client          client/main.cpp)
tyke_add_example(tyke_echo_server     echo_server/main.cpp)
tyke_add_example(tyke_echo_client     echo_client/main.cpp)
tyke_add_example(tyke_batch_server    batch_server/main.cpp)
tyke_add_example(tyke_batch_client    batch_client/main.cpp)
tyke_add_example(tyke_pingpong_client pingpong_client/main.cpp)
tyke_add_example(tyke_stress_client   stress_client/main.cpp)
tyke_add_example(tyke_pool_client     pool_client/main.cpp)
