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

#include <gtest/gtest.h>
#include <slick/object_pool.hpp>

#include <thread>
#include <vector>
#include <atomic>
#include <chrono>
#include <algorithm>
#include <cstring>
#include <random>
#include <memory>
#include <set>

// Test structures
struct SimpleStruct {
    int32_t id;
    double value;
};

struct LargeStruct {
    int64_t timestamp;
    double values[128];
    char data[256];
};

struct AlignedStruct {
    alignas(64) int64_t counter;
    double data[7];  // Fill rest of cache line
};

// Test fixture
class ObjectPoolTest : public ::testing::Test {
protected:
    void SetUp() override {
    }

    void TearDown() override {
    }
};

// ============================================================================
// Basic Functionality Tests
// ============================================================================

TEST_F(ObjectPoolTest, ConstructorLocalMemory) {
    slick::object_pool<SimpleStruct> pool(256);

    EXPECT_EQ(pool.size(), 256u);
}

TEST_F(ObjectPoolTest, AllocateAndFreeBasic) {
    slick::object_pool<SimpleStruct> pool(256);

    SimpleStruct* obj = pool.allocate();
    ASSERT_NE(obj, nullptr);

    obj->id = 42;
    obj->value = 3.14;

    EXPECT_EQ(obj->id, 42);
    EXPECT_DOUBLE_EQ(obj->value, 3.14);

    pool.free(obj);
}

TEST_F(ObjectPoolTest, AllocateMultipleObjects) {
    constexpr size_t POOL_SIZE = 512;
    slick::object_pool<SimpleStruct> pool(POOL_SIZE);

    std::vector<SimpleStruct*> objects;

    // Allocate half the pool
    for (size_t i = 0; i < POOL_SIZE / 2; ++i) {
        SimpleStruct* obj = pool.allocate();
        ASSERT_NE(obj, nullptr);
        obj->id = static_cast<int32_t>(i);
        objects.push_back(obj);
    }

    // Verify all objects
    for (size_t i = 0; i < objects.size(); ++i) {
        EXPECT_EQ(objects[i]->id, static_cast<int32_t>(i));
    }

    // Free all
    for (auto* obj : objects) {
        pool.free(obj);
    }
}

TEST_F(ObjectPoolTest, PoolExhaustion) {
    constexpr size_t POOL_SIZE = 64;
    slick::object_pool<SimpleStruct> pool(POOL_SIZE);

    std::vector<SimpleStruct*> objects;

    // Exhaust the pool + allocate from heap
    for (size_t i = 0; i < POOL_SIZE + 10; ++i) {
        SimpleStruct* obj = pool.allocate();
        ASSERT_NE(obj, nullptr);
        obj->id = static_cast<int32_t>(i);
        objects.push_back(obj);
    }

    // All should be valid
    for (size_t i = 0; i < objects.size(); ++i) {
        EXPECT_EQ(objects[i]->id, static_cast<int32_t>(i));
    }

    // Free all (should handle both pool and heap objects)
    for (auto* obj : objects) {
        pool.free(obj);
    }
}

TEST_F(ObjectPoolTest, ReuseObjects) {
    slick::object_pool<SimpleStruct> pool(128);

    // Allocate and free multiple times
    for (int cycle = 0; cycle < 10; ++cycle) {
        std::vector<SimpleStruct*> objects;

        for (int i = 0; i < 50; ++i) {
            SimpleStruct* obj = pool.allocate();
            ASSERT_NE(obj, nullptr);
            obj->id = cycle * 100 + i;
            objects.push_back(obj);
        }

        // Verify
        for (size_t i = 0; i < objects.size(); ++i) {
            EXPECT_EQ(objects[i]->id, cycle * 100 + static_cast<int>(i));
        }

        // Free all
        for (auto* obj : objects) {
            pool.free(obj);
        }
    }
}

