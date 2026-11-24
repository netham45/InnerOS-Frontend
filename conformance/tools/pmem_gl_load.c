/* P-MEM host load: a GLES3 client that drives the gpud transfer/submit paths the way a browser compositor does, and nothing else.
 *
 *   pmem_gl_load [transfers] [flags]
 *
 * One "transfer" is a texture upload (256x256 RGBA8, 256 KiB), a buffer upload (64 KiB) or a readback (64x64 RGBA8); every
 * round does 2 uploads, 1 draw into an FBO and a glFlush (one SUBMIT_CMD2), every 8th round a readback, every 16th round it
 * destroys one texture and creates a replacement (a resource create/destroy).  flags: letters; 'p' pauses on stdin line at
 * the start and at the end (so a harness can sample the server between phases), 'q' no per-round flush (batched submits), 'v' varied sizes, 'b' uploads
 * from a pixel-unpack buffer, 'd' 16 draws per round, 'D' 4000 draws per round (request streams of ~200 KiB), 'L' a 9 MiB upload every 512 rounds, 'X' a 20 MiB one.
 * Prints "pmem-gl-load done transfers=N rounds=R submits=S" on stdout. */
#define EGL_EGLEXT_PROTOTYPES
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define TEXW 256
#define TEXH 256
#define NTEX 8
#define BUFB (64 * 1024)

static GLuint compile(GLenum type, const char *src)
{
	GLuint s = glCreateShader(type);
	glShaderSource(s, 1, &src, NULL);
	glCompileShader(s);
	GLint ok = 0;
	glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
	if (!ok) { char log[512]; glGetShaderInfoLog(s, sizeof(log), NULL, log); fprintf(stderr, "shader: %s\n", log); exit(2); }
	return s;
}

