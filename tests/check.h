#pragma once

#include <cerrno>
#include <cstdio>
#include <cstdlib>

#define CHECK(expr)                                                                           \
  do {                                                                                        \
    if (!(expr)) {                                                                            \
      std::fprintf(stderr, "%s:%d %s failed (errno=%d)\n", __FILE__, __LINE__, #expr, errno); \
      std::abort();                                                                           \
    }                                                                                         \
  } while (false)