TEST_F(ObjectPoolTest, LargeObjectHandling) {
    slick::object_pool<LargeStruct> pool(128);

    LargeStruct* obj = pool.allocate();
    ASSERT_NE(obj, nullptr);

    obj->timestamp = 1234567890;
    for (int i = 0; i < 128; ++i) {
        obj->values[i] = i * 1.5;
    }
    const char testData[] = "Test large struct";
    std::memcpy(obj->data, testData, sizeof(testData));

    EXPECT_EQ(obj->timestamp, 1234567890);
    EXPECT_DOUBLE_EQ(obj->values[0], 0.0);
    EXPECT_DOUBLE_EQ(obj->values[127], 127 * 1.5);
    EXPECT_STREQ(obj->data, "Test large struct");

    pool.free(obj);
}

// ============================================================================
// Multi-Threading Tests
// ============================================================================

TEST_F(ObjectPoolTest, MultiThreadedAllocateFree) {
    constexpr size_t POOL_SIZE = 2048;
    constexpr int NUM_THREADS = 8;
    constexpr int OPS_PER_THREAD = 1000;

    slick::object_pool<SimpleStruct> pool(POOL_SIZE);
    std::atomic<int> error_count{0};

    auto worker = [&](int thread_id) {
        for (int i = 0; i < OPS_PER_THREAD; ++i) {
            SimpleStruct* obj = pool.allocate();
            if (!obj) {
                error_count++;
                continue;
            }

            obj->id = thread_id * OPS_PER_THREAD + i;
            obj->value = static_cast<double>(thread_id);

            // Verify immediately
            if (obj->id != thread_id * OPS_PER_THREAD + i) {
                error_count++;
            }

            pool.free(obj);
        }
    };

    std::vector<std::thread> threads;
    for (int i = 0; i < NUM_THREADS; ++i) {
        threads.emplace_back(worker, i);
    }

    for (auto& t : threads) {
        t.join();
    }

    EXPECT_EQ(error_count.load(), 0);
}

TEST_F(ObjectPoolTest, ConcurrentStressTest) {
    constexpr size_t POOL_SIZE = 512;
    constexpr int NUM_THREADS = 16;
    constexpr int OPS_PER_THREAD = 10000;

    slick::object_pool<SimpleStruct> pool(POOL_SIZE);
    std::atomic<uint64_t> total_allocations{0};
    std::atomic<uint64_t> total_deallocations{0};

    auto worker = [&](int thread_id) {
        std::mt19937 rng(thread_id);
        std::uniform_int_distribution<int> dist(1, 10);

        std::vector<SimpleStruct*> local_objects;
        local_objects.reserve(100);

        for (int i = 0; i < OPS_PER_THREAD; ++i) {
            // Randomly allocate or free
            if (dist(rng) > 5 || local_objects.empty()) {
                // Allocate
                SimpleStruct* obj = pool.allocate();
                obj->id = thread_id;
                local_objects.push_back(obj);
                total_allocations++;
            } else {
                // Free
                size_t idx = rng() % local_objects.size();
                pool.free(local_objects[idx]);
                local_objects.erase(local_objects.begin() + idx);
                total_deallocations++;
            }
        }

        // Clean up remaining
        for (auto* obj : local_objects) {
            pool.free(obj);
            total_deallocations++;
        }
    };

    std::vector<std::thread> threads;
    for (int i = 0; i < NUM_THREADS; ++i) {
        threads.emplace_back(worker, i);
    }

    for (auto& t : threads) {
        t.join();
    }

    EXPECT_EQ(total_allocations.load(), total_deallocations.load());
}

// ============================================================================
// Performance Tests
// ============================================================================

TEST_F(ObjectPoolTest, DISABLED_BenchmarkSingleThreaded) {
    constexpr size_t POOL_SIZE = 1024;
    constexpr int ITERATIONS = 1000000;

    slick::object_pool<SimpleStruct> pool(POOL_SIZE);

    auto start = std::chrono::high_resolution_clock::now();

    for (int i = 0; i < ITERATIONS; ++i) {
        SimpleStruct* obj = pool.allocate();
        obj->id = i;
        pool.free(obj);
    }

    auto end = std::chrono::high_resolution_clock::now();
    auto duration = std::chrono::duration_cast<std::chrono::nanoseconds>(end - start);

    double ns_per_op = static_cast<double>(duration.count()) / ITERATIONS;

    std::cout << "Single-threaded performance: " << ns_per_op << " ns/op" << std::endl;
    std::cout << "Throughput: " << (ITERATIONS * 1e9 / duration.count()) << " ops/sec" << std::endl;
}

TEST_F(ObjectPoolTest, DISABLED_BenchmarkMultiThreaded) {
    constexpr size_t POOL_SIZE = 2048;
    constexpr int NUM_THREADS = 8;
    constexpr int OPS_PER_THREAD = 100000;

    slick::object_pool<SimpleStruct> pool(POOL_SIZE);

    auto start = std::chrono::high_resolution_clock::now();

    auto worker = [&](int thread_id) {
        for (int i = 0; i < OPS_PER_THREAD; ++i) {
            SimpleStruct* obj = pool.allocate();
            obj->id = thread_id * OPS_PER_THREAD + i;
            pool.free(obj);
        }
    };

    std::vector<std::thread> threads;
    for (int i = 0; i < NUM_THREADS; ++i) {
        threads.emplace_back(worker, i);
    }

    for (auto& t : threads) {
        t.join();
    }

    auto end = std::chrono::high_resolution_clock::now();
    auto duration = std::chrono::duration_cast<std::chrono::nanoseconds>(end - start);

    int total_ops = NUM_THREADS * OPS_PER_THREAD;
    double ns_per_op = static_cast<double>(duration.count()) / total_ops;

    std::cout << "Multi-threaded (" << NUM_THREADS << " threads) performance: "
              << ns_per_op << " ns/op" << std::endl;
    std::cout << "Throughput: " << (total_ops * 1e9 / duration.count()) << " ops/sec" << std::endl;
}

// ============================================================================
// Edge Cases and Error Handling
// ============================================================================

TEST_F(ObjectPoolTest, NullPointerHandling) {
    slick::object_pool<SimpleStruct> pool(256);

    // free_object should handle null gracefully (though not officially supported)
    // This test verifies it doesn't crash
    SimpleStruct* external = new SimpleStruct();
    external->id = 999;

    // Free object not from pool (should delete it)
    pool.free(external);

    // Don't access external after this point - it's been deleted
}

TEST_F(ObjectPoolTest, AlignmentTest) {
    slick::object_pool<AlignedStruct> pool(128);

    std::vector<AlignedStruct*> objects;

    for (int i = 0; i < 50; ++i) {
        AlignedStruct* obj = pool.allocate();
        ASSERT_NE(obj, nullptr);

        // Check alignment
        EXPECT_EQ(reinterpret_cast<uintptr_t>(obj) % 64, 0u)
            << "Object not properly aligned to 64-byte boundary";

        obj->counter = i;
        objects.push_back(obj);
    }

    for (auto* obj : objects) {
        pool.free(obj);
    }
}

TEST_F(ObjectPoolTest, PowerOfTwoSizes) {
    // Test various power-of-2 sizes
    std::vector<uint32_t> sizes = {64, 128, 256, 512, 1024, 2048, 4096};

    for (uint32_t size : sizes) {
        slick::object_pool<SimpleStruct> pool(size);
        EXPECT_EQ(pool.size(), size);

        SimpleStruct* obj = pool.allocate();
        ASSERT_NE(obj, nullptr);
        pool.free(obj);
    }
}

TEST_F(ObjectPoolTest, WrapAroundTest) {
    constexpr size_t POOL_SIZE = 64;
    slick::object_pool<SimpleStruct> pool(POOL_SIZE);

    // Allocate and free many times to force wrap-around
    for (int cycle = 0; cycle < 100; ++cycle) {
        std::vector<SimpleStruct*> objects;

        for (size_t i = 0; i < POOL_SIZE; ++i) {
            SimpleStruct* obj = pool.allocate();
            ASSERT_NE(obj, nullptr);
            obj->id = static_cast<int32_t>(cycle * POOL_SIZE + i);
            objects.push_back(obj);
        }

        for (auto* obj : objects) {
            pool.free(obj);
        }
    }
}

// ============================================================================
// Data Integrity Tests
// ============================================================================

TEST_F(ObjectPoolTest, DataIntegrity) {
    constexpr size_t POOL_SIZE = 256;
    slick::object_pool<SimpleStruct> pool(POOL_SIZE);

    std::vector<SimpleStruct*> objects;

    // Allocate and fill
    for (int i = 0; i < 100; ++i) {
        SimpleStruct* obj = pool.allocate();
        obj->id = i;
        obj->value = i * 1.5;
        objects.push_back(obj);
    }

    // Verify all data
    for (size_t i = 0; i < objects.size(); ++i) {
        EXPECT_EQ(objects[i]->id, static_cast<int32_t>(i));
        EXPECT_DOUBLE_EQ(objects[i]->value, i * 1.5);
    }

    // Free half
    for (size_t i = 0; i < objects.size() / 2; ++i) {
        pool.free(objects[i]);
    }

    // Verify remaining half
    for (size_t i = objects.size() / 2; i < objects.size(); ++i) {
        EXPECT_EQ(objects[i]->id, static_cast<int32_t>(i));
        EXPECT_DOUBLE_EQ(objects[i]->value, i * 1.5);
    }

    // Free remaining
    for (size_t i = objects.size() / 2; i < objects.size(); ++i) {
        pool.free(objects[i]);
    }
}

TEST_F(ObjectPoolTest, NoObjectLeakage) {
    constexpr size_t POOL_SIZE = 512;
    slick::object_pool<SimpleStruct> pool(POOL_SIZE);

    std::set<SimpleStruct*> allocated_addresses;

    // Allocate all
    std::vector<SimpleStruct*> objects;
    for (size_t i = 0; i < POOL_SIZE; ++i) {
        SimpleStruct* obj = pool.allocate();
        ASSERT_NE(obj, nullptr);

        // Check for duplicate addresses (would indicate aliasing)
        EXPECT_EQ(allocated_addresses.count(obj), 0ull)
            << "Duplicate object pointer detected!";
        allocated_addresses.insert(obj);

        objects.push_back(obj);
    }

    // Free all
    for (auto* obj : objects) {
        pool.free(obj);
    }

    // Allocate again - should reuse same addresses
    std::set<SimpleStruct*> reused_addresses;
    objects.clear();

    for (size_t i = 0; i < POOL_SIZE; ++i) {
        SimpleStruct* obj = pool.allocate();
        ASSERT_NE(obj, nullptr);

        // Should be from the original set
        EXPECT_GT(allocated_addresses.count(obj), 0ull)
            << "Object not from pool!";

        reused_addresses.insert(obj);
        objects.push_back(obj);
    }

    // Clean up
    for (auto* obj : objects) {
        pool.free(obj);
    }
}
// ============================================================================
// New API Surface Tests
// ============================================================================

TEST_F(ObjectPoolTest, ConstructorRejectsNonPowerOfTwo) {
    EXPECT_THROW(slick::object_pool<SimpleStruct> pool(0), std::runtime_error);
    EXPECT_THROW(slick::object_pool<SimpleStruct> pool(3), std::runtime_error);
    EXPECT_THROW(slick::object_pool<SimpleStruct> pool(100), std::runtime_error);
    EXPECT_THROW(slick::object_pool<SimpleStruct> pool(1000), std::runtime_error);

    // Valid powers of two should not throw
    EXPECT_NO_THROW(slick::object_pool<SimpleStruct> pool(1));
    EXPECT_NO_THROW(slick::object_pool<SimpleStruct> pool(64));
}

TEST_F(ObjectPoolTest, TryAllocateReturnsNullOnEmpty) {
    constexpr size_t POOL_SIZE = 16;
    slick::object_pool<SimpleStruct> pool(POOL_SIZE);

    std::vector<SimpleStruct*> objects;

    // Exhaust the pool
    for (size_t i = 0; i < POOL_SIZE; ++i) {
        SimpleStruct* obj = pool.try_allocate();
        ASSERT_NE(obj, nullptr);
        objects.push_back(obj);
    }

    // Should now return null (empty), unlike allocate() which falls back to heap
    SimpleStruct* obj = pool.try_allocate();
    ASSERT_EQ(obj, nullptr);

    // Free everything back
    for (auto* o : objects) {
        pool.free(o);
    }

    // Pool should be usable again
    for (size_t i = 0; i < POOL_SIZE; ++i) {
        SimpleStruct* o = pool.try_allocate();
        ASSERT_NE(o, nullptr);
    }
}

