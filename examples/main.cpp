/// @file main.cpp
/// @brief cpp-memory-pool 示例程序，演示 MemoryPool、ThreadSafeMemoryPool、SlabAllocator 的使用。

#include <mempool/allocator.hpp>
#include <mempool/slab_allocator.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <iostream>
#include <random>
#include <string>
#include <thread>
#include <vector>

// -----------------------------------------------------------------------
// 用于演示的自定义结构体 —— 三维向量
// -----------------------------------------------------------------------
struct Vec3 {
    float x, y, z;

    Vec3() : x(0.0f), y(0.0f), z(0.0f) {}
    Vec3(float x_, float y_, float z_) : x(x_), y(y_), z(z_) {}
};

// -----------------------------------------------------------------------
// 辅助函数：格式化输出 MemoryPool 的 Stats 统计信息
// -----------------------------------------------------------------------
static void printStats(const mempool::Stats& s, const char* label = "") {
    if (label[0]) std::printf("=== %s ===\n", label);
    std::printf("  total_allocated   : %zu\n", s.total_allocated);
    std::printf("  total_freed       : %zu\n", s.total_freed);
    std::printf("  current_usage     : %zu\n", s.current_usage);
    std::printf("  peak_usage        : %zu\n", s.peak_usage);
    std::printf("  chunk_count       : %zu\n", s.chunk_count);
    std::printf("  block_size        : %zu\n", s.block_size);
    std::printf("  blocks_per_chunk  : %zu\n", s.blocks_per_chunk);
    std::printf("  capacity          : %zu\n", s.capacity);
    std::printf("\n");
}

// -----------------------------------------------------------------------
// 辅助函数：格式化输出 SlabAllocator 的 SlabStats 统计信息
// -----------------------------------------------------------------------
static void printSlabStats(const mempool::SlabAllocator<false>::SlabStats& s,
                           const char* label = "") {
    if (label[0]) std::printf("=== %s ===\n", label);
    std::printf("  total_allocated     : %zu\n", s.total_allocated);
    std::printf("  total_freed         : %zu\n", s.total_freed);
    std::printf("  current_usage       : %zu\n", s.current_usage);
    std::printf("  peak_usage          : %zu\n", s.peak_usage);
    std::printf("  oversized_allocated : %zu\n", s.oversized_allocated);
    std::printf("  oversized_freed     : %zu\n", s.oversized_freed);
    std::printf("  chunk_count         : %zu\n", s.chunk_count);
    std::printf("\n");
}

// -----------------------------------------------------------------------
// 基准测试循环：执行 fn 共 iterations 次，返回总耗时（毫秒）
//
// 使用高精度时钟（high_resolution_clock）测量，适用于微基准测试。
// -----------------------------------------------------------------------
template <typename F>
static double benchmark(F&& fn, int iterations) {
    using clock = std::chrono::high_resolution_clock;
    auto start  = clock::now();
    for (int i = 0; i < iterations; ++i) {
        fn();
    }
    auto end = clock::now();
    return std::chrono::duration<double, std::milli>(end - start).count();
}

// -----------------------------------------------------------------------
// 示例 1 —— MemoryPool 基本用法
//
// 演示：分配对象 → 释放一部分 → 再次分配（复用已释放的块）→ 全部释放
// -----------------------------------------------------------------------
static void example1_basicPool() {
    std::printf("--- Example 1: Basic MemoryPool ---\n\n");

    mempool::MemoryPool<Vec3, 4096> pool;

    // 分配 100 个对象，每个用不同的 x, y, z 值构造
    std::vector<Vec3*> objs;
    for (int i = 0; i < 100; ++i) {
        objs.push_back(pool.allocate(float(i), float(i + 1), float(i + 2)));
    }

    printStats(pool.getStats(), "After 100 allocs");

    // 释放前 50 个 —— 它们的内存块回到空闲链表，等待后续复用
    for (int i = 0; i < 50; ++i) {
        pool.deallocate(objs[i]);
        objs[i] = nullptr;
    }

    printStats(pool.getStats(), "After 50 frees");

    // 再次分配 50 个 —— 由于空闲链表中已有 50 个块，
    // 这些分配会直接复用之前释放的块（LIFO 策略），不会触发 grow()
    for (int i = 0; i < 50; ++i) {
        objs.push_back(pool.allocate(9.0f, 8.0f, 7.0f));
    }

    printStats(pool.getStats(), "After 50 more allocs (reuse)");

    // 释放所有对象
    for (auto* p : objs) {
        if (p) pool.deallocate(p);
    }

    printStats(pool.getStats(), "After freeing all");
    std::printf("\n");
}

// -----------------------------------------------------------------------
// 示例 2 —— 性能对比：MemoryPool vs new/delete
//
// 对比 MemoryPool 和标准 new/delete 在"分配-释放"场景下的性能差异。
// 结果：MemoryPool 通常比 new/delete 快 5-10 倍，
// 因为在空闲链表上操作是 O(1) 且无需调用全局分配器的复杂簿记逻辑。
// -----------------------------------------------------------------------
static void example2_performance() {
    std::printf("--- Example 2: Performance vs new/delete ---\n\n");

    constexpr int N = 100000;
    mempool::MemoryPool<Vec3, 4096> pool;

    // 预热：执行若干次分配/释放，确保内存池已初始化（消除首次分配的额外开销）
    for (int i = 0; i < 1000; ++i) {
        auto* p = pool.allocate();
        pool.deallocate(p);
    }

    /// 测量 MemoryPool 的分配+释放耗时
    double poolTime = benchmark(
        [&pool]() {
            auto* p = pool.allocate(1.0f, 2.0f, 3.0f);
            pool.deallocate(p);
        },
        N);

    /// 测量标准 new/delete 的分配+释放耗时
    double newTime = benchmark(
        []() {
            auto* p = new Vec3(1.0f, 2.0f, 3.0f);
            delete p;
        },
        N);

    std::printf("  MemoryPool allocate+deallocate x %d:  %8.3f ms\n", N, poolTime);
    std::printf("  new/delete               x %d:  %8.3f ms\n", N, newTime);
    std::printf("  Speedup: %.2fx\n\n", newTime / poolTime);
}

