#ifndef ZIRAN_AUDIO_MIX_H
#define ZIRAN_AUDIO_MIX_H
#include <stddef.h>

/* Accumulate interleaved stereo PCM with independent channel gains. Source and
   output can be unaligned, as a span can start on any frame in a clip. */
static inline void zx_mix_stereo(float *restrict out, const float *restrict in,
                                 size_t frames, float left, float right) {
#if defined(__x86_64__) && defined(__SSE2__) && !defined(ZX_AUDIO_PORTABLE)
  if (frames >= 8) {
    const float gain[4] = {left, right, left, right};
    size_t bytes = (frames & ~(size_t)7) * 8, i = 0;
    __asm__ volatile("movups (%[g]), %%xmm4\n\t"
                     "1:\n\t"
                     "movups (%[in],%[i]), %%xmm0\n\t"
                     "movups 16(%[in],%[i]), %%xmm1\n\t"
                     "movups 32(%[in],%[i]), %%xmm2\n\t"
                     "movups 48(%[in],%[i]), %%xmm3\n\t"
                     "mulps %%xmm4, %%xmm0\n\t"
                     "mulps %%xmm4, %%xmm1\n\t"
                     "mulps %%xmm4, %%xmm2\n\t"
                     "mulps %%xmm4, %%xmm3\n\t"
                     "movups (%[out],%[i]), %%xmm5\n\t"
                     "movups 16(%[out],%[i]), %%xmm6\n\t"
                     "movups 32(%[out],%[i]), %%xmm7\n\t"
                     "movups 48(%[out],%[i]), %%xmm8\n\t"
                     "addps %%xmm5, %%xmm0\n\t"
                     "addps %%xmm6, %%xmm1\n\t"
                     "addps %%xmm7, %%xmm2\n\t"
                     "addps %%xmm8, %%xmm3\n\t"
                     "movups %%xmm0, (%[out],%[i])\n\t"
                     "movups %%xmm1, 16(%[out],%[i])\n\t"
                     "movups %%xmm2, 32(%[out],%[i])\n\t"
                     "movups %%xmm3, 48(%[out],%[i])\n\t"
                     "addq $64, %[i]\n\t"
                     "cmpq %[bytes], %[i]\n\t"
                     "jb 1b"
                     : [i] "+&r"(i)
                     : [g] "r"(gain), [in] "r"(in), [out] "r"(out), [bytes] "r"(bytes)
                     : "memory", "cc", "xmm0", "xmm1", "xmm2", "xmm3", "xmm4", "xmm5",
                       "xmm6", "xmm7", "xmm8");
    in += i / sizeof(float);
    out += i / sizeof(float);
    frames &= 7;
  }
#endif
  while (frames--) {
    out[0] += in[0] * left;
    out[1] += in[1] * right;
    out += 2;
    in += 2;
  }
}
#endif