TEST_F(ObjectPoolTest, TryFreeDoesNotDeleteNonPoolObject) {
    slick::object_pool<SimpleStruct> pool(16);

    // A heap object is not pool-owned -> try_free must return false and NOT delete
    SimpleStruct* external = new SimpleStruct();
    external->id = 42;

    EXPECT_FALSE(pool.is_pool_member(external));
    EXPECT_FALSE(pool.try_free(external));

    // Object must still be alive and intact
    EXPECT_EQ(external->id, 42);
    delete external;
}
TEST_F(ObjectPoolTest, IsPoolMemberDetectsRange) {
    constexpr size_t POOL_SIZE = 64;
    slick::object_pool<SimpleStruct> pool(POOL_SIZE);

    SimpleStruct* obj = pool.allocate();
    ASSERT_NE(obj, nullptr);
    EXPECT_TRUE(pool.is_pool_member(obj));

    SimpleStruct* external = new SimpleStruct();
    EXPECT_FALSE(pool.is_pool_member(external));

    auto* obj2 = pool.allocate();
    EXPECT_TRUE(pool.is_pool_member(obj2));

    pool.free(obj);
    pool.free(obj2);
    delete external;
}

TEST_F(ObjectPoolTest, ResetRestoresFullAvailability) {
    constexpr size_t POOL_SIZE = 32;
    slick::object_pool<SimpleStruct> pool(POOL_SIZE);

    // Exhaust the pool
    std::vector<SimpleStruct*> objects;
    for (size_t i = 0; i < POOL_SIZE; ++i) {
        objects.push_back(pool.allocate());
    }
    // Reset while all are checked out
    pool.reset();

    // All objects should be available again without any free() calls
    for (size_t i = 0; i < POOL_SIZE; ++i) {
        SimpleStruct* obj = pool.try_allocate();
        ASSERT_NE(obj, nullptr);
        obj->id = static_cast<int32_t>(i);
    }
    // Second round must fail -> pool is fully exhausted again
    EXPECT_EQ(pool.try_allocate(), nullptr);
}

TEST_F(ObjectPoolTest, ObjectPoolCacheRoundTrip) {
    constexpr size_t POOL_SIZE = 64;
    slick::object_pool<SimpleStruct> pool(POOL_SIZE);
    slick::object_pool_cache<SimpleStruct> cache(pool, 8);

    EXPECT_EQ(cache.capacity(), 8u);
    EXPECT_EQ(cache.size(), 0u);

    SimpleStruct* obj = cache.allocate();
    ASSERT_NE(obj, nullptr);
    obj->id = 7;
    cache.free(obj);

    EXPECT_EQ(cache.size(), 1u);

    // Same thread should get the same object back while it's cached
    SimpleStruct* obj2 = cache.allocate();
    EXPECT_EQ(obj2, obj);
    EXPECT_EQ(obj2->id, 7);

    // Destructor flushes the cache, returning objects to the pool
    cache.free(obj2);
    {
        slick::object_pool_cache<SimpleStruct> cache2(pool, 8);
        cache2.free(pool.allocate());
    } // cache2 flushed here

    // The pool must now have at least one object available
    EXPECT_NE(pool.try_allocate(), nullptr);
}