// -----------------------------------------------------------------------
// 示例 3 —— 线程安全池：4 个线程并发分配/释放
//
// 演示 ThreadSafeMemoryPool 在多线程环境下的正确性。
// 4 个线程各执行 50000 次 alloc+dealloc，互不干扰。
// -----------------------------------------------------------------------
static void example3_threadSafe() {
    std::printf("--- Example 3: Thread-Safe Pool (4 threads) ---\n\n");

    constexpr int ITER  = 50000;   // 每个线程的迭代次数
    constexpr int NTHRD = 4;       // 线程数

    mempool::ThreadSafeMemoryPool<Vec3, 4096> pool;

    /// 工作函数：每次分配一个 Vec3 然后立即释放，共执行 ITER 次
    auto worker = [&pool]() {
        for (int i = 0; i < ITER; ++i) {
            auto* p = pool.allocate(float(i), float(i), float(i));
            pool.deallocate(p);
        }
    };

    std::vector<std::thread> threads;
    auto t0 = std::chrono::high_resolution_clock::now();
    /// 创建并启动所有线程
    for (int i = 0; i < NTHRD; ++i) {
        threads.emplace_back(worker);
    }
    /// 等待所有线程完成
    for (auto& t : threads) {
        t.join();
    }
    auto t1 = std::chrono::high_resolution_clock::now();

    double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    printStats(pool.getStats(), "Thread-safe pool final stats");
    std::printf("  %d threads x %d iterations = %.2f ms\n\n", NTHRD, ITER, ms);
}

// -----------------------------------------------------------------------
// 示例 4 —— SlabAllocator 基本用法
//
// 演示 SlabAllocator 对不同大小分配请求的自动分类和分级管理。
// 使用随机大小进行分配，验证各尺寸级别的空闲链表正确工作。
// -----------------------------------------------------------------------
static void example4_slabAllocator() {
    std::printf("--- Example 4: SlabAllocator ---\n\n");

    mempool::SlabAllocator<false> slab;  // 非线程安全模式

    // 分配各种随机大小的对象
    std::vector<std::pair<void*, std::size_t>> allocs;

    /// Mersenne Twister 随机数引擎，种子固定为 42 以保证结果可复现
    std::mt19937 rng(42);
    /// 均匀分布 [1, 1100] —— 涵盖了从最小 slab 到超过最大 slab 的所有情况
    std::uniform_int_distribution<int> dist(1, 1100);

    for (int i = 0; i < 200; ++i) {
        std::size_t sz = static_cast<std::size_t>(dist(rng));
        void* p = slab.allocate(sz);
        allocs.emplace_back(p, sz);
    }

    printSlabStats(slab.getStats(), "After 200 random-size allocs");

    // 按分配顺序的逆序释放 —— 测试 LIFO 空闲链表行为
    for (auto it = allocs.rbegin(); it != allocs.rend(); ++it) {
        slab.deallocate(it->first, it->second);
    }

    printSlabStats(slab.getStats(), "After freeing all");
    std::printf("\n");
}

// -----------------------------------------------------------------------
// 示例 5 —— SlabAllocator 超大对象回退
//
// 演示当分配大小超过最大 slab 级别（1024 字节）时，
// SlabAllocator 自动回退到 malloc/free 的机制。
// oversized_allocated / oversized_freed 计数器将反映这些操作。
// -----------------------------------------------------------------------
static void example5_slabOversize() {
    std::printf("--- Example 5: SlabAllocator Oversize Fallback ---\n\n");

    mempool::SlabAllocator<false> slab;

    // 分配超过最大 slab 尺寸（1024 字节）的对象
    void* p1 = slab.allocate(2048);   // 2048 > 1024 → 回退到 malloc
    void* p2 = slab.allocate(64);     // 64 字节 → 对应 64 字节 slab 级别
    void* p3 = slab.allocate(5000);   // 5000 > 1024 → 回退到 malloc

    printSlabStats(slab.getStats(), "3 allocs (2 oversize)");

    slab.deallocate(p1, 2048);
    slab.deallocate(p2, 64);
    slab.deallocate(p3, 5000);

    printSlabStats(slab.getStats(), "After freeing all");
    std::printf("\n");
}

// -----------------------------------------------------------------------
// main —— 顺序运行所有示例
// -----------------------------------------------------------------------
int main() {
    std::printf("============================================\n");
    std::printf("  cpp-memory-pool — Examples\n");
    std::printf("============================================\n\n");

    example1_basicPool();       // 基本内存池用法
    example2_performance();     // 性能对比 benchmark
    example3_threadSafe();      // 线程安全池
    example4_slabAllocator();   // Slab 分配器基本用法
    example5_slabOversize();    // Slab 超大对象回退

    return 0;
}
