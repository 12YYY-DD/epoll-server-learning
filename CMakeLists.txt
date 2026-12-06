cmake_minimum_required(VERSION 3.10)

project(cpp_server LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
# 导出编译数据库，供 Remote-SSH 下的 clangd / C++ 插件实现精准代码补全与跳转
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

# 默认 Debug 模式
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Debug CACHE STRING "Build type (Debug, Release)" FORCE)
endif()

option(ENABLE_ASAN "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)

find_package(Threads REQUIRED)

add_executable(server
    src/main.cpp
    src/config.cpp
    src/reactor.cpp
    src/sub_reactor.cpp
    src/connection.cpp
    src/timer_heap.cpp
    src/async_logger.cpp
    src/utils.cpp
    src/threadpool.cpp
    src/http_request.cpp
    src/http_response.cpp
    src/router.cpp
)

target_include_directories(server PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(server PRIVATE Threads::Threads)

# 开启常见编译告警，帮助及早发现潜在隐患
target_compile_options(server PRIVATE -Wall -Wextra)

if(ENABLE_ASAN)
    message(STATUS "Sanitizers enabled: AddressSanitizer + UndefinedBehaviorSanitizer")
    target_compile_options(server PRIVATE
        -O1
        -g
        -fno-omit-frame-pointer
        -fsanitize=address,undefined
    )
    target_link_libraries(server PRIVATE
        -fsanitize=address,undefined
    )
endif()
