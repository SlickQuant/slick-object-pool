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

/**
 * @file object_pool.h
 * @brief Deprecated compatibility shim - include <slick/object_pool.hpp> instead
 *
 * @deprecated Since 0.2.0. The library now uses the .hpp extension for C++
 * headers. This file only forwards to <slick/object_pool.hpp> and will be
 * removed in a future release; it exists so that existing
 * `#include <slick/object_pool.h>` lines keep compiling unchanged.
 *
 * Define SLICK_OBJECT_POOL_NO_DEPRECATION_WARNING before including this header
 * to silence the notice.
 */

#pragma once

#ifndef SLICK_OBJECT_POOL_NO_DEPRECATION_WARNING
// #pragma message is used deliberately in place of #warning: the parenthesized
// form is accepted by MSVC, GCC and Clang alike, and unlike #warning it is not
// promoted to an error by -Werror, so it cannot break a downstream build.
// (Verified on MSVC 19.44 and Clang 20.1; a user who opts in explicitly with
// -Werror=#pragma-messages still gets what they asked for.)
#  if defined(_MSC_VER) || defined(__GNUC__) || defined(__clang__)
#    pragma message("<slick/object_pool.h> is deprecated since 0.2.0; include <slick/object_pool.hpp> instead. Define SLICK_OBJECT_POOL_NO_DEPRECATION_WARNING to silence this notice.")
#  endif
#endif

// Quoted form on purpose: the shim sits next to its target, so this keeps
// working even when both files are copied into a project without adding
// include/ to the search path.
#include "object_pool.hpp"
