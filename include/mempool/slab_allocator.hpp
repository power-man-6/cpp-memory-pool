#ifndef MEMPOOL_SLAB_ALLOCATOR_HPP
#define MEMPOOL_SLAB_ALLOCATOR_HPP

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <new>
#include <type_traits>
#include <variant>
#include <vector>

/// @file slab_allocator.hpp
/// @brief 多级 Slab 分配器，为常见分配大小维护独立的空闲链表。
///
/// SlabAllocator 针对不同大小的分配请求维护多个空闲链表（slab），
/// 每个链表对应一个预定义的尺寸级别（8、16、32、64、128、256、512、1024 字节）。
/// 超过最大 slab 尺寸的请求直接回退到 std::malloc / std::free。
/// 通过模板参数 ThreadSafe 可选地启用线程安全（内部使用 std::mutex）。

namespace mempool {

// ============================================================================
// SlabAllocator
//
// 一个多级 Slab 分配器，为常见的分配大小维护独立的空闲链表。
//
// 设计思路：
// ---------
// 1. **Slab 分级策略（Size Classes）**：
//    预定义了 8 个尺寸级别：8, 16, 32, 64, 128, 256, 512, 1024 字节。
//    每个级别都是 2 的幂次，覆盖了从小对象到大对象的常见分配需求。
//    当请求大小 n 落在某个级别区间内（如 33 ≤ n ≤ 64）时，
//    向上取整到该区间的上限（64），从对应 slab 中分配。
//    这种"向上对齐到最近的 slab"策略可能存在少量内部碎片，
//    但极大地简化了空闲链表管理并提高了分配速度。
//
// 2. **空闲链表管理**：
//    每个尺寸级别维护一个独立的单向空闲链表。
//    空闲块的头部被复用为 Node 结构体（包含 next 指针），
//    因此每个空闲块仅需 sizeof(void*) 字节的元数据开销，
//    而这些开销"借用"的是空闲块自身的空间，实际运行时无额外内存开销。
//    分配时从链表头部取走块（pop），释放时插回链表头部（push），
//    LIFO 策略保证了缓存热块优先复用。
//
// 3. **超大对象回退（Oversized Fallback）**：
//    对于超过 1024 字节的分配请求，slabIndex() 返回 -1，
//    此时 allocate() 直接调用 std::malloc，deallocate() 直接调用 std::free。
//    这种混合策略保证了对任意大小的分配请求都能正确处理，
//    不受 slab 尺寸上限的限制。
//
// 4. **自动增长**：
//    当某个尺寸级别的空闲链表为空时，grow() 从 OS 分配一个新的 chunk，
//    该 chunk 包含 m_blocks_per_slab 个该级别大小的块，
//    所有块被一次性推入空闲链表。默认每 chunk 含 64 个块。
//
// 5. **零开销条件锁（Thread Safety）**：
//    线程安全通过模板参数 ThreadSafe 在编译期选择。
//    当 ThreadSafe == false 时，MaybeLock 是一个空类型（EmptyLock），
//    编译器会完全优化掉所有锁相关代码，实现零运行时开销。
//    当 ThreadSafe == true 时，MaybeLock 持有的是一把 std::lock_guard<std::mutex>，
//    确保所有操作互斥。采用单一互斥锁的粗粒度策略，实现简单且正确性易于验证。
//    m_mutex 在 ThreadSafe == false 时是一个 std::monostate 空对象，
//    同样不产生任何运行时开销。
//
// @tparam ThreadSafe 是否启用线程安全，默认 false
// ============================================================================

/// 预定义的尺寸级别 —— 8 到 1024 的 2 的幂次。
/// 每个请求大小向上取整到最近（不小于）的级别。
constexpr std::size_t SlabSizeClasses[] = {8, 16, 32, 64, 128, 256, 512, 1024};
constexpr std::size_t NumSlabClasses    = sizeof(SlabSizeClasses) / sizeof(SlabSizeClasses[0]);

/// 每个 slab 级别每次 grow() 时默认分配的块数。
/// 可根据使用场景调整：增大此值可减少 OS 调用频率但增加内存占用。
constexpr std::size_t DefaultBlocksPerSlab = 64;

template <bool ThreadSafe = false>
class SlabAllocator {
public:
    /// @brief 构造 SlabAllocator。
    /// @param blocks_per_slab 每次 grow() 时每个 slab 级别的块数。
    ///                        默认值为 DefaultBlocksPerSlab（64）。
    ///                        应根据使用场景预估的分配频率来调整此值。
    explicit SlabAllocator(std::size_t blocks_per_slab = DefaultBlocksPerSlab)
        : m_blocks_per_slab(blocks_per_slab)
    {
        /// 将所有空闲链表初始化为空
        for (auto& list : m_free_lists) {
            list = nullptr;
        }
    }

