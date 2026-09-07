/********************************************************************************
 * Copyright (c) 2025-2026 SlickQuant
 * All rights reserved
 *
 * This file is part of the slick-object-pool. Redistribution and use in source and
 * binary forms, with or without modification, are permitted exclusively under
 * the terms of the MIT license which is available at
 * https://github.com/SlickQuant/slick-object-pool/blob/main/LICENSE
 *
 ********************************************************************************/

#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <type_traits>

namespace slick {

/**
 * @file object_pool.hpp
 * @brief Lock-free, cache-optimized object pool for high-performance allocation
 *
 * @details
 * This object pool implementation provides:
 * - Lock-free multi-producer multi-consumer (MPMC) architecture
 * - Cache-line aligned hot counters that eliminate false sharing
 * - O(1) allocation and deallocation with a minimal atomic hot path
 * - Zero external dependencies (standard library only)
 * - Automatic heap allocation fallback when the pool is exhausted
 * - A per-thread object_pool_cache<T> helper to amortize shared-atomic costs
 *
 * @section memory_layout Memory Layout
 *
 * @code
 * [Cache Line 0: reserved_     Producers (single fetch_add on free)]
 * [Cache Line 1: consumed_     Consumers (single CAS on allocate)]
 * [Heap:         control_      Ring buffer slot sequences]
 * [Heap:         free_objects_ Pooled object pointers]
 * [Heap:         buffer_       The pooled objects themselves]
 * @endcode
 *
 * @section algorithm_sketch Algorithm Sketch
 *
 * Both counters are monotonically increasing 64-bit sequence numbers; the ring
 * position of a publication is always `sequence & (size-1)`. Because the pool
 * can hold at most `size()` objects, a producer can never lap a consumer: a
 * slot is only overwritten after the object it previously held has been
 * consumed. This lets the producer publish unconditionally while the
 * consumer's fast path checks only one counter and one slot:
 *
 * @code
 *   ci     = consumed_.load(relaxed)
 *   stored = control_[ci & mask_].data_index.load(acquire)
 *   if (stored == ci) { read payload; claim slot with a single CAS }
 * @endcode
 *
 * @section thread_safety Thread Safety
 * - Multiple threads can call allocate()/try_allocate() concurrently (lock-free)
 * - Multiple threads can call free()/try_free() concurrently (lock-free)
 * - A single thread may wrap the pool in an object_pool_cache<T> to batch traffic
 * - reset() is NOT thread-safe
 *
 * @section example Example Usage
 * @code
 * slick::object_pool<MyStruct> pool(1024);
 * auto* obj = pool.allocate();
 * obj->field = value;
 * pool.free(obj);
 *
 * // Lower-contention access from hot threads:
 * slick::object_pool_cache<MyStruct> cache(pool);
 * auto* c = cache.allocate();
 * cache.free(c);   // stays in the local cache, not the shared pool
 * @endcode
 *
 * @tparam T Object type to pool
 *
 * @author SlickQuant
 * @version 0.2.0
 * @date 2026
 * @copyright MIT License
 */
template<typename T>
class ObjectPool {
    // Type safety check: T must be default constructible
    static_assert(std::is_default_constructible_v<T>,
        "T must be default constructible");

// Deliberately not std::hardware_destructive_interference_size. Its value tracks -mtune
// and -mcpu, so two translation units built with different flags would disagree about
// alignof(SlickQueue<T>) and its member offsets - an ODR violation in a header-only
// library, where every consumer compiles this fresh with whatever flags it uses. That is
// exactly what GCC's -Winterference-size reports, and its advice is to define the
// constant yourself; a warning raised in a header is also the consumer's problem, not
// only ours, so suppressing it rather than fixing it would push it downstream into
// builds that may use -Werror.
//
// This is a local-padding constant, not part of the shared-memory contract: HEADER_SIZE
// and sizeof(slot) fix that layout independently, so the value may differ per platform
// without breaking a segment shared between them.
#if defined(__APPLE__) && defined(__aarch64__)
    static constexpr size_t CACHE_LINE_SIZE = 128;  // Apple silicon reports 128
#else
    static constexpr size_t CACHE_LINE_SIZE = 64;
#endif

    /**
     * @brief Ring buffer slot metadata
     * @details Tracks the absolute publication sequence of the item in this slot.
     * A slot holds a consumable item exactly when data_index == the consumer's
     * position, so availability is a plain 64-bit comparison.
     */
    struct slot {
        std::atomic_uint_fast64_t data_index{ std::numeric_limits<uint64_t>::max() };  ///< Absolute sequence of the item published here
    };

