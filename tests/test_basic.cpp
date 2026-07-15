/// @file test_basic.cpp
/// @brief cpp-memory-pool 单元测试套件，覆盖 MemoryPool 和 SlabAllocator 的核心功能。
///
/// 测试覆盖范围：
/// - 基本分配/释放（MemoryPool + SlabAllocator）
/// - 释放后复用（LIFO 空闲链表行为验证）
/// - 自动增长（多 chunk 场景）
/// - 对齐正确性（alignas 类型）
/// - 多线程安全（ThreadSafeMemoryPool + SlabAllocator<true>）
/// - 零大小分配
/// - 统计信息准确性
/// - 超大对象回退（SlabAllocator oversize fallback）

#include <mempool/allocator.hpp>
#include <mempool/slab_allocator.hpp>

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <thread>
#include <vector>

// -----------------------------------------------------------------------
// 轻量级测试框架 —— 断言结果打印到 stderr/stdout
//
// 使用 TEST(name) 宏定义测试函数，自动注册到全局测试列表中。
// CHECK(cond) 和 CHECK_EQ(a, b) 用于断言验证，
// 失败时打印文件名、行号和失败表达式到 stderr。
// -----------------------------------------------------------------------
static int g_failures = 0;  ///< 全局失败计数器

/// @def TEST(name)
/// 定义并自动注册一个测试函数。
/// 利用静态全局对象的构造函数在 main() 之前完成注册，
/// 使得测试代码简洁且无需手动维护测试列表。
#define TEST(name)                                              \
    static void test_##name();                                  \
    static struct Register_##name {                             \
        Register_##name() {                                     \
            addTest(#name, test_##name);                        \
        }                                                       \
    } register_##name;                                          \
    static void test_##name()

using TestFn = void(*)();
static std::vector<std::pair<const char*, TestFn>> g_tests;

/// @brief 向全局测试列表注册一个测试。
/// @param name 测试名称（字符串）
/// @param fn   测试函数指针
static void addTest(const char* name, TestFn fn) {
    g_tests.emplace_back(name, fn);
}

/// @brief 检查条件是否成立，失败时打印错误信息并递增失败计数。
/// @param cond 要检查的条件表达式
/// @param file 源文件名（通过 __FILE__ 传入）
/// @param line 行号（通过 __LINE__ 传入）
/// @param msg  失败时显示的消息（通常是条件表达式的字符串形式）
static void check(bool cond, const char* file, int line, const char* msg) {
    if (!cond) {
        std::fprintf(stderr, "  FAIL [%s:%d] %s\n", file, line, msg);
        ++g_failures;
    }
}

/// 断言条件 cond 为 true，失败时打印文件名、行号及表达式
#define CHECK(cond) check((cond), __FILE__, __LINE__, #cond)
/// 断言 a == b，失败时打印文件名、行号及表达式
#define CHECK_EQ(a, b) check((a) == (b), __FILE__, __LINE__, #a " == " #b)

// ============================================================================
// 测试 1 —— 基本分配和释放
//
// 验证：
// - allocate() 返回非空指针
// - 构造参数被正确转发（值正确）
// - 两次分配返回不同的块
// - deallocate() 后统计信息正确
// ============================================================================
TEST(basic_alloc_dealloc) {
    mempool::MemoryPool<int, 4096> pool;

    /// 分配 int 对象，构造值为 42
    int* a = pool.allocate(42);
    CHECK(a != nullptr);
    CHECK(*a == 42);

    /// 分配第二个 int 对象，构造值为 99
    int* b = pool.allocate(99);
    CHECK(b != nullptr);
    CHECK(*b == 99);
    CHECK(a != b);  // 两个分配应返回不同的内存块

    pool.deallocate(a);
    pool.deallocate(b);

    auto s = pool.getStats();
    CHECK_EQ(s.total_allocated, 2);
    CHECK_EQ(s.total_freed, 2);
    CHECK_EQ(s.current_usage, 0);  // 全部释放后当前使用量应为 0
}

// ============================================================================
// 测试 2 —— 释放后复用（LIFO 空闲链表行为）
//
// 验证：
// - 释放一个块后，下一次分配应返回同一块内存（LIFO 策略）。
// - 这保证了缓存热块被优先复用。
// ============================================================================
TEST(reuse_after_free) {
    mempool::MemoryPool<int, 4096> pool;

    int* a = pool.allocate(1);
    void* addr_a = static_cast<void*>(a);  // 记录 a 的地址
    pool.deallocate(a);

    int* b = pool.allocate(2);
    void* addr_b = static_cast<void*>(b);
    pool.deallocate(b);

    // 在只有一个 chunk 且空闲链表为空的情况下，
    // 释放 a 后 b 应从空闲链表头部获取块 —— 即 a 的内存。
    // 由于 LIFO 策略，b 的地址应与 a 相同。
    CHECK_EQ(addr_a, addr_b);
}