    /// @brief 析构，释放所有 slab 内存回操作系统。
    ~SlabAllocator() { release(); }

    // 禁止拷贝和移动
    SlabAllocator(const SlabAllocator&)            = delete;
    SlabAllocator& operator=(const SlabAllocator&) = delete;
    SlabAllocator(SlabAllocator&&)                 = delete;
    SlabAllocator& operator=(SlabAllocator&&)      = delete;

    // ------------------------------------------------------------------
    // 公共接口（Public API）
    // ------------------------------------------------------------------

    /// @brief 分配 size 字节的内存。
    ///
    /// 内部流程：
    /// 1. 若 size == 0，返回 nullptr。
    /// 2. 调用 slabIndex(size) 查找合适的 slab 级别。
    /// 3. 若级别为 -1（size > 1024），回退到 std::malloc。
    /// 4. 若对应 slab 的空闲链表为空，调用 grow() 分配新 chunk。
    /// 5. 从空闲链表头部弹出节点（pop），更新统计，返回指针。
    ///
    /// @param size 请求分配的字节数。若为 0，返回 nullptr。
    /// @return 指向分配内存的指针（未初始化），或 size==0 时返回 nullptr。
    /// @throws std::bad_alloc 当 OS 内存不足时（非回退路径）。
    void* allocate(std::size_t size) {
        if (size == 0) return nullptr;

        /// 条件加锁（若 ThreadSafe==true 则加锁，否则为空操作）
        MaybeLock lock(*this);

        // 查找合适的 slab 级别（Find the appropriate slab index）
        int idx = slabIndex(size);
        if (idx < 0) {
            // 超过最大 slab 尺寸 —— 回退到 malloc（Oversized — fall back to malloc）
            m_oversized_allocated.fetch_add(1, std::memory_order_relaxed);
            return std::malloc(size);
        }

        // 确保该尺寸级别的空闲链表有可用块（Ensure the free list for this size class has a block）
        if (m_free_lists[idx] == nullptr) {
            grow(idx);
        }

        /// 从空闲链表头部弹出节点（pop）
        Node* node = m_free_lists[idx];
        m_free_lists[idx] = node->next;

        ++m_total_allocated;
        ++m_current_usage;
        if (m_current_usage > m_peak_usage) {
            m_peak_usage = m_current_usage;
        }

        return static_cast<void*>(node);
    }

    /// @brief 释放之前由 allocate() 返回的内存。
    ///
    /// 内部流程：
    /// 1. 若 ptr 为 nullptr 或 size 为 0，直接返回。
    /// 2. 查找 slab 级别；若为 oversize，调用 std::free 并返回。
    /// 3. 将内存块重新解释为 Node，推入对应 slab 的空闲链表头部（push）。
    ///
    /// @param ptr  要释放的指针
    /// @param size 该指针当初分配时请求的大小。
    ///             必须与 allocate() 时传递的 size 一致，
    ///             因为 size 决定了回收到哪个 slab 级别。
    void deallocate(void* ptr, std::size_t size) noexcept {
        if (!ptr || size == 0) return;

        MaybeLock lock(*this);

        int idx = slabIndex(size);
        if (idx < 0) {
            // 超大对象直接 free（Oversized — free directly）
            std::free(ptr);
            m_oversized_freed.fetch_add(1, std::memory_order_relaxed);
            return;
        }

        /// 将释放的块重新链入对应 slab 的空闲链表头部（Push onto free list）
        Node* node = static_cast<Node*>(ptr);
        node->next = m_free_lists[idx];
        m_free_lists[idx] = node;

        ++m_total_freed;
        --m_current_usage;
    }

    /// @brief 释放所有 slab 内存回操作系统。
    ///
    /// 遍历每个 slab 级别的 chunk 链表，逐个调用 std::free 释放。
    /// 调用后所有通过 allocate() 获得的指针变为悬空指针。
    ///
    /// @warning 仅在确认没有任何活跃分配时调用。
    void release() {
        MaybeLock lock(*this);

        for (std::size_t i = 0; i < NumSlabClasses; ++i) {
            Chunk* c = m_chunk_lists[i];
            while (c) {
                Chunk* next = c->next;
                std::free(c);
                c = next;
            }
            m_chunk_lists[i] = nullptr;
            m_free_lists[i]  = nullptr;
        }

        /// 重置所有统计计数器
        m_total_allocated      = 0;
        m_total_freed          = 0;
        m_peak_usage           = 0;
        m_current_usage        = 0;
        m_oversized_allocated  = 0;
        m_oversized_freed      = 0;
    }

