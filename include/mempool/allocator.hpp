#ifndef MEMPOOL_ALLOCATOR_HPP
#define MEMPOOL_ALLOCATOR_HPP

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <type_traits>
#include <utility>

/// @file allocator.hpp
/// @brief 固定大小块内存池（MemoryPool）及其线程安全封装。
///
/// 本文件提供两个核心组件：
/// - MemoryPool<T, BlockSize>：针对单个类型 T 的固定大小块内存池，
///   通过预分配大块内存（chunk）并切分为等大小的小块（block），
///   利用侵入式空闲链表实现 O(1) 的分配与释放。
/// - ThreadSafeMemoryPool<T, BlockSize>：MemoryPool 的线程安全封装，
///   内部使用 std::mutex 保护所有操作，适用于并发场景。

namespace mempool {

// ============================================================================
// Stats —— 内存池运行时统计指标
//
// 记录内存池生命周期内的分配/释放次数、峰值并发使用量、chunk 数量等，
// 用于性能分析和调优。
// ============================================================================
struct Stats {
    std::size_t total_allocated = 0;   ///< 累计 allocate() 调用次数
    std::size_t total_freed     = 0;   ///< 累计 deallocate() 调用次数
    std::size_t peak_usage      = 0;   ///< 历史最大同时分配块数（峰值并发量）
    std::size_t chunk_count     = 0;   ///< 已分配的底层 chunk 数量
    std::size_t block_size      = 0;   ///< 单个块的字节大小（含对齐填充）
    std::size_t blocks_per_chunk = 0;  ///< 每个 chunk 可容纳的块数
    std::size_t current_usage    = 0;  ///< 当前已分配但未释放的块数
    std::size_t capacity         = 0;  ///< 总容量 = chunk_count * blocks_per_chunk
};

// ============================================================================
// MemoryPool<T, BlockSize>
//
// 针对类型 T 的固定大小块内存池。
//
// 设计思路：
// ---------
// 1. 预分配大块（chunk）：调用 operator new 从操作系统申请一块连续内存（默认 4KB）。
// 2. 切分为等大小的小块（block）：每个 block 大小为 sizeof(T)，并对齐到 alignof(T)。
// 3. 空闲链表（free list）管理：
//    - 每个空闲 block 的内存被复用为 Node 结构体（含 next 指针），
//      从而将空闲块串联成单向链表，无需额外元数据开销。
//    - allocate() 时从链表头部取走一个节点（pop）。
//    - deallocate() 时将被释放的块重新插入链表头部（push）。
//    - LIFO（后进先出）策略使得最近释放的块被优先复用，缓存友好。
// 4. 自动增长：当空闲链表为空时，调用 grow() 向 OS 申请新 chunk，
//    并将其所有 block 加入空闲链表。
//
// 线程安全性：
// -----------
// MemoryPool 本身不是线程安全的。如需跨线程使用，请使用
// ThreadSafeMemoryPool<T, BlockSize>。
//
// 模板参数：
// ---------
// @tparam T         要分配的对象类型。必须满足 sizeof(T) >= sizeof(void*)，
//                   因为空闲链表复用 T 的内存来存储指针。
// @tparam BlockSize  每个 chunk 的大小（字节），默认 4096。
//                    BlockSize 必须 >= sizeof(T)。
// ============================================================================
template <typename T, std::size_t BlockSize = 4096>
class MemoryPool {
    /// 编译期约束：T 的大小必须至少能容纳一个指针（用于空闲链表节点嵌入）
    static_assert(sizeof(T) >= sizeof(void*),
                  "T must be at least pointer-sized for free-list embedding.");
    /// 编译期约束：chunk 必须至少能容纳一个 T 对象
    static_assert(BlockSize >= sizeof(T),
                  "BlockSize must be >= sizeof(T).");

public:
    using value_type = T;    ///< 所管理元素的类型
    using pointer    = T*;   ///< 返回指针类型

    /// @brief 默认构造，创建空内存池（尚未分配任何 chunk）。
    MemoryPool()  = default;

    /// @brief 析构，释放所有 chunk 回操作系统。
    /// @note 调用 release() 释放所有底层内存。
    ~MemoryPool() { release(); }

