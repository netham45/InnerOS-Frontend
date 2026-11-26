/* Host test of the GPU timestamp probe against Zink (over lavapipe): the probe must see advancing timestamps.
 * Built/run by gpu-server/tests/gpud-tsprobe.sh (same Zink + loader shim recipe as zink-scanout-export-host). */
#define _GNU_SOURCE
#include "gpud_tsprobe.h"
#include <EGL/eglext.h>
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(void)
{
    setenv("EGL_PLATFORM", "surfaceless", 0);
    PFNEGLGETPLATFORMDISPLAYEXTPROC get_display = (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
    EGLDisplay dpy = get_display ? get_display(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL) : eglGetDisplay(EGL_DEFAULT_DISPLAY);
    EGLint major, minor;
    assert(dpy != EGL_NO_DISPLAY && eglInitialize(dpy, &major, &minor));
    eglBindAPI(EGL_OPENGL_API);
    const EGLint attrs[] = {EGL_CONTEXT_MAJOR_VERSION, 4, EGL_CONTEXT_MINOR_VERSION, 3,
                            EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT, EGL_NONE};
    EGLContext ctx = eglCreateContext(dpy, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, attrs);
    assert(ctx != EGL_NO_CONTEXT && eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx));
    struct gpud_ts_result r;
    gpud_timestamp_probe(&r);
    printf("%s\n", r.text);
    int failures = 0;
#define CHECK(c, m) do { if (!(c)) { failures++; printf("FAIL: %s\n", m); } else printf("ok:   %s\n", m); } while (0)
    CHECK(r.ok, "probe ran without a GL error");
    CHECK(r.counter_bits > 0, "GL_QUERY_COUNTER_BITS > 0 (timestamps supported, not masked to zero)");
    CHECK(r.t1 > r.t0 && (r.t1 - r.t0) > r.cpu_gap_ns / 2 && (r.t1 - r.t0) < r.cpu_gap_ns * 2 + 50000000,
          "GL_TIMESTAMP advances by about the CPU-measured gap");
    CHECK(r.q1 > r.q0 && (int64_t)(r.q1 - r.q0) > r.q_cpu_gap_ns / 2 && (int64_t)(r.q1 - r.q0) < r.q_cpu_gap_ns * 2 + 50000000,
          "two glQueryCounter results differ by about the gap (non-zero, increasing)");
    printf("RESULT %s\n", failures ? "FAIL" : "PASS");
    return failures != 0;
}
