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

// Verifies that the deprecated <slick/object_pool.h> shim still compiles and
// forwards to <slick/object_pool.hpp>. The deprecation notice is silenced here
// so CI logs stay clean - the point of this file is the forwarding, not the
// message.
#define SLICK_OBJECT_POOL_NO_DEPRECATION_WARNING
#include <slick/object_pool.h>

#include <gtest/gtest.h>

#include <type_traits>

TEST(DeprecatedHeaderShim, ForwardsToHpp) {
    static_assert(std::is_same_v<slick::ObjectPool<int>::value_type, int>,
        "value_type must come through the shim");

    slick::ObjectPool<int> pool(4);
    EXPECT_EQ(pool.size(), 4u);

    int* obj = pool.allocate();
    ASSERT_NE(obj, nullptr);
    EXPECT_TRUE(pool.is_pool_member(obj));
    pool.free(obj);

    // The snake_case aliases must be visible through the shim too.
    slick::object_pool<int>& alias = pool;
    EXPECT_EQ(alias.size(), 4u);

    slick::object_pool_cache<int> cache(pool, 2);
    int* cached = cache.allocate();
    ASSERT_NE(cached, nullptr);
    cache.free(cached);
    EXPECT_EQ(cache.size(), 1u);
}
