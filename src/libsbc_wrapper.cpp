// libsbc_wrapper.cpp - Compiles Google's Apache-2.0 libsbc codec inside the SDK C++17 build.
// Source: https://github.com/google/libsbc (Copyright 2022 Google LLC, Apache-2.0)

#if defined(__clang__) || defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wsign-compare"
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#endif

#include <cstring>
#include "libsbc/sbc.h"

extern "C" {
#include "libsbc/bits.c"
#include "libsbc/sbc.c"
}

#if defined(__clang__) || defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