    // Hot counters live on separate cache lines so producers and consumers never
    // invalidate each other's lines. Both are plain 64-bit atomics (no 128-bit
    // cmpxchg16b anywhere in the fast path).
    alignas(CACHE_LINE_SIZE) std::atomic_uint_fast64_t reserved_{ 0 };  ///< Producer counter: next free sequence (own cache line)
    alignas(CACHE_LINE_SIZE) std::atomic_uint_fast64_t consumed_{ 0 };  ///< Consumer counter: next allocate sequence (own cache line)

    // Diagnostics. On its own line because it is written on the (already slow)
    // heap-fallback path, and must not invalidate the line holding size_/mask_,
    // which every operation reads.
    alignas(CACHE_LINE_SIZE) std::atomic_uint_fast64_t heap_fallbacks_{ 0 };  ///< Times allocate() had to go to the heap

    // Object storage
    uint32_t size_ = 0;                        ///< Pool capacity (must be power of 2)
    uint32_t mask_ = 0;                        ///< Bitmask for index wrapping (size_ - 1)
    T* buffer_ = nullptr;                      ///< Array of pooled objects
    intptr_t lower_bound_ = 0;                 ///< Lower address bound for pool ownership check
    intptr_t upper_bound_ = 0;                 ///< Upper address bound for pool ownership check
    std::atomic<T*>* free_objects_ = nullptr;  ///< Ring of pointers to free objects (atomic for safe publication)
    slot* control_ = nullptr;                  ///< Ring buffer control slots

public:
    /// The pooled object type
    using value_type = T;

    /**
     * @brief Construct a new object pool
     *
     * @details
     * Creates a new object pool. The pool size must be a power of 2 for
     * efficient bit-masking operations, and is enforced at runtime. All
     * objects are pre-allocated and value-initialized exactly once; their
     * lifetime spans the pool's lifetime, so re/allocate never constructs.
     * A recycled object therefore still carries the state its previous user
     * left behind - see allocate().
     *
     * @param size Pool capacity (must be a power of 2)
     *
     * @throws std::runtime_error If size is 0 or not a power of 2
     *
     * @post Pool is ready for concurrent allocate/free operations
     *
     * @par Example
     * @code
     * slick::object_pool<MyStruct> pool(256);
     * @endcode
     */
    explicit ObjectPool(uint32_t size) {
        if (!size || (size & (size - 1))) {
            throw std::runtime_error("object_pool size must be a power of 2 (got " + std::to_string(size) + ")");
        }
        size_ = size;
        mask_ = size - 1;

        // Local unique_ptrs guarantee cleanup if any allocation throws.
        // T[size_]() value-initializes, matching the new T() used by the heap
        // fallback in allocate(); with plain new T[size_] a pooled POD would
        // start out indeterminate while a heap-fallback one came back zeroed.
        std::unique_ptr<T[]> buffer(new T[size_]());
        std::unique_ptr<std::atomic<T*>[]> free_objects(new std::atomic<T*>[size_]);
        std::unique_ptr<slot[]> control(new slot[size_]);

        // Publish every object exactly once. Ring slot i (sequence i) holds
        // buffer_[i], so a fresh pool is fully available to the first consumer.
        for (uint32_t i = 0; i < size_; ++i) {
            free_objects[i].store(&buffer[i], std::memory_order_relaxed);
            control[i].data_index.store(static_cast<uint64_t>(i), std::memory_order_relaxed);
        }

        lower_bound_ = reinterpret_cast<intptr_t>(&buffer[0]);
        upper_bound_ = reinterpret_cast<intptr_t>(&buffer[mask_]);

        reserved_.store(size_, std::memory_order_relaxed);  // next free sequence
        consumed_.store(0, std::memory_order_relaxed);      // next allocate sequence

        buffer_ = buffer.release();
        free_objects_ = free_objects.release();
        control_ = control.release();
    }

    /**
     * @brief Destructor - cleans up all resources
     */
    ~ObjectPool() noexcept {
        delete[] control_;
        delete[] free_objects_;
        delete[] buffer_;
        control_ = nullptr;
        free_objects_ = nullptr;
        buffer_ = nullptr;
    }

