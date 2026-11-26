/* LD_PRELOAD shim for gpu-server/tests/gpud-fp-mode.py: the main thread of the process starts with MXCSR flush-to-zero and denormals-are-zero set,
 * as every thread of the PS5 host process does.   cc -shared -fPIC gpu-server/tests/gpud-fp-mode.c -o daz.so */
#include <xmmintrin.h>
__attribute__((constructor)) static void daz(void) { _mm_setcsr(_mm_getcsr() | 0x8040); }