    // ------------------------------------------------------------------
    // 统计信息（Statistics）
    // ------------------------------------------------------------------

    /// @brief Slab 分配器的统计信息结构。
    ///
    /// 记录了累计分配/释放次数、峰值并发使用量、chunk 数量、
    /// 以及超大对象（回退到 malloc/free）的分配/释放次数。
    struct SlabStats {
        std::size_t total_allocated      = 0;  ///< 累计 slab 分配次数
        std::size_t total_freed          = 0;  ///< 累计 slab 释放次数
        std::size_t peak_usage           = 0;  ///< 历史最大同时分配块数
        std::size_t current_usage        = 0;  ///< 当前已分配但未释放的块数
        std::size_t oversized_allocated  = 0;  ///< 累计超大对象分配次数（回退到 malloc）
        std::size_t oversized_freed      = 0;  ///< 累计超大对象释放次数（回退到 free）
        std::size_t chunk_count          = 0;  ///< 所有 slab 级别的 chunk 总数
    };

    /// @brief 获取当前统计信息快照。
    ///
    /// 遍历所有 slab 级别的 chunk 链表以统计 chunk_count。
    /// oversized_allocated 和 oversized_freed 使用 relaxed 内存序读取，
    /// 在高并发下可能略微滞后，但保证无数据竞争。
    ///
    /// @return 填充了当前统计值的 SlabStats 副本。
    SlabStats getStats() const {
        MaybeLock lock(*this);
        SlabStats s;
        s.total_allocated     = m_total_allocated;
        s.total_freed         = m_total_freed;
        s.peak_usage          = m_peak_usage;
        s.current_usage       = m_current_usage;
        s.oversized_allocated = m_oversized_allocated.load(std::memory_order_relaxed);
        s.oversized_freed     = m_oversized_freed.load(std::memory_order_relaxed);
        /// 遍历所有 slab 级别的 chunk 链表，统计 chunk 总数
        for (auto* c : m_chunk_lists) {
            for (const Chunk* cur = c; cur; cur = cur->next) {
                ++s.chunk_count;
            }
        }
        return s;
    }

    /// @brief 根据分配大小查找对应的 slab 级别。
    ///
    /// 查找算法：线性遍历 SlabSizeClasses 数组，返回第一个 size <= SlabSizeClasses[i] 的索引 i。
    /// 这相当于"向上取整到最近的 slab 尺寸级别"。
    ///
    /// 例如：slabIndex(20) 返回 2（对应 32 字节级别，因为 16 < 20 ≤ 32）。
    ///       slabIndex(64) 返回 3（正好落在 64 字节级别）。
    ///
    /// @param size 请求的分配大小（字节）
    /// @return 对应的 slab 级别索引（0-based），若 size > 1024 则返回 -1（表示 oversize）
    static int slabIndex(std::size_t size) noexcept {
        for (std::size_t i = 0; i < NumSlabClasses; ++i) {
            if (size <= SlabSizeClasses[i]) {
                return static_cast<int>(i);
            }
        }
        return -1; // 超过最大 slab 级别，标记为 oversize
    }

private:
    // ------------------------------------------------------------------
    // 内部辅助类型（Internals）
    // ------------------------------------------------------------------

    /// @brief 空闲链表节点。
    ///
    /// 占用 sizeof(void*) 字节，复用空闲块的开头部分存储 next 指针。
    /// 当块被分配出去时，这 sizeof(void*) 字节被覆盖为用户数据。
    struct Node {
        Node* next;  ///< 指向同级别 slab 空闲链表中的下一个空闲块
    };

    /// @brief Slab 级 Chunk 结构。
    ///
    /// 每个 slab 级别的每次 grow() 调用都会分配一个 Chunk。
    /// data 是一个柔性数组成员（flexible array），
    /// 其实际大小取决于 m_blocks_per_slab * SlabSizeClasses[idx]。
    struct Chunk {
        Chunk* next;          ///< 指向下一个同级别 chunk，构成侵入式单向链表
        unsigned char data[]; ///< 柔性数组，大小由 grow() 运行时确定
    };