TEST_F(ObjectPoolTest, ObjectPoolCacheFlushesWhenFull) {
    constexpr size_t POOL_SIZE = 16;
    slick::object_pool<SimpleStruct> pool(POOL_SIZE);
    slick::object_pool_cache<SimpleStruct> cache(pool, 4);

    // Fill the local cache to capacity without touching the shared pool
    SimpleStruct* pooled[4];
    for (int i = 0; i < 4; ++i) {
        pooled[i] = cache.allocate();
        ASSERT_NE(pooled[i], nullptr);
        pooled[i]->id = i;
    }
    EXPECT_EQ(cache.size(), 0u);   // local list was empty, all came from shared pool

    // Free 4 objects: local cache now holds 4 (at capacity)
    for (int i = 0; i < 4; ++i) {
        cache.free(pooled[i]);
    }
    EXPECT_EQ(cache.size(), 4u);

    // Free one more -> full, so the coldest half (2) goes back to the pool and
    // the newer half is kept, leaving 2 + the object just freed.
    SimpleStruct* extra = pool.allocate();
    const uint32_t before = pool.available();   // 16 - 4 held - 1 extra = 11
    ASSERT_EQ(before, POOL_SIZE - 5);
    cache.free(extra);
    EXPECT_EQ(cache.size(), 3u);

    // Exactly half the capacity (2 of 4) was handed back to the pool - not the
    // whole list, which is what a flush-everything policy would have done.
    EXPECT_EQ(pool.available(), before + 2);

    // ... and the objects the cache kept are the most recently freed ones, so
    // allocate() hands back `extra` first (LIFO).
    EXPECT_EQ(cache.allocate(), extra);
    EXPECT_EQ(cache.allocate(), pooled[3]);
    EXPECT_EQ(cache.allocate(), pooled[2]);
    EXPECT_EQ(cache.size(), 0u);

    // Cleanup: the three above plus whatever the pool still holds.
    cache.free(extra);
    cache.free(pooled[3]);
    cache.free(pooled[2]);
    cache.flush();
    EXPECT_EQ(cache.size(), 0u);
    EXPECT_EQ(pool.available(), POOL_SIZE);
}

TEST_F(ObjectPoolTest, ObjectPoolCacheFlushEmptiesCompletely) {
    slick::object_pool<SimpleStruct> pool(64);
    slick::object_pool_cache<SimpleStruct> cache(pool, 8);

    SimpleStruct* held[8];
    for (int i = 0; i < 8; ++i) {
        held[i] = cache.allocate();
    }
    EXPECT_EQ(pool.available(), 64u - 8u);

    for (int i = 0; i < 8; ++i) {
        cache.free(held[i]);
    }
    EXPECT_EQ(cache.size(), 8u);
    EXPECT_EQ(pool.available(), 64u - 8u);   // still parked in the cache

    cache.flush();
    EXPECT_EQ(cache.size(), 0u);
    EXPECT_EQ(pool.available(), 64u);        // flush() drains everything
}

TEST_F(ObjectPoolTest, CacheDefaultCapacityIsDerivedFromPool) {
    // pool.size() / 16, clamped to [1, MAX_DEFAULT_CAPACITY].
    using cache_t = slick::object_pool_cache<SimpleStruct>;

    struct { uint32_t pool_size; size_t expected; } cases[] = {
        {   1,  1 },   // tiny pool -> floor of 1
        {   8,  1 },
        {  16,  1 },
        {  64,  4 },
        { 256, 16 },
        {1024, 64 },
        {4096, 64 },  // capped at MAX_DEFAULT_CAPACITY
    };

    for (const auto& c : cases) {
        slick::object_pool<SimpleStruct> pool(c.pool_size);
        EXPECT_EQ(cache_t::default_capacity(pool), c.expected)
            << "pool size " << c.pool_size;

        cache_t cache(pool);
        EXPECT_EQ(cache.capacity(), c.expected) << "pool size " << c.pool_size;
    }
}

TEST_F(ObjectPoolTest, CacheCapacityIsClampedToPoolSize) {
    slick::object_pool<SimpleStruct> pool(16);

    // A cache larger than the whole pool can only starve others, never help.
    slick::object_pool_cache<SimpleStruct> huge(pool, 1000);
    EXPECT_EQ(huge.capacity(), 16u);

    // Zero is meaningless; the floor is 1.
    slick::object_pool_cache<SimpleStruct> zero(pool, 0);
    EXPECT_EQ(zero.capacity(), 1u);

    // A capacity of 1 must still round-trip correctly (release_oldest() keeps
    // nothing in that case).
    SimpleStruct* a = zero.allocate();
    zero.free(a);
    EXPECT_EQ(zero.size(), 1u);
    SimpleStruct* b = zero.allocate();
    EXPECT_EQ(b, a);
    zero.free(b);
    SimpleStruct* c = pool.allocate();
    zero.free(c);                 // full -> releases the one held, keeps c
    EXPECT_EQ(zero.size(), 1u);
    EXPECT_EQ(zero.allocate(), c);
    pool.free(c);

    // In-range values are honoured untouched.
    slick::object_pool_cache<SimpleStruct> exact(pool, 4);
    EXPECT_EQ(exact.capacity(), 4u);
}