int main(int argc, char **argv)
{
	long transfers_wanted = argc > 1 ? atol(argv[1]) : 1000;
	const char *flags = argc > 2 ? argv[2] : "";
	int pause_io = strchr(flags, 'p') != NULL, batched = strchr(flags, 'q') != NULL, varied = strchr(flags, 'v') != NULL,
	    use_pbo = strchr(flags, 'b') != NULL, many = strchr(flags, 'd') != NULL, huge = strchr(flags, 'D') != NULL,
	    bigup = strchr(flags, 'L') != NULL || strchr(flags, 'X') != NULL, bigw = strchr(flags, 'X') ? 4096 : 2048, bigh = strchr(flags, 'X') ? 1280 : 1152;
	unsigned rng = 12345;
#define RND(n) (rng = rng * 1664525u + 1013904223u, (int)((rng >> 8) % (unsigned)(n)))
	PFNEGLGETPLATFORMDISPLAYEXTPROC gpd = (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
	EGLDisplay dpy = gpd(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
	if (!eglInitialize(dpy, NULL, NULL)) { fprintf(stderr, "eglInitialize failed\n"); return 2; }
	eglBindAPI(EGL_OPENGL_ES_API);
	EGLint ca[] = { EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE, 0, EGL_NONE };
	EGLConfig cfg; EGLint n;
	eglChooseConfig(dpy, ca, &cfg, 1, &n);
	EGLint xa[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
	EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, xa);
	if (ctx == EGL_NO_CONTEXT || !eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) { fprintf(stderr, "no context\n"); return 2; }

	GLuint prog = glCreateProgram();
	glAttachShader(prog, compile(GL_VERTEX_SHADER,
		"#version 300 es\nlayout(location=0) in vec2 p; layout(location=1) in vec2 t; out vec2 uv;\n"
		"void main(){ uv = t; gl_Position = vec4(p, 0.0, 1.0); }\n"));
	glAttachShader(prog, compile(GL_FRAGMENT_SHADER,
		"#version 300 es\nprecision mediump float; in vec2 uv; uniform sampler2D tx; out vec4 c;\n"
		"void main(){ c = texture(tx, uv); }\n"));
	glLinkProgram(prog);
	glUseProgram(prog);
	glUniform1i(glGetUniformLocation(prog, "tx"), 0);

	GLuint tex[NTEX], vbo, rt, fbo;
	glGenTextures(NTEX, tex);
	for (int i = 0; i < NTEX; i++) {
		glBindTexture(GL_TEXTURE_2D, tex[i]);
		glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, TEXW, TEXH);
		glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
	}
	glGenTextures(1, &rt);
	glBindTexture(GL_TEXTURE_2D, rt);
	glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, 256, 256);
	glGenFramebuffers(1, &fbo);
	glBindFramebuffer(GL_FRAMEBUFFER, fbo);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, rt, 0);
	glGenBuffers(1, &vbo);
	glBindBuffer(GL_ARRAY_BUFFER, vbo);
	glBufferData(GL_ARRAY_BUFFER, BUFB, NULL, GL_DYNAMIC_DRAW);
	glEnableVertexAttribArray(0);
	glEnableVertexAttribArray(1);
	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 16, (void *)0);
	glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 16, (void *)8);
	glViewport(0, 0, 256, 256);

	uint8_t *pix = malloc((size_t)TEXW * TEXH * 4), *back = malloc(256 * 256 * 4);
	GLuint pbo = 0;
	if (use_pbo) { glGenBuffers(1, &pbo); }
	GLuint bigtex = 0;
	uint8_t *bigpix = NULL;
	if (bigup) {
		bigpix = calloc((size_t)bigw * bigh, 4);
		glGenTextures(1, &bigtex);
		glBindTexture(GL_TEXTURE_2D, bigtex);
		glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, bigw, bigh);
	}
	uint8_t *vtx = malloc(BUFB);
	float quad[16] = { -1,-1,0,0,  1,-1,1,0,  -1,1,0,1,  1,1,1,1 };
	if (pause_io) { fprintf(stdout, "pmem-gl-load ready\n"); fflush(stdout); char line[16]; if (!fgets(line, sizeof(line), stdin)) return 2; }

	long transfers = 0, rounds = 0, submits = 0, mark = getenv("PMEM_MARK") ? atol(getenv("PMEM_MARK")) : 0;
	while (transfers < transfers_wanted) {
		if (pause_io && mark && transfers >= mark) {   /* warm-up done: let the harness sample, then go on */
			mark = 0; glFinish();
			fprintf(stdout, "pmem-gl-load marked\n"); fflush(stdout);
			char line[16]; if (!fgets(line, sizeof(line), stdin)) return 2;
		}
		int t = (int)(rounds % NTEX);
		int uw = TEXW, uh = TEXH, bsz = BUFB, rd = 64;
		if (varied) { uw = 16 + RND(497); uh = 16 + RND(497); if (uw > TEXW) uw = TEXW; if (uh > TEXH) uh = TEXH; bsz = 1024 * (1 + RND(64)); rd = 16 + RND(241); }
		memset(pix, (int)(rounds & 0xff), (size_t)uw * uh * 4);
		glBindTexture(GL_TEXTURE_2D, tex[t]);
		if (use_pbo) {
			glBindBuffer(GL_PIXEL_UNPACK_BUFFER, pbo);
			glBufferData(GL_PIXEL_UNPACK_BUFFER, (GLsizeiptr)uw * uh * 4, pix, GL_STREAM_DRAW);
			glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, uw, uh, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
			glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
		} else
			glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, uw, uh, GL_RGBA, GL_UNSIGNED_BYTE, pix);
		transfers++;
		memcpy(vtx, quad, sizeof(quad));
		glBindBuffer(GL_ARRAY_BUFFER, vbo);
		glBufferSubData(GL_ARRAY_BUFFER, 0, bsz, vtx);
		transfers++;
		glBindFramebuffer(GL_FRAMEBUFFER, fbo);
		glActiveTexture(GL_TEXTURE0);
		glBindTexture(GL_TEXTURE_2D, tex[t]);
		for (int d = 0; d < (huge ? 4000 : many ? 16 : 1); d++) glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
		if (rounds % 8 == 7) {
			glReadPixels(0, 0, rd, rd, GL_RGBA, GL_UNSIGNED_BYTE, back);
			transfers++;
			submits++;
		}
		if (bigup && rounds % 512 == 511) {   /* L: 2048x1152 RGBA8 = 9 MiB, X: 4096x1280 = 20 MiB (above the scratch limit: a one-off allocation) */
			glBindTexture(GL_TEXTURE_2D, bigtex);
			glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, bigw, bigh, GL_RGBA, GL_UNSIGNED_BYTE, bigpix);
			transfers++;
		}
		if (rounds % 16 == 15) {
			glDeleteTextures(1, &tex[t]);
			glGenTextures(1, &tex[t]);
			glBindTexture(GL_TEXTURE_2D, tex[t]);
			glTexStorage2D(GL_TEXTURE_2D, 1, GL_RGBA8, TEXW, TEXH);
			glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
		}
		if (!batched) { glFlush(); submits++; }
		rounds++;
	}
	glFinish();
	submits++;
	if (pause_io) { fprintf(stdout, "pmem-gl-load loaded\n"); fflush(stdout); char line[16]; if (!fgets(line, sizeof(line), stdin)) {} }
	glDeleteProgram(prog);
	glDeleteTextures(NTEX, tex);
	glDeleteTextures(1, &rt);
	if (bigtex) glDeleteTextures(1, &bigtex);
	glDeleteFramebuffers(1, &fbo);
	glDeleteBuffers(1, &vbo);
	if (pbo) glDeleteBuffers(1, &pbo);
	glFinish();
	eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	eglDestroyContext(dpy, ctx);
	eglTerminate(dpy);
	printf("pmem-gl-load done transfers=%ld rounds=%ld submits=%ld\n", transfers, rounds, submits);
	return 0;
}