// ============================================================================
// 测试 3 —— 自动增长
//
// 验证：
// - 当分配请求超过单个 chunk 的容量时，内存池自动分配新 chunk。
// - 所有返回的指针非空且互不相同（无重复块）。
// - chunk_count 统计正确反映增长。
// ============================================================================
TEST(auto_growth) {
    /// 使用小 chunk（256 字节）使增长更早触发，便于测试
    mempool::MemoryPool<int, 256> pool;

    // 分配大量块 —— 远超单个 256 字节 chunk 的容量
    constexpr int N = 500;
    std::vector<int*> ptrs;
    for (int i = 0; i < N; ++i) {
        ptrs.push_back(pool.allocate(i));
    }

    // 验证所有指针非空且互不相同（使用 std::set 去重）
    std::set<void*> unique;
    for (auto* p : ptrs) {
        CHECK(p != nullptr);
        unique.insert(static_cast<void*>(p));
    }
    CHECK(unique.size() == N);  // 500 个指针应全部不同

    auto s = pool.getStats();
    CHECK(s.chunk_count > 1);     // 应分配了多个 chunk
    CHECK_EQ(s.total_allocated, N);

    for (auto* p : ptrs) {
        pool.deallocate(p);
    }

    s = pool.getStats();
    CHECK_EQ(s.total_freed, N);
    CHECK_EQ(s.current_usage, 0);
}

// ============================================================================
// 测试 4 —— 对齐正确性
//
// 验证：
// - 对于过度对齐类型（alignas(64)），allocate() 返回的指针必须满足对齐要求。
// - MemoryPool 使用对齐版 operator new 保证这一点。
// ============================================================================
struct alignas(64) AlignedStruct {
    double data[8];  ///< 8 * 8 = 64 字节，整个结构体 64 字节对齐
};

TEST(alignment) {
    mempool::MemoryPool<AlignedStruct, 4096> pool;

    AlignedStruct* p = pool.allocate();
    CHECK(p != nullptr);

    // 验证指针地址是 64 字节对齐的
    std::uintptr_t addr = reinterpret_cast<std::uintptr_t>(p);
    CHECK((addr % 64) == 0);

    pool.deallocate(p);
}

// ============================================================================
// 测试 5 —— 线程安全池（4 个线程）
//
// 验证：
// - ThreadSafeMemoryPool 在多线程并发环境下不会产生数据竞争。
// - 分配和释放次数与线程数及迭代次数一致。
// - 最终 current_usage 为 0（所有分配都已释放）。
// ============================================================================
TEST(thread_safe_pool) {
    constexpr int ITER  = 10000;  // 每个线程迭代次数
    constexpr int NTHRD = 4;      // 线程数

    mempool::ThreadSafeMemoryPool<int, 4096> pool;

    /// 原子计数器：验证所有迭代确实执行了
    std::atomic<int> counter{0};

    /// 工作函数：分配 int、验证其值正确、然后释放
    auto worker = [&pool, &counter]() {
        for (int i = 0; i < ITER; ++i) {
            auto* p = pool.allocate(i);
            CHECK(p != nullptr);
            CHECK(*p == i);
            pool.deallocate(p);
            counter.fetch_add(1, std::memory_order_relaxed);
        }
    };

    std::vector<std::thread> threads;
    for (int i = 0; i < NTHRD; ++i) {
        threads.emplace_back(worker);
    }
    for (auto& t : threads) {
        t.join();
    }

    CHECK_EQ(counter.load(), NTHRD * ITER);  // 所有迭代都应完成

    auto s = pool.getStats();
    CHECK_EQ(s.total_allocated, NTHRD * ITER);
    CHECK_EQ(s.total_freed, NTHRD * ITER);
    CHECK_EQ(s.current_usage, 0);  // 线程安全地验证无泄漏
}

// ============================================================================
// 测试 6 —— SlabAllocator 多尺寸级别分配
//
// 验证：
// - 每个 slab 级别（8 到 1024）都能正确分配和释放。
// - 写入数据验证返回的内存是有效的。
// - 介于级别之间的尺寸（如 100）被向上取整到最近的 slab。
// - 超大尺寸（2048）回退到 malloc/free。
// ============================================================================
TEST(slab_allocator_sizes) {
    mempool::SlabAllocator<false> slab;

    // 测试每个预定义的尺寸级别
    for (std::size_t sz : {8, 16, 32, 64, 128, 256, 512, 1024}) {
        void* p = slab.allocate(sz);
        CHECK(p != nullptr);
        // 向内存写入数据以确认其有效性
        std::memset(p, 0xAB, sz);
        slab.deallocate(p, sz);
    }

    // 测试级别之间的尺寸：100 字节应向上取整到 128 字节 slab
    void* p = slab.allocate(100);
    CHECK(p != nullptr);
    std::memset(p, 0, 100);
    slab.deallocate(p, 100);

    // 测试超大尺寸：2048 > 1024，应回退到 malloc
    void* big = slab.allocate(2048);
    CHECK(big != nullptr);
    std::memset(big, 0xFF, 2048);
    slab.deallocate(big, 2048);

    auto s = slab.getStats();
    CHECK_EQ(s.total_allocated, 10);   // 8 + 1 + 1 = 10 次 slab 分配
    CHECK_EQ(s.total_freed, 10);
    CHECK_EQ(s.current_usage, 0);
    CHECK_EQ(s.oversized_allocated, 1);  // 仅 2048 那次是超大分配
    CHECK_EQ(s.oversized_freed, 1);
}