TEST_F(ObjectPoolTest, AvailableTracksPoolOccupancy) {
    constexpr uint32_t POOL_SIZE = 32;
    slick::object_pool<SimpleStruct> pool(POOL_SIZE);
    EXPECT_EQ(pool.available(), POOL_SIZE);

    std::vector<SimpleStruct*> held;
    for (uint32_t i = 0; i < POOL_SIZE; ++i) {
        held.push_back(pool.try_allocate());
        EXPECT_EQ(pool.available(), POOL_SIZE - i - 1);
    }
    EXPECT_EQ(pool.available(), 0u);

    // Exhausted: available() must saturate at 0, never wrap around.
    EXPECT_EQ(pool.try_allocate(), nullptr);
    EXPECT_EQ(pool.available(), 0u);
    delete pool.allocate();   // heap fallback does not change availability
    EXPECT_EQ(pool.available(), 0u);

    for (size_t i = 0; i < held.size(); ++i) {
        pool.free(held[i]);
        EXPECT_EQ(pool.available(), i + 1);
    }
    EXPECT_EQ(pool.available(), POOL_SIZE);

    pool.reset();
    EXPECT_EQ(pool.available(), POOL_SIZE);
}

TEST_F(ObjectPoolTest, HeapFallbackCountDiagnosesExhaustion) {
    constexpr uint32_t POOL_SIZE = 8;
    slick::object_pool<SimpleStruct> pool(POOL_SIZE);
    EXPECT_EQ(pool.heap_fallback_count(), 0u);

    std::vector<SimpleStruct*> held;
    for (uint32_t i = 0; i < POOL_SIZE; ++i) {
        held.push_back(pool.allocate());
    }
    EXPECT_EQ(pool.heap_fallback_count(), 0u);   // all served from the pool

    // Pool is empty: every further allocate() is a heap fallback.
    for (int i = 0; i < 5; ++i) {
        held.push_back(pool.allocate());
    }
    EXPECT_EQ(pool.heap_fallback_count(), 5u);

    // try_allocate() never falls back, so it must not move the counter.
    EXPECT_EQ(pool.try_allocate(), nullptr);
    EXPECT_EQ(pool.heap_fallback_count(), 5u);

    for (auto* obj : held) {
        pool.free(obj);
    }

    // Counter is cumulative: serving from the pool again does not reset it.
    pool.free(pool.allocate());
    EXPECT_EQ(pool.heap_fallback_count(), 5u);
}

// The regression this whole diagnostic exists for: several default-capacity
// caches on a small pool used to park more objects than the pool held, turning
// allocate() into a heap allocator without any visible signal.
TEST_F(ObjectPoolTest, DefaultCachesDoNotStarveASmallPool) {
    constexpr uint32_t POOL_SIZE = 64;
    constexpr int CACHES = 4;
    slick::object_pool<SimpleStruct> pool(POOL_SIZE);

    std::vector<std::unique_ptr<slick::object_pool_cache<SimpleStruct>>> caches;
    for (int i = 0; i < CACHES; ++i) {
        caches.push_back(std::make_unique<slick::object_pool_cache<SimpleStruct>>(pool));
    }

    // Consumer-style traffic: each cache only ever frees, so it accumulates up
    // to its capacity and parks those objects out of circulation.
    for (int round = 0; round < 50; ++round) {
        for (auto& cache : caches) {
            for (size_t i = 0; i < cache->capacity(); ++i) {
                SimpleStruct* obj = pool.allocate();
                cache->free(obj);
            }
        }
    }

    // Total parked can never exceed CACHES * derived capacity, which the
    // derived default keeps to a fraction of the pool.
    const size_t derived = slick::object_pool_cache<SimpleStruct>::default_capacity(pool);
    EXPECT_EQ(derived, 4u);
    EXPECT_LE(CACHES * derived, POOL_SIZE / 2);
    EXPECT_EQ(pool.heap_fallback_count(), 0u) << "caches starved the pool";
}