    // Delete copy and move operations
    ObjectPool(const ObjectPool&) = delete;
    ObjectPool& operator=(const ObjectPool&) = delete;
    ObjectPool(ObjectPool&&) = delete;
    ObjectPool& operator=(ObjectPool&&) = delete;

    /**
     * @brief Get pool capacity
     * @return Maximum number of objects the pool can hold
     */
    uint32_t size() const noexcept {
        return size_;
    }

    /**
     * @brief Approximate number of objects currently available in the pool
     *
     * @details
     * Diagnostic helper: `reserved_ - consumed_`, saturated into [0, size()].
     * Both counters are read without synchronization, so under concurrent
     * traffic the result is a recent estimate, not a snapshot - by the time it
     * is returned another thread may already have changed it. It is intended
     * for monitoring and tests, not for deciding whether an allocate() will
     * succeed; use try_allocate() for that.
     *
     * @return Objects available, in [0, size()]
     */
    uint32_t available() const noexcept {
        // consumed_ is read first so that the (later) reserved_ read tends to
        // over- rather than under-estimate; the subtraction is guarded anyway.
        const uint64_t c = consumed_.load(std::memory_order_relaxed);
        const uint64_t r = reserved_.load(std::memory_order_relaxed);
        if (r <= c) {
            return 0;
        }
        const uint64_t n = r - c;
        return n > size_ ? size_ : static_cast<uint32_t>(n);
    }

    /**
     * @brief How many times allocate() has fallen back to the heap
     *
     * @details
     * Every increment means the pool was empty and `allocate()` returned a
     * `new T()` instead of a pooled object. A steadily rising count is the
     * signal that the pool is undersized for its load - or that per-thread
     * object_pool_cache instances are parking more objects than the pool can
     * spare (see object_pool_cache::default_capacity()).
     *
     * Monotonic for the lifetime of the pool; reset() does not clear it.
     * Sample it periodically and compare deltas.
     *
     * @return Cumulative heap fallback count
     *
     * @par Thread Safety
     * Safe to call concurrently; the counter is only written on the (already
     * slow) fallback path, so it costs the fast path nothing.
     */
    uint64_t heap_fallback_count() const noexcept {
        return heap_fallbacks_.load(std::memory_order_relaxed);
    }

    /**
     * @brief Allocate an object from the pool
     *
     * @details
     * Returns a pre-allocated object from the pool if available. If the pool
     * is exhausted, allocates a new object from the heap as a fallback.
     * Lock-free and thread-safe.
     *
     * @return Pointer to an object (never returns nullptr)
     *
     * @note Objects allocated from heap (when the pool is exhausted) will be
     *       automatically deleted when returned via free()
     *
     * @warning A pooled object is NOT re-initialized on reuse - no constructor
     *          runs and no state is cleared, so it still holds whatever its
     *          previous user left behind (including the contents and capacity
     *          of any std::string / std::vector members). Reset the fields you
     *          rely on after every allocate(). Only a heap-fallback object is
     *          freshly value-initialized.
     *
     * @par Thread Safety
     * Safe to call concurrently from multiple threads
     *
     * @par Example
     * @code
     * auto* obj = pool.allocate();
     * obj->value = 42;
     * @endcode
     */
    T* allocate() {
        if (T* obj = try_allocate()) [[likely]] {
            return obj;
        }
        // Pool exhausted - allocate from heap. The counter costs nothing here:
        // this path is already paying for an operator new.
        heap_fallbacks_.fetch_add(1, std::memory_order_relaxed);
        return new T();
    }

    /**
     * @brief Allocate an object from the pool without heap fallback
     *
     * @details
     * Returns a pre-allocated object from the pool if one is available, or
     * nullptr if the pool is empty. Never allocates from the heap, so it can
     * be used in real-time / latency-critical paths.
     *
     * @return Pointer to a pooled object, or nullptr if the pool is empty
     *
     * @par Thread Safety
     * Safe to call concurrently from multiple threads
     */
    T* try_allocate() noexcept {
        while (true) {
            uint64_t ci = consumed_.load(std::memory_order_relaxed);
            const uint64_t stored = control_[ci & mask_].data_index.load(std::memory_order_acquire);

            if (stored == ci) [[likely]] {
                // Read the payload BEFORE claiming the slot. While consumed_
                // is still ci no producer can reach sequence ci + size_ - that
                // would require more completed free()s than completed
                // allocate()s - so this slot cannot be overwritten underneath
                // us, and a successful CAS proves consumed_ never left ci in
                // between. Reading after the claim would race the producer
                // that reuses this slot and silently drop the object
                // published here.
                T* obj = free_objects_[ci & mask_].load(std::memory_order_acquire);
                if (consumed_.compare_exchange_weak(ci, ci + 1,
                        std::memory_order_release, std::memory_order_relaxed)) {
                    return obj;
                }
                continue;   // another consumer claimed this slot; retry
            }

            if (stored > ci) [[unlikely]] {
                // A faster consumer claimed ci and the producer reused the slot.
                // The tail pointer advanced; loop for the current head.
                continue;
            }

            // stored < ci: the slot still carries a previous lap's sequence,
            // so nothing has been published at ci yet - the pool is empty.
            return nullptr;
        }
    }

