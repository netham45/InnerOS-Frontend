/* Minimal surfaceless EGL/GLES probe: renderer strings, GL version, video memory reporting (EGL_MESA_query_renderer,
 * GL_NVX_gpu_memory_info, GL_ATI_meminfo), compressed-texture extensions.  cc glinfo.c -o glinfo -lEGL -lGLESv2 -ldl */
#define EGL_EGLEXT_PROTOTYPES
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/gl.h>
#define EGL_RENDERER_VIDEO_MEMORY_MESA 0x8184
#define EGL_RENDERER_ACCELERATED_MESA 0x8183
#include <stdio.h>
#include <string.h>

int main(int argc, char **argv) {
	int desktop = argc > 1 && !strcmp(argv[1], "gl");
	PFNEGLGETPLATFORMDISPLAYEXTPROC get_display = (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
	EGLDisplay dpy = get_display ? get_display(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL) : eglGetDisplay(EGL_DEFAULT_DISPLAY);
	EGLint major, minor;
	if (!eglInitialize(dpy, &major, &minor)) { printf("eglInitialize failed 0x%x\n", eglGetError()); return 1; }
	printf("EGL %d.%d vendor=%s\n", major, minor, eglQueryString(dpy, EGL_VENDOR));
	const char *ext = eglQueryString(dpy, EGL_EXTENSIONS);
	printf("EGL_MESA_query_renderer: %s\n", ext && strstr(ext, "EGL_MESA_query_renderer") ? "yes" : "no");
	PFNEGLQUERYDISPLAYATTRIBEXTPROC qattr = (PFNEGLQUERYDISPLAYATTRIBEXTPROC)eglGetProcAddress("eglQueryDisplayAttribEXT");
	(void)qattr;
	typedef EGLBoolean (*qr_fn)(EGLDisplay, EGLint, unsigned *);
	qr_fn qr = (qr_fn)eglGetProcAddress("eglQueryRendererIntegerMESA");
	if (qr) {
		unsigned vm = 0, acc = 0;
		qr(dpy, EGL_RENDERER_VIDEO_MEMORY_MESA, &vm);
		qr(dpy, EGL_RENDERER_ACCELERATED_MESA, &acc);
		printf("EGL_RENDERER_VIDEO_MEMORY_MESA = %u MB, accelerated=%u\n", vm, acc);
	}
	eglBindAPI(desktop ? EGL_OPENGL_API : EGL_OPENGL_ES_API);
	EGLint cfg_attr[] = { EGL_SURFACE_TYPE, 0, EGL_RENDERABLE_TYPE, desktop ? EGL_OPENGL_BIT : EGL_OPENGL_ES3_BIT, EGL_NONE };
	EGLConfig cfg; EGLint n = 0;
	eglChooseConfig(dpy, cfg_attr, &cfg, 1, &n);
	EGLint ctx_attr[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
	EGLint gl_attr[] = { EGL_NONE };
	EGLContext ctx = eglCreateContext(dpy, n ? cfg : EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, desktop ? gl_attr : ctx_attr);
	if (ctx == EGL_NO_CONTEXT) { printf("eglCreateContext failed 0x%x\n", eglGetError()); return 1; }
	EGLint pb[] = { EGL_WIDTH, 64, EGL_HEIGHT, 64, EGL_NONE };
	EGLSurface surf = n ? eglCreatePbufferSurface(dpy, cfg, pb) : EGL_NO_SURFACE;
	if (!eglMakeCurrent(dpy, surf, surf, ctx)) { printf("eglMakeCurrent failed 0x%x\n", eglGetError()); return 1; }
	printf("GL_VENDOR=%s\nGL_RENDERER=%s\nGL_VERSION=%s\n", glGetString(GL_VENDOR), glGetString(GL_RENDERER), glGetString(GL_VERSION));
	const char *gx = (const char *)glGetString(GL_EXTENSIONS);
	const char *names[] = { "GL_NVX_gpu_memory_info", "GL_ATI_meminfo", "GL_EXT_texture_compression_s3tc", "GL_EXT_texture_compression_rgtc",
		"GL_EXT_texture_compression_bptc", "GL_KHR_texture_compression_astc_ldr", "GL_EXT_texture_sRGB_decode", "GL_EXT_texture_compression_s3tc_srgb" };
	for (unsigned i = 0; i < sizeof(names) / sizeof(*names); i++)
		printf("%s: %s\n", names[i], gx && strstr(gx, names[i]) ? "yes" : "no");
	if (gx && strstr(gx, "GL_NVX_gpu_memory_info")) {
		GLint v;
		glGetIntegerv(0x9047, &v); printf("NVX dedicated vidmem = %d KB\n", v);
		glGetIntegerv(0x9048, &v); printf("NVX total available = %d KB\n", v);
		glGetIntegerv(0x9049, &v); printf("NVX current available = %d KB\n", v);
	}
	return 0;
}
