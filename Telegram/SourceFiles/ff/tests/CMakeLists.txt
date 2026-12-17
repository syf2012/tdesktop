# ff/ 纯逻辑层的自检程序（独立构建，不进 Telegram 的目标）。
#
# 只依赖 QtCore，所以不用等 tdesktop 那套 Libraries/ 齐了才能跑：
#   cmake -S Telegram/SourceFiles/ff/tests -B out-ff-tests -DCMAKE_PREFIX_PATH=<Qt6 前缀>
#   cmake --build out-ff-tests --config Debug
#   out-ff-tests/Debug/ff_selftest.exe
#
# 注意：这里**不**引用 tdesktop 的 cmake/ 或 stdafx.h —— 那两样是子模块，
# 缺一个就 configure 不了，而这份自检的价值恰恰是"没有完整源码树也能验逻辑"。
cmake_minimum_required(VERSION 3.20)

project(ff_selftest LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

find_package(Qt6 REQUIRED COMPONENTS Core)

add_executable(ff_selftest
    ff_selftest.cpp
    ../ff_file_names.cpp
    ../ff_page_cursor.cpp
    ../ff_plain_text.cpp
    ../ff_task_filter.cpp
    ../ff_task_naming.cpp
)

# 头文件是按 "ff/xxx.h" 引用的，所以包含根要指到 SourceFiles。
target_include_directories(ff_selftest PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../..)

target_link_libraries(ff_selftest PRIVATE Qt6::Core)

if (MSVC)
    # 源码里有汉字注释和字符串，不指定编码 MSVC 会按本地代码页读。
    target_compile_options(ff_selftest PRIVATE /utf-8)
endif()