    /**
     * @brief Return an object to the pool
     *
     * @details
     * Returns an object to the pool for reuse, or deletes it if it did not
     * come from the pool. Uses lock-free operations for thread safety. This
     * method automatically detects whether the object belongs to the pool by
     * checking its address range; objects allocated from the heap (when the
     * pool was exhausted) are automatically deleted.
     *
     * @param obj Pointer to object to return (must not be nullptr)
     *
     * @par Thread Safety
     * Safe to call concurrently from multiple threads
     *
     * @par Example
     * @code
     * pool.free(obj);  // Returns to pool or deletes
     * @endcode
     *
     * @warning Do not call with nullptr
     * @warning Do not free the same object twice
     * @warning Do not access object after calling free()
     */
    void free(T* obj) noexcept {
        if (!try_free(obj)) {
            // Object was heap-allocated - delete it
            delete obj;
        }
    }

    /**
     * @brief Return a pooled object without heap cleanup
     *
     * @details
     * Returns obj to the pool if it came from the pool, and reports whether
     * it did. Unlike free(), an object that is not pool-owned is *not*
     * deleted; the caller keeps ownership.
     *
     * @param obj Pointer to object to return
     * @return true if the object belonged to the pool and was returned,
     *         false if it is not pool-owned (caller remains responsible)
     */
    bool try_free(T* obj) noexcept {
        const auto o = reinterpret_cast<intptr_t>(obj);
        if (o >= lower_bound_ && o <= upper_bound_) {
            // Pool-owned: reserve a sequence, write the payload, publish.
            const uint64_t s = reserved_.fetch_add(1, std::memory_order_relaxed);
            free_objects_[s & mask_].store(obj, std::memory_order_relaxed);
            control_[s & mask_].data_index.store(s, std::memory_order_release);
            return true;
        }
        return false;
    }

    /**
     * @brief Check whether an object belongs to this pool
     * @param obj Pointer to check
     * @return true if the object's address lies within the pool's storage
     */
    bool is_pool_member(const T* obj) const noexcept {
        const auto o = reinterpret_cast<intptr_t>(obj);
        return o >= lower_bound_ && o <= upper_bound_;
    }