    /// @brief 为指定 slab 级别分配一个新的 chunk 并链入空闲链表。
    ///
    /// 计算 chunk 所需总大小（头部 + m_blocks_per_slab 个该级别大小的块），
    /// 调用 std::malloc 分配，将 chunk 头插入同级别 chunk 链表头部，
    /// 然后遍历所有块，将它们逐个推入空闲链表头部（LIFO 插入顺序）。
    ///
    /// @param idx slab 级别索引，0 <= idx < NumSlabClasses
    /// @throws std::bad_alloc 当 malloc 返回 nullptr 时
    void grow(int idx) {
        std::size_t block_size   = SlabSizeClasses[idx];  // 该级别的块大小
        std::size_t total_blocks = m_blocks_per_slab;      // 每 chunk 的块数
        /// chunk 总大小 = Chunk 头 + 所有块的存储空间
        std::size_t chunk_size   = sizeof(Chunk) + total_blocks * block_size;

        void* raw = std::malloc(chunk_size);
        if (!raw) {
            throw std::bad_alloc();
        }

        Chunk* chunk = static_cast<Chunk*>(raw);
        /// 头部插入到同级别 chunk 链表
        chunk->next  = m_chunk_lists[idx];
        m_chunk_lists[idx] = chunk;

        /// 将 chunk 中的数据区域切分为节点，逐块推入空闲链表（Carve blocks and push onto the free list）
        unsigned char* base = chunk->data;
        for (std::size_t i = 0; i < total_blocks; ++i) {
            Node* node = reinterpret_cast<Node*>(base + i * block_size);
            node->next = m_free_lists[idx];
            m_free_lists[idx] = node;
        }
    }

    // ------------------------------------------------------------------
    // 条件锁辅助类（Conditional locking helper — zero-overhead when ThreadSafe == false）
    //
    // 设计要点：
    // - 当 ThreadSafe == true 时：MaybeLock 持有一个 std::lock_guard<std::mutex>，
    //   构造时加锁，析构时解锁（RAII）。
    // - 当 ThreadSafe == false 时：MaybeLock 持有一个 EmptyLock（空类型），
    //   构造和析构均为空操作，编译器完全优化掉。
    // - 利用模板特化（SFINAE 条件构造函数）在编译期选择不同的行为。
    //   这保证了"不为不使用的特性付出代价"的 C++ 零开销抽象原则。
    // ------------------------------------------------------------------

    class MaybeLock {
    public:
        /// @brief 线程安全版本构造函数：加锁。
        /// 仅在 ThreadSafe == true 时启用（通过 SFINAE enable_if）。
        template <bool TS = ThreadSafe>
        explicit MaybeLock(typename std::enable_if<TS, SlabAllocator&>::type owner)
            : m_lock(owner.m_mutex) {}

        /// @brief 非线程安全版本构造函数：空操作。
        /// 仅在 ThreadSafe == false 时启用。
        template <bool TS = ThreadSafe>
        explicit MaybeLock(typename std::enable_if<!TS, SlabAllocator&>::type /*owner*/)
        {}

    private:
        /// 空锁类型：当线程安全关闭时使用，不占任何空间（得益于空基类优化 EBO）
        struct EmptyLock {};
        /// 根据 ThreadSafe 编译期选择锁类型：
        ///   ThreadSafe == true  → std::lock_guard<std::mutex>（真正的互斥锁守卫）
        ///   ThreadSafe == false → EmptyLock（空占位符，零开销）
        using LockType = typename std::conditional<
            ThreadSafe,
            std::lock_guard<std::mutex>,
            EmptyLock
        >::type;
        LockType m_lock;
    };

    // 声明为友元以便 MaybeLock 访问 SlabAllocator 的私有成员（如 m_mutex）
    friend class MaybeLock;

    // ------------------------------------------------------------------
    // 成员变量（Data members）
    // ------------------------------------------------------------------

    std::size_t m_blocks_per_slab;  ///< 每个 slab 级别每次 grow() 分配的块数

    /// 各尺寸级别的空闲链表头指针数组，索引对应 SlabSizeClasses
    Node*  m_free_lists[NumSlabClasses]  = {};
    /// 各尺寸级别的 chunk 链表头指针数组
    Chunk* m_chunk_lists[NumSlabClasses] = {};

    /// 超大对象（回退到 malloc/free）的分配/释放计数。
    /// 使用 atomic 以支持无锁读取（即使在非线程安全模式下也无副作用）。
    std::atomic<std::size_t> m_oversized_allocated{0};
    std::atomic<std::size_t> m_oversized_freed{0};

    std::size_t m_total_allocated = 0;  ///< 累计 slab 分配次数
    std::size_t m_total_freed     = 0;  ///< 累计 slab 释放次数
    std::size_t m_peak_usage      = 0;  ///< 历史最大同时分配块数
    std::size_t m_current_usage   = 0;  ///< 当前已分配但未释放的块数

    /// 互斥锁 —— 当 ThreadSafe == false 时是 std::monostate（空对象，零开销）。
    /// 声明为 mutable 以支持 const 成员函数（如 getStats、slabIndex 等）加锁。
    mutable typename std::conditional<
        ThreadSafe,
        std::mutex,
        std::monostate
    >::type m_mutex;
};

} // namespace mempool

#endif // MEMPOOL_SLAB_ALLOCATOR_HPP