TEST_F(ObjectPoolTest, ObjectPoolCacheMultiThreaded) {
    constexpr size_t POOL_SIZE = 256;
    constexpr int NUM_THREADS = 4;
    constexpr int OPS_PER_THREAD = 20000;

    slick::object_pool<SimpleStruct> pool(POOL_SIZE);

    std::atomic<int> failures{0};

    std::vector<std::thread> threads;
    for (int t = 0; t < NUM_THREADS; ++t) {
        threads.emplace_back([&, t] {
            slick::object_pool_cache<SimpleStruct> cache(pool, 8);
            for (int i = 0; i < OPS_PER_THREAD; ++i) {
                SimpleStruct* obj = cache.allocate();
                if (!obj) {
                    ++failures;
                    continue;
                }
                obj->id = t * OPS_PER_THREAD + i;
                obj->value = static_cast<double>(obj->id) * 0.5;
                if (obj->value != static_cast<double>(obj->id) * 0.5) {
                    ++failures;
                }
                cache.free(obj);
            }
        });
    }
    for (auto& th : threads) th.join();

    EXPECT_EQ(failures.load(), 0);

    // All threads flushed their caches on exit, so the pool must be fully stocked again
    for (size_t i = 0; i < POOL_SIZE; ++i) {
        SimpleStruct* obj = pool.try_allocate();
        ASSERT_NE(obj, nullptr);
    }
    EXPECT_EQ(pool.try_allocate(), nullptr);
}

// Regression test: try_allocate() used to read the payload *after* claiming the
// slot with its CAS. Once consumed_ has advanced past ci, a producer is free to
// reserve sequence ci + size_ - the same ring slot - and overwrite the payload
// before the consumer reads it, permanently losing the object published at ci.
// Under this workload a 16-object pool collapsed to a single usable object.
//
// A small pool and no per-thread cache are essential here: the cache would
// absorb the shared-pool traffic and hide the race.
TEST_F(ObjectPoolTest, RawPoolMultiThreadedLosesNoObjects) {
    constexpr uint32_t POOL_SIZE = 16;
    constexpr int NUM_THREADS = 8;
    constexpr int OPS_PER_THREAD = 100000;

    for (int round = 0; round < 3; ++round) {
        slick::object_pool<SimpleStruct> pool(POOL_SIZE);
        std::atomic<bool> go{false};

        std::vector<std::thread> threads;
        for (int t = 0; t < NUM_THREADS; ++t) {
            threads.emplace_back([&] {
                while (!go.load(std::memory_order_acquire)) {}
                for (int i = 0; i < OPS_PER_THREAD; ++i) {
                    // try_allocate() only - never fall back to the heap, so
                    // every object handed out here is a pool object.
                    SimpleStruct* obj = pool.try_allocate();
                    if (!obj) {
                        continue;   // pool momentarily drained; that is fine
                    }
                    obj->id = i;
                    pool.free(obj);
                }
            });
        }
        go.store(true, std::memory_order_release);
        for (auto& th : threads) th.join();

        // Every object must still be in circulation, and each exactly once.
        std::set<SimpleStruct*> recovered;
        for (uint32_t i = 0; i < POOL_SIZE; ++i) {
            SimpleStruct* obj = pool.try_allocate();
            ASSERT_NE(obj, nullptr)
                << "round " << round << ": pool lost objects - only "
                << recovered.size() << " of " << POOL_SIZE << " remain";
            EXPECT_TRUE(recovered.insert(obj).second)
                << "round " << round << ": same object handed out twice";
        }
        EXPECT_EQ(pool.try_allocate(), nullptr) << "pool gained objects";
        EXPECT_EQ(recovered.size(), static_cast<size_t>(POOL_SIZE));
    }
}