    /**
     * @brief Reset the pool to initial state
     *
     * @details
     * Reinitializes the pool, making all objects available again. This is
     * primarily intended for testing and should be used with caution. Unlike
     * previous versions this does not allocate or free any memory.
     *
     * @warning NOT THREAD-SAFE
     * @warning Must be called when NO other threads are accessing the pool
     * @warning Invalidates all outstanding object references
     *
     * @par Use Cases
     * - Unit testing: Reset pool state between tests
     * - Application reset: Clear all allocations during shutdown
     *
     * @note Do not use in production with concurrent access
     */
    void reset() noexcept {
        for (uint32_t i = 0; i < size_; ++i) {
            free_objects_[i].store(&buffer_[i], std::memory_order_relaxed);
        }
        consumed_.store(0, std::memory_order_relaxed);
        reserved_.store(size_, std::memory_order_relaxed);
        for (uint32_t i = 0; i < size_; ++i) {
            control_[i].data_index.store(static_cast<uint64_t>(i), std::memory_order_release);
        }
    }
};

/// Preferred snake_case spelling of ObjectPool, matching the slick::object_pool
/// CMake target and the Boost-style naming of companion types such as slick::dynamic_buffer.
/// ObjectPool remains available for backward compatibility.
template<typename T>
using object_pool = ObjectPool<T>;

/**
 * @brief Per-thread cache that amortizes shared-atomic costs of an object_pool
 *
 * @details
 * Wraps an object_pool<T> with a small, dedicated freelist. Allocations pop from
 * the local list (no shared atomic traffic) until it is empty, then fall through
 * to the shared pool. Frees push to the local list (no shared atomic traffic)
 * until it is full, at which point the coldest half goes back to the shared
 * pool. This drastically reduces cross-core cache-line ping-pong for hot
 * producers/consumers.
 *
 * The cache is NOT thread-safe and must be owned by exactly one thread. If the
 * underlying pool is also used directly by the same thread and another thread,
 * correctness is preserved; the cache only batches this thread's traffic.
 *
 * On destruction any pooled objects still cached are returned to the pool.
 * Heap objects (from pool exhaustion) are deleted by pool.free().
 *
 * @section cache_sizing Choosing a capacity
 *
 * Capacity has a hard floor and a hard ceiling, and they come from opposite
 * directions:
 *
 * @code
 *   peak objects held at once  <=  capacity  <=  pool.size() / (2 * caches)
 * @endcode
 *
 * - **Below the floor** the cache empties on every burst and each allocation
 *   pays full shared-pool contention. Measured on an 8-thread loop holding 16
 *   objects at a time: capacity 8 cost ~927 ns/op, capacity 16 cost ~7.7 ns/op.
 *   The cliff is that sharp - it is not a gradual curve.
 * - **Above the ceiling** the caches collectively park more objects than the
 *   pool can spare, and the pool silently degrades into a heap allocator for
 *   everyone. Measured with a 64-object pool and 4 caches of capacity 64: 75%
 *   of allocations fell through to `new`.
 *
 * A thread that allocates and frees one object at a time never accumulates, so
 * capacity is nearly irrelevant to it. The floor matters for bursty threads;
 * the ceiling matters whenever a thread frees more than it allocates.
 *
 * If the two bounds cross, the pool is too small - enlarge it rather than
 * splitting the difference. object_pool::heap_fallback_count() tells you when
 * you have got this wrong in production.
 *
 * The default capacity is derived from the pool (see default_capacity()) and
 * deliberately conservative: it protects the ceiling, and you raise it when
 * your burst depth needs the floor. The divisor is fixed at 16 though, so the
 * default is guaranteed under the ceiling only up to 8 caches on one pool -
 * `pool.size() / 16 <= pool.size() / (2 * caches)` holds exactly while
 * `caches <= 8`. Past that, check the ceiling directly:
 * `caches * default_capacity(pool) <= pool.size() / 2`.
 *
 * @tparam T Object type to pool
 *
 * @par Example
 * @code
 * slick::object_pool<MyStruct> pool(1024);
 * slick::object_pool_cache<MyStruct> cache(pool);   // capacity derived: 64
 * auto* obj = cache.allocate();   // local, then pool
 * ...
 * cache.free(obj);                // kept locally, half flushed when full
 *
 * // A thread holding 128 objects at a time needs the floor raised:
 * slick::object_pool_cache<MyStruct> deep(pool, 128);
 * @endcode
 */
template<typename T>
class object_pool_cache {
public:
    /// Upper bound on a derived default capacity - past this, more capacity
    /// buys nothing measurable and only parks more objects.
    static constexpr size_t MAX_DEFAULT_CAPACITY = 64;

    /// A default-sized cache holds at most pool.size() / this.
    static constexpr size_t DEFAULT_CAPACITY_DIVISOR = 16;

    /**
     * @brief Capacity a default-constructed cache would use for @p pool
     *
     * @details
     * Capacity only makes sense relative to the pool it draws from, so the
     * default is derived rather than absolute: `pool.size() / 16`, clamped to
     * [1, MAX_DEFAULT_CAPACITY]. A fixed default (this was 64) silently
     * starves small pools - N threads each parking 64 objects drain a
     * 64-object pool completely, and every allocate() then falls through to
     * the heap.
     *
     * The divisor cannot know how many caches share the pool, so it assumes a
     * modest number: the value returned is guaranteed under the sizing ceiling
     * for up to 8 caches on one pool. With more caches than that, verify
     * `caches * default_capacity(pool) <= pool.size() / 2` yourself - a pool
     * big enough for the MAX_DEFAULT_CAPACITY clamp to bite still has room,
     * a smaller one does not.
     *
     * This is only a *default*. If your thread holds more objects at once than
     * this returns, or the check above fails, pass an explicit capacity - see
     * the class documentation for the sizing rule.
     *
     * @param pool The pool the cache would be attached to
     * @return Derived capacity, at least 1
     */
    static size_t default_capacity(const object_pool<T>& pool) noexcept {
        const size_t derived = static_cast<size_t>(pool.size()) / DEFAULT_CAPACITY_DIVISOR;
        if (derived == 0) {
            return 1;
        }
        return derived > MAX_DEFAULT_CAPACITY ? MAX_DEFAULT_CAPACITY : derived;
    }