// ============================================================================
// 测试 7 —— SlabAllocator 复用
//
// 验证：
// - SlabAllocator 也使用 LIFO 空闲链表策略，
//   释放后再次分配同尺寸应返回相同的地址。
// ============================================================================
TEST(slab_reuse) {
    mempool::SlabAllocator<false> slab;

    void* a = slab.allocate(32);
    void* addr_a = a;
    slab.deallocate(a, 32);

    void* b = slab.allocate(32);
    CHECK_EQ(addr_a, b);  // LIFO 复用：b 应与 a 地址相同
    slab.deallocate(b, 32);
}

// ============================================================================
// 测试 8 —— SlabAllocator 线程安全模式
//
// 验证：
// - SlabAllocator<true> 在多线程并发环境下不会产生数据竞争。
// - 4 个线程各 5000 次 alloc+dealloc 循环，最终统计应一致。
// ============================================================================
TEST(slab_thread_safe) {
    constexpr int ITER  = 5000;
    constexpr int NTHRD = 4;

    mempool::SlabAllocator<true> slab;  // 线程安全模式

    std::atomic<int> counter{0};

    auto worker = [&slab, &counter]() {
        for (int i = 0; i < ITER; ++i) {
            void* p = slab.allocate(64);       // 统一使用 64 字节级别
            CHECK(p != nullptr);
            std::memset(p, 0, 64);             // 验证内存可用
            slab.deallocate(p, 64);
            counter.fetch_add(1, std::memory_order_relaxed);
        }
    };

    std::vector<std::thread> threads;
    for (int i = 0; i < NTHRD; ++i) {
        threads.emplace_back(worker);
    }
    for (auto& t : threads) {
        t.join();
    }

    CHECK_EQ(counter.load(), NTHRD * ITER);

    auto s = slab.getStats();
    CHECK_EQ(s.total_allocated, NTHRD * ITER);
    CHECK_EQ(s.total_freed, NTHRD * ITER);
    CHECK_EQ(s.current_usage, 0);
}

// ============================================================================
// 测试 9 —— 零大小分配
//
// 验证：
// - allocate(0) 返回 nullptr。
// - deallocate(nullptr, 0) 不崩溃（防御性处理）。
// ============================================================================
TEST(zero_size) {
    mempool::SlabAllocator<false> slab;
    void* p = slab.allocate(0);
    CHECK(p == nullptr);           // 零大小分配应返回 nullptr
    slab.deallocate(nullptr, 0);   // 不应崩溃
}

// ============================================================================
// 测试 10 —— 统计信息准确性
//
// 验证：
// - total_allocated 与分配次数匹配。
// - current_usage 在分配时增加，在释放时减少。
// - peak_usage 始终 >= current_usage。
// - total_freed 与释放次数匹配。
// ============================================================================
TEST(stats_accuracy) {
    mempool::MemoryPool<int, 4096> pool;

    constexpr int N = 300;
    std::vector<int*> ptrs;
    for (int i = 0; i < N; ++i) {
        ptrs.push_back(pool.allocate(i));
    }

    /// 分配 N 个后，total_allocated 和 current_usage 都应等于 N
    auto s = pool.getStats();
    CHECK_EQ(s.total_allocated, N);
    CHECK_EQ(s.current_usage, N);
    CHECK(s.peak_usage >= s.current_usage);  // 峰值 >= 当前

    for (auto* p : ptrs) {
        pool.deallocate(p);
    }

    /// 全部释放后，统计应归零（或接近零）
    s = pool.getStats();
    CHECK_EQ(s.total_freed, N);
    CHECK_EQ(s.current_usage, 0);
    CHECK(s.peak_usage >= static_cast<std::size_t>(N));  // 峰值至少为 N
}

// ============================================================================
// main —— 运行所有已注册的测试
//
// 遍历全局测试列表，逐个执行并打印结果。
// 返回 0 表示全部通过，返回 1 表示有断言失败。
// ============================================================================
int main() {
    std::printf("Running %zu tests...\n\n", g_tests.size());

    for (auto& [name, fn] : g_tests) {
        std::printf("[%s] ", name);
        std::fflush(stdout);  // 确保测试名在测试执行前输出
        fn();
        std::printf("OK\n");  // 无断言失败即为 OK
    }

    std::printf("\n");
    if (g_failures == 0) {
        std::printf("All tests passed.\n");
        return 0;
    } else {
        std::printf("%d assertion(s) FAILED.\n", g_failures);
        return 1;
    }
}
