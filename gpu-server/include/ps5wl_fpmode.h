/* Every thread that runs Mesa, vrend or a Vulkan driver starts with the default floating-point environment (MXCSR 0x1f80: no flush-to-zero, no
 * denormals-are-zero).  The PS5 gives a new thread MXCSR with FTZ/DAZ set: vrend carries integer shader data as float bit patterns
 * (`uintBitsToFloat(uvec4(1000U))`), the host compiler folds those constants as floats, and every integer 1..0x7fffff (an fp32 denormal) became
 * 0 (-0 for the negative range) in the compiled shader: integer constants in colour outputs, varyings and arrays came out as 0
 * (conformance/tools/intexport3.c; reproduced on the host by a process with FTZ|DAZ set: gpu-server/tests/gpud-fp-mode.py). */
#pragma once
#include <stdint.h>
#if defined(__x86_64__) || defined(__i386__)
#include <xmmintrin.h>
#endif
#define PS5WL_MXCSR_DEFAULT 0x1f80u
/* Sets the default environment; returns the MXCSR the thread had (0 where there is none). */
static inline uint32_t ps5wl_fp_mode_default(void)
{
#if defined(__x86_64__) || defined(__i386__)
    const uint32_t before = _mm_getcsr();
    if (before != PS5WL_MXCSR_DEFAULT) _mm_setcsr(PS5WL_MXCSR_DEFAULT);
    return before;
#else
    return 0;
#endif
}