    /**
     * @brief Construct a cache with a capacity derived from the pool
     * @param pool The shared pool to draw from / drain to
     * @see default_capacity()
     */
    explicit object_pool_cache(object_pool<T>& pool)
        : object_pool_cache(pool, default_capacity(pool)) {
    }

    /**
     * @brief Construct a cache with an explicit capacity
     *
     * @param pool The shared pool to draw from / drain to
     * @param capacity Maximum local freelist size. Clamped to [1, pool.size()]:
     *        a cache larger than the whole pool can only starve other threads,
     *        never help. Note that the clamp is a sanity bound, not a safe
     *        setting - with several caches on one pool you want considerably
     *        less than pool.size() each. See the class documentation.
     */
    object_pool_cache(object_pool<T>& pool, size_t capacity)
        : pool_(&pool)
        , capacity_(clamp_capacity(pool, capacity))
        , slots_(new T*[capacity_]) {   // capacity_ is declared first, so already clamped
    }

    ~object_pool_cache() { flush(); }

    object_pool_cache(const object_pool_cache&) = delete;
    object_pool_cache& operator=(const object_pool_cache&) = delete;

    /// Maximum number of objects the local freelist can hold
    size_t capacity() const noexcept { return capacity_; }

    /// Number of objects currently held by the local freelist
    size_t size() const noexcept { return count_; }

    /**
     * @brief Allocate an object, preferring the local freelist
     *
     * @details
     * Pops from the local cache when non-empty; otherwise falls through to
     * the backing pool (which may allocate from the heap when exhausted).
     *
     * @return Pointer to an object (never nullptr)
     *
     * @throws Whatever the backing pool's heap fallback throws (std::bad_alloc
     *         or an exception from T's constructor). Not noexcept: the local
     *         freelist path cannot throw, but the fall-through path can.
     */
    T* allocate() {
        if (count_ > 0) [[likely]] {
            return slots_[--count_];
        }
        return pool_->allocate();
    }

    /**
     * @brief Return an object to the local freelist
     *
     * @details
     * Pushes to the local list when space remains. When the list is full it
     * returns only the coldest half to the pool and keeps the rest, so a
     * thread whose burst size sits right at capacity does not round-trip the
     * whole list to the shared pool on every cycle.
     *
     * @param obj Object to return (must not be nullptr)
     */
    void free(T* obj) noexcept {
        if (count_ == capacity_) [[unlikely]] {
            release_oldest();
        }
        slots_[count_++] = obj;
    }

    /**
     * @brief Return every cached object to the backing pool
     *
     * @details
     * Drains the local freelist completely. Called by the destructor; call it
     * explicitly when a thread goes idle so its parked objects become
     * available to the rest of the process.
     */
    void flush() noexcept {
        release(count_);
    }

private:
    /// Clamp a requested capacity into [1, pool.size()].
    static size_t clamp_capacity(const object_pool<T>& pool, size_t capacity) noexcept {
        const size_t limit = pool.size();
        if (capacity == 0) {
            return 1;
        }
        return capacity > limit ? limit : capacity;
    }

    /**
     * @brief Return the @p n coldest objects to the pool, keeping the rest
     *
     * @details
     * The freelist is a LIFO stack - allocate() pops the top - so slots_[0] is
     * the coldest entry and the top is what the next allocate() will hand out.
     * Releasing from the bottom therefore gives away the objects least likely
     * to still be in this core's cache.
     */
    void release(size_t n) noexcept {
        for (size_t i = 0; i < n; ++i) {
            pool_->free(slots_[i]);
        }
        const size_t keep = count_ - n;
        for (size_t i = 0; i < keep; ++i) {
            slots_[i] = slots_[n + i];
        }
        count_ = keep;
    }

    /// Give up the coldest half of a full list (all of it when capacity_ is 1).
    void release_oldest() noexcept {
        release(count_ - capacity_ / 2);
    }

    object_pool<T>* pool_;
    size_t capacity_;
    size_t count_ = 0;                 ///< Number of objects in slots_[0, count_)
    std::unique_ptr<T*[]> slots_;      ///< Local freelist storage
};

}   // end namespace slick