    // 禁止拷贝和移动，简化所有权语义。
    // 内存池管理原始内存，浅拷贝会导致双重释放等问题。
    MemoryPool(const MemoryPool&)            = delete;
    MemoryPool& operator=(const MemoryPool&) = delete;
    MemoryPool(MemoryPool&&)                 = delete;
    MemoryPool& operator=(MemoryPool&&)      = delete;

    // ------------------------------------------------------------------
    // 公共接口（Public API）
    // ------------------------------------------------------------------

    /// @brief 分配一个 T 对象并默认构造。
    ///
    /// 内部流程：
    /// 1. 检查空闲链表是否为空，若为空则调用 grow() 分配新 chunk。
    /// 2. 从空闲链表头部弹出（pop）一个节点。
    /// 3. 在节点内存上 placement-new 默认构造 T。
    /// 4. 更新统计计数器。
    ///
    /// @return 指向新分配的 T 对象的指针。
    ///         若 grow() 中 OS 分配失败，会抛出 std::bad_alloc。
    pointer allocate() {
        if (m_free_list == nullptr) {
            grow();
        }

        // 从空闲链表弹出头部节点（Pop from free list）
        Node* node = m_free_list;
        m_free_list = node->next;

        // 在原始内存上进行 placement-new 默认构造（Placement-new in the raw storage）
        T* p = reinterpret_cast<T*>(node);
        ::new (static_cast<void*>(p)) T();

        /// 更新统计信息
        ++m_stats.total_allocated;
        ++m_stats.current_usage;
        if (m_stats.current_usage > m_stats.peak_usage) {
            m_stats.peak_usage = m_stats.current_usage;
        }

        return p;
    }

    /// @brief 分配一个 T 对象并使用转发参数构造。
    ///
    /// 与无参 allocate() 的唯一区别是使用完美转发调用 T 的构造函数。
    /// 这样可以支持 T 的任意构造方式（拷贝、移动、多参数等）。
    ///
    /// @tparam Args 构造参数的类型包（可变模板参数）
    /// @param args  转发给 T 构造函数的实参
    /// @return 指向新分配的 T 对象的指针
    template <typename... Args>
    pointer allocate(Args&&... args) {
        if (m_free_list == nullptr) {
            grow();
        }

        Node* node = m_free_list;
        m_free_list = node->next;

        T* p = reinterpret_cast<T*>(node);
        // 使用完美转发调用构造函数
        ::new (static_cast<void*>(p)) T(std::forward<Args>(args)...);

        ++m_stats.total_allocated;
        ++m_stats.current_usage;
        if (m_stats.current_usage > m_stats.peak_usage) {
            m_stats.peak_usage = m_stats.current_usage;
        }

        return p;
    }

    /// @brief 释放之前由 allocate() 返回的对象。
    ///
    /// 内部流程：
    /// 1. 调用 T 的析构函数。
    /// 2. 将块内存重新解释为 Node，插入空闲链表头部（push）。
    /// 3. 更新统计计数器。
    ///
    /// @param p 要释放的指针。若为 nullptr 则直接返回，不做任何操作。
    /// @note 传入不属于本池的指针将导致未定义行为。
    void deallocate(pointer p) noexcept {
        if (!p) return;

        /// 调用析构函数销毁对象
        p->~T();

        /// 将释放的块重新链入空闲链表头部（LIFO 策略）
        Node* node = reinterpret_cast<Node*>(p);
        node->next = m_free_list;
        m_free_list = node;

        ++m_stats.total_freed;
        --m_stats.current_usage;
    }

    /// @brief 获取当前运行时统计信息。
    ///
    /// 返回的 Stats 结构体包含累计分配/释放次数、峰值并发量、
    /// chunk 数量、单个块大小和总容量等信息。
    ///
    /// @return 填充了当前统计值的 Stats 结构体副本。
    Stats getStats() const {
        Stats s = m_stats;
        s.block_size      = sizeof(Storage);
        s.blocks_per_chunk = BlocksPerChunk;
        s.capacity         = m_stats.chunk_count * BlocksPerChunk;
        return s;
    }

    /// @brief 释放所有 chunk 回操作系统。
    ///
    /// 遍历 chunk 链表，逐个调用 ::operator delete 归还内存。
    /// 调用后内存池回到初始空状态，所有之前分配的指针变为悬空指针。
    ///
    /// @warning 仅在确认没有任何活跃分配时调用；否则外部持有的指针将变为悬空。
    void release() {
        Chunk* chunk = m_chunk_list;
        while (chunk) {
            Chunk* next = chunk->next;
            // 使用对齐版 operator delete 释放（与 grow() 中的对齐 new 配对）
            constexpr auto align = std::align_val_t{alignof(Chunk)};
            ::operator delete(static_cast<void*>(chunk), align);
            chunk = next;
        }
        m_chunk_list = nullptr;
        m_free_list  = nullptr;

        /// 重置所有统计计数器
        m_stats.total_allocated = 0;
        m_stats.total_freed     = 0;
        m_stats.peak_usage      = 0;
        m_stats.chunk_count     = 0;
        m_stats.current_usage   = 0;
    }

private:
    // ------------------------------------------------------------------
    // 内部辅助类型（Internal helpers）
    //
    // 设计要点：
    // - Storage：提供对齐到 alignof(T) 的原始存储，大小恰好为 sizeof(T)。
    // - Node：空闲链表节点，复用已释放块的内存存储链表指针。
    // - Chunk：每个 OS 分配块的头结构，后面紧跟 Storage 柔性数组。
    // ------------------------------------------------------------------

    /// @brief 一个块的原始存储，对齐到 alignof(T) 边界。
    ///
    /// 使用 alignas 确保对齐，data 数组的大小恰好等于 sizeof(T)。
    /// 当块空闲时，这块内存被 reinterpret_cast 为 Node 来存储链表指针；
    /// 当块被分配时，使用 placement-new 在这块内存上构造 T。
    struct alignas(alignof(T)) Storage {
        unsigned char data[sizeof(T)];
    };

    /// @brief 空闲链表节点。
    ///
    /// 利用了关键设计：sizeof(T) >= sizeof(void*)，
    /// 因此空闲块的内存足以容纳一个指针大小的 next 字段。
    /// 当块的 T 对象被析构后，其内存被重新解释为 Node，
    /// 从而将释放的块链接到空闲链表中，实现零额外元数据开销。
    struct Node {
        Node* next;  ///< 指向空闲链表中下一个空闲块
    };

    /// @brief Chunk 头部结构。
    ///
    /// 每次 grow() 时，从 OS 分配一整块 BlockSize 字节的内存。
    /// 这块内存的开头存放 Chunk 头部（含 next 指针），
    /// 剩余部分是一个 Storage 柔性数组成员，用于存放实际数据块。
    struct Chunk {
        Chunk* next;       ///< 指向下一个 chunk，构成侵入式单向链表
        Storage blocks[];  ///< 柔性数组（flexible array），存储实际数据块
    };

    /// @brief 计算每个 chunk 可以容纳的块数。
    ///
    /// 从 chunk 总大小中扣除 Chunk 头部的大小，剩余空间按 sizeof(Storage) 均分。
    /// 由于 Storage 已对齐到 alignof(T)，计算结果是安全的。
    static constexpr std::size_t BlocksPerChunk =
        (BlockSize - sizeof(Chunk)) / sizeof(Storage);

    /// @brief 从操作系统分配一个新的 chunk，并将其所有 block 加入空闲链表。
    ///
    /// 这是自动增长机制的核心：
    /// 1. 使用 C++17 对齐版 ::operator new 分配 BlockSize 字节。
    ///    对齐要求为 alignof(Chunk)，确保对过度对齐类型（如 alignas(64)）
    ///    也能正确工作。
    /// 2. 将 chunk 头插入 m_chunk_list 链表（头部插入）。
    /// 3. 遍历 chunk 中的所有 Storage 块，将它们逐个解释为 Node 并
    ///    推入空闲链表头部（同样是 LIFO 策略，从后往前插入到头部）。
    /// 4. 递增 chunk 计数器。
    ///
    /// @throws std::bad_alloc 当 OS 内存不足时抛出。
    void grow() {
        /// 使用对齐版 operator new，确保 chunk 满足对齐要求
        constexpr auto align = std::align_val_t{alignof(Chunk)};
        void* raw = ::operator new(BlockSize, align);
        if (!raw) {
            throw std::bad_alloc();
        }

        Chunk* chunk = static_cast<Chunk*>(raw);
        /// 头部插入到 chunk 链表（Head-insert into chunk list）
        chunk->next  = m_chunk_list;
        m_chunk_list = chunk;

        /// 将 chunk 中的所有 Storage 块切分为空闲链表节点（Carve blocks into the free list）
        Storage* base = chunk->blocks;
        for (std::size_t i = 0; i < BlocksPerChunk; ++i) {
            Node* node = reinterpret_cast<Node*>(&base[i]);
            node->next = m_free_list;
            m_free_list = node;
        }

        ++m_stats.chunk_count;
    }

    // ------------------------------------------------------------------
    // 成员变量（Data members）
    // ------------------------------------------------------------------

    Chunk* m_chunk_list = nullptr;  ///< chunk 链表头指针，所有 OS 分配的 chunk 组成单向链表
    Node*  m_free_list  = nullptr;  ///< 空闲链表头指针，所有空闲块通过 Node::next 串联
    Stats  m_stats;                 ///< 运行时统计信息
};

// ============================================================================
// ThreadSafeMemoryPool<T, BlockSize>
//
// MemoryPool 的线程安全封装。
//
// 设计思路：
// ---------
// 通过组合方式（composition）包装 MemoryPool，所有公共接口内部
// 使用 std::lock_guard<std::mutex> 加锁保护。这是一种粗粒度锁策略：
// - 优点：实现简单、正确性易于保证、争用不高时性能足够。
// - 缺点：高争用场景下可能成为瓶颈。未来可考虑无锁或 per-bucket 加锁。
//
// 锁策略细节：
// - allocate() / deallocate()：每次调用都获取互斥锁，操作完成后自动释放。
// - getStats()：虽然是只读操作，但也需要加锁以保证读到一致性快照（m_mutex 声明为 mutable 以支持此场景）。
// - release()：加锁后执行，确保不会与并发 allocate/deallocate 产生竞态。
//
// @tparam T         要分配的对象类型
// @tparam BlockSize  每个 chunk 的大小（字节），默认 4096
// ============================================================================
template <typename T, std::size_t BlockSize = 4096>
class ThreadSafeMemoryPool {
public:
    using value_type = T;
    using pointer    = T*;

    ThreadSafeMemoryPool()  = default;
    ~ThreadSafeMemoryPool() = default;

    // 禁止拷贝和移动
    ThreadSafeMemoryPool(const ThreadSafeMemoryPool&)            = delete;
    ThreadSafeMemoryPool& operator=(const ThreadSafeMemoryPool&) = delete;
    ThreadSafeMemoryPool(ThreadSafeMemoryPool&&)                 = delete;
    ThreadSafeMemoryPool& operator=(ThreadSafeMemoryPool&&)      = delete;

    /// @brief 线程安全地分配一个 T 对象并默认构造。
    /// @return 指向新分配的 T 对象的指针
    pointer allocate() {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_pool.allocate();
    }

    /// @brief 线程安全地分配一个 T 对象并使用转发参数构造。
    /// @tparam Args 构造参数类型包
    /// @param args  转发给 T 构造函数的实参
    /// @return 指向新分配的 T 对象的指针
    template <typename... Args>
    pointer allocate(Args&&... args) {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_pool.allocate(std::forward<Args>(args)...);
    }

    /// @brief 线程安全地释放一个对象。
    /// @param p 要释放的指针
    void deallocate(pointer p) noexcept {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_pool.deallocate(p);
    }

    /// @brief 线程安全地获取统计信息。
    /// @return 当前统计快照
    Stats getStats() const {
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_pool.getStats();
    }

    /// @brief 线程安全地释放所有内存。
    void release() {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_pool.release();
    }

private:
    /// 互斥锁声明为 mutable，以便在 const 成员函数（如 getStats）中加锁
    mutable std::mutex m_mutex;
    MemoryPool<T, BlockSize> m_pool;  ///< 底层的非线程安全内存池
};

} // namespace mempool

#endif // MEMPOOL_ALLOCATOR_HPP
