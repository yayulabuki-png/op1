// Minimal 4-float vector: SSE on x86, NEON on ARM, plain loops elsewhere.
#pragma once
#if defined(__SSE2__) || defined(_M_X64)
 #include <emmintrin.h>
 namespace fmvst {
 struct F4 {
     __m128 v;
     static F4 load(const float* p) { return {_mm_loadu_ps(p)}; }
     static F4 set(float x) { return {_mm_set1_ps(x)}; }
     void store(float* p) const { _mm_storeu_ps(p, v); }
     friend F4 operator+(F4 a, F4 b) { return {_mm_add_ps(a.v, b.v)}; }
     friend F4 operator-(F4 a, F4 b) { return {_mm_sub_ps(a.v, b.v)}; }
     friend F4 operator*(F4 a, F4 b) { return {_mm_mul_ps(a.v, b.v)}; }
 };
 }
#elif defined(__ARM_NEON) || defined(_M_ARM64)
 #include <arm_neon.h>
 namespace fmvst {
 struct F4 {
     float32x4_t v;
     static F4 load(const float* p) { return {vld1q_f32(p)}; }
     static F4 set(float x) { return {vdupq_n_f32(x)}; }
     void store(float* p) const { vst1q_f32(p, v); }
     friend F4 operator+(F4 a, F4 b) { return {vaddq_f32(a.v, b.v)}; }
     friend F4 operator-(F4 a, F4 b) { return {vsubq_f32(a.v, b.v)}; }
     friend F4 operator*(F4 a, F4 b) { return {vmulq_f32(a.v, b.v)}; }
 };
 }
#else
 namespace fmvst {
 struct F4 {
     float v[4];
     static F4 load(const float* p) { return {{p[0], p[1], p[2], p[3]}}; }
     static F4 set(float x) { return {{x, x, x, x}}; }
     void store(float* p) const { for (int i = 0; i < 4; ++i) p[i] = v[i]; }
     friend F4 operator+(F4 a, F4 b) { for (int i = 0; i < 4; ++i) a.v[i] += b.v[i]; return a; }
     friend F4 operator-(F4 a, F4 b) { for (int i = 0; i < 4; ++i) a.v[i] -= b.v[i]; return a; }
     friend F4 operator*(F4 a, F4 b) { for (int i = 0; i < 4; ++i) a.v[i] *= b.v[i]; return a; }
 };
 }
#endif

namespace fmvst {
constexpr int kChunk = 32;
}