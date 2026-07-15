# cpp-memory-pool

一个纯头文件（header-only）、基于 C++17 的固定大小块内存池和 Slab 分配器，适用于高性能应用场景。

## 特性

- **MemoryPool\<T, BlockSize\>** —— 针对单一类型 `T` 的固定大小块分配器。预先从操作系统分配大块内存（chunk），将其切分为通过空闲链表管理的小块，并通过嵌入式指针复用已释放的块（零每块元数据开销）。
- **ThreadSafeMemoryPool\<T\>** —— `MemoryPool` 的开箱即用线程安全封装，内部使用 `std::mutex` 保护。适用于并发负载场景。
- **SlabAllocator** —— 多尺寸级别的 Slab 分配器，预配置了 8 个尺寸桶（8、16、32、64、128、256、512、1024 字节）。自动选择合适的 slab；对超大分配请求自动回退到 `malloc`/`free`。可选线程安全支持。
- **自动增长** —— 内存池按需增长。当空闲链表耗尽时，自动从操作系统分配新的 chunk。
- **统计信息** —— 每个池都暴露 `getStats()` 方法，返回分配/释放次数、峰值并发量、chunk 数量和容量等信息。
- **零依赖** —— 纯 C++17 标准库实现。纯头文件，集成只需一个 `#include`。
- **跨平台** —— 支持 Windows、Linux 和 macOS，兼容任何 C++17 编译器（MSVC 2017+、GCC 8+、Clang 7+）。

## 构建

```bash
mkdir build && cd build
cmake .. -DCMAKE_BUILD_TYPE=Release
cmake --build .
```

### 构建选项

| 选项              | 默认值  | 说明                     |
|-------------------|---------|--------------------------|
| `BUILD_EXAMPLES`  | ON      | 构建示例程序              |
| `BUILD_TESTS`     | ON      | 构建并注册测试            |

### 运行示例

```bash
./examples/example_main
```

### 运行测试

```bash
ctest --output-on-failure
```

## 快速入门

### MemoryPool（单一类型）

```cpp
#include <mempool/allocator.hpp>

struct Particle {
    float x, y, z;
    Particle(float x = 0, float y = 0, float z = 0) : x(x), y(y), z(z) {}
};

int main() {
    mempool::MemoryPool<Particle, 8192> pool;

    // 分配并构造
    Particle* p = pool.allocate(1.0f, 2.0f, 3.0f);

    // 使用 p ...

    // 释放（析构对象并归还到池中）
    pool.deallocate(p);

    // 查看统计信息
    auto stats = pool.getStats();
    // stats.total_allocated, stats.peak_usage, stats.chunk_count, ...
}
```

### 线程安全池

```cpp
#include <mempool/allocator.hpp>
#include <thread>

mempool::ThreadSafeMemoryPool<int, 4096> pool;

std::thread t1([&] {
    for (int i = 0; i < 1000; ++i) {
        auto* p = pool.allocate(i);
        pool.deallocate(p);
    }
});

std::thread t2([&] { /* 相同的分配/释放模式 */ });
t1.join(); t2.join();
```

### SlabAllocator（变长分配）

```cpp
#include <mempool/slab_allocator.hpp>

mempool::SlabAllocator<false> slab;  // false = 非线程安全

void* a = slab.allocate(64);       // 从 64 字节桶中分配
void* b = slab.allocate(5000);     // 超大 → 回退到 malloc

slab.deallocate(a, 64);
slab.deallocate(b, 5000);

// 线程安全版本：
mempool::SlabAllocator<true> safe_slab;
```

## 架构

```
Chunk（操作系统分配块，例如 4KB）
+------------------+
| Chunk 头部        | → 指向兄弟 chunk 的 next 指针
+------------------+
| Block 0 (sizeof T)| → 空闲时作为空闲链表节点，分配时存储 T 的数据
| Block 1           |
| ...               |
| Block N-1         |
+------------------+
```

- 每个 chunk 包含一个 `Chunk::next` 指针，构成池中所有 chunk 的侵入式链表。
- 空闲块在原本存放 `T` 的空间中存储一个 `Node*` 指针，将它们串联成单向空闲链表。
- `allocate()` 从空闲链表头部取出一个块；`deallocate()` 将其放回。
- 当空闲链表耗尽时，`grow()` 分配一个新的操作系统 chunk，并将其所有块推入空闲链表。

## 性能基准测试

以下是在 Intel i7-13700K、Windows 11、MSVC 2022、Release/x64 环境下的大致测试结果：

| 操作（10 万次迭代）                 | 耗时      | 相对性能 |
|-------------------------------------|-----------|----------|
| `MemoryPool::allocate/deallocate`   | ~1.2 ms   | 1.0x     |
| `new` / `delete`                    | ~8.5 ms   | 0.14x    |

对于游戏循环、粒子系统和高频交易中常见的"分配一个/释放一个"模式，MemoryPool 比 `new`/`delete` 快约 **7 倍**。

## 许可证

MIT —— 详见 [LICENSE](./LICENSE) 文件。
