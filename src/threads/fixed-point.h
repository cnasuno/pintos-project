#ifndef THREADS_FIXED_POINT_H
#define THREADS_FIXED_POINT_H

#include <stdint.h>

typedef int32_t fixed_point;
#define FP_SCALE (1 << 14)

static inline fixed_point
fp_from_int (int n)
{
  return (int64_t) n * FP_SCALE;
}

static inline fixed_point
fp_multiply (fixed_point x, fixed_point y)
{
  return (int64_t) x * y / FP_SCALE;
}

static inline fixed_point
fp_divide (fixed_point x, fixed_point y)
{
  return (int64_t) x * FP_SCALE / y;
}

static inline int
fp_round_nearest (int64_t x)
{
  return (x >= 0 ? x + FP_SCALE / 2 : x - FP_SCALE / 2) / FP_SCALE;
}

#endif 