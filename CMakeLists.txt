# ============================================================================
# cpp-memory-pool 构建配置
#
# 本项目是一个 header-only 的 C++17 内存池库，无需编译库文件。
# 使用 INTERFACE 库目标仅导出头文件路径和编译特性要求。
# 可选择性地构建示例程序和单元测试。
# ============================================================================

# 最低 CMake 版本要求为 3.16，支持 INTERFACE 库和 C++17 标准
cmake_minimum_required(VERSION 3.16)

# 项目名称、版本号和语言（仅 C++）
project(cpp-memory-pool VERSION 1.0.0 LANGUAGES CXX)

# ---- C++ 标准配置 ----
# 要求 C++17（用于 std::align_val_t、std::monostate、if constexpr 等特性）
set(CMAKE_CXX_STANDARD 17)
# 强制要求编译器支持 C++17，不支持则报错
set(CMAKE_CXX_STANDARD_REQUIRED ON)
# 禁用编译器扩展（如 GCC 的 -std=gnu++17），保证可移植性
set(CMAKE_CXX_EXTENSIONS OFF)

# ---- 构建选项 ----
# BUILD_EXAMPLES：是否构建示例程序（默认 ON）
option(BUILD_EXAMPLES "Build example programs" ON)
# BUILD_TESTS：是否构建测试程序（默认 ON）
option(BUILD_TESTS "Build tests" ON)

# ---- 库目标 ----
# mempool 是一个 INTERFACE（接口）库，不生成任何二进制文件。
# 仅用于向使用者传递头文件搜索路径和编译要求。
# 使用 INTERFACE 是因为项目为纯头文件库（header-only）。
add_library(mempool INTERFACE)

# 将 include/ 目录添加到使用者编译器的头文件搜索路径中
# 这样使用者可以通过 #include <mempool/allocator.hpp> 引用头文件
target_include_directories(mempool INTERFACE include)

# 要求使用本库的代码至少以 C++17 标准编译
target_compile_features(mempool INTERFACE cxx_std_17)

# ---- 子目录 ----
# 仅在对应选项启用时添加子目录，避免不必要的构建

if(BUILD_EXAMPLES)
    # 示例程序子目录，包含 example_main 等可执行文件
    add_subdirectory(examples)
endif()

if(BUILD_TESTS)
    # 启用 CTest 测试框架支持，使 ctest 命令可用
    enable_testing()
    # 测试程序子目录，包含单元测试可执行文件
    add_subdirectory(tests)
endif()
