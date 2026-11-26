/* Host leak gate for the stock virglrenderer 1.2.0 the compositor embeds.
 *
 * The device under test is compositor/src/gpu_host.c, compiled unmodified and driven only through its struct lkl_gpu_host_ops table,
 * exactly as the core's device model drives it: so the library is initialised by the first op, with the flags gpu_host.c passes
 * (USE_EGL | USE_SURFACELESS | THREAD_SYNC | ASYNC_FENCE_CB | RENDER_SERVER, callbacks version 3, the stock render server on a thread).
 * The "guest" is this file: it encodes the virgl command stream a Mesa virgl client sends for a game's shader work (TGSI text for vs/fs
 * pairs of game size, state objects, a vertex buffer, a sampled texture, a render target, one draw per program) and submits it with
 * ops->submit_cmd.
 *
 * Load (all counts are options; these are the gate's defaults):
 *   warm-up   1x { ctx_create; PROGS_A programs, one draw each; wait; ctx_destroy }       (not graded: one-time lazy state)
 *   phase A   20x same
 *   phase B   20x { ctx_create; PROGS_B programs; ctx_destroy }                              (steamwebhelper-style restarts)
 * After every ctx_destroy (and the resource unrefs the core does) the live heap is measured once the process has settled:
 *   heap = mallinfo2().uordblks + hblkhd (every arena, every mmap'd chunk), plus RSS / RssAnon.
 * Verdict: every graded heap is within TOL percent of the post-warm-up baseline.  --mutant skip_ctx_destroy skips ctx_destroy.
 * --fresh varies the shader set per iteration (new shaders every run: the screen-level caches then show up as growth).
 *
 * Exit status: 0 PASS, 1 FAIL, 2 setup / protocol error. */
#define _GNU_SOURCE
#include <errno.h>
#include <inttypes.h>
#include <malloc.h>
#include <math.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

#include <epoxy/gl.h>
#include <virglrenderer.h>
#include "virgl_hw.h"
#include "virgl_protocol.h"

#include "gpu_host.h"
#include "lkl_gpu_host_ops.h"

/* ---- the executable-side exports the RADV PS5 winsys (host model) looks up with dlsym (see conformance/tools/pmem_host_shim.c) ---- */
__attribute__((visibility("default"))) int ps5wl_gpu_budget_reserve(unsigned kind, uint64_t bytes)
{
	(void)kind;
	(void)bytes;
	return 0;
}
__attribute__((visibility("default"))) void ps5wl_gpu_budget_release(unsigned kind, uint64_t bytes)
{
	(void)kind;
	(void)bytes;
}
__attribute__((visibility("default"))) int ps5wl_venus_gpu_granted(const void *address, size_t length)
{
	(void)address;
	(void)length;
	return 0;
}

/* ---- tiny helpers ---- */
#define PIPE_BUFFER 0u
#define PIPE_TEXTURE_2D 2u
#define PIPE_SHADER_VERTEX 0u
#define PIPE_SHADER_FRAGMENT 1u
#define PIPE_PRIM_TRIANGLES 4u

static void die(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	fprintf(stderr, "leakgate: ");
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	va_end(ap);
	exit(2);
}

static double now_s(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static uint32_t fui(float f)
{
	uint32_t u;
	memcpy(&u, &f, 4);
	return u;
}

struct cmdbuf {
	uint32_t *dw;
	size_t n, cap;
};

static void cb_put(struct cmdbuf *c, uint32_t v)
{
	if (c->n == c->cap) {
		c->cap = c->cap ? c->cap * 2 : 4096;
		c->dw = realloc(c->dw, c->cap * 4);
		if (!c->dw)
			die("out of memory");
	}
	c->dw[c->n++] = v;
}

static void cb_cmd(struct cmdbuf *c, unsigned cmd, unsigned obj, unsigned len)
{
	cb_put(c, VIRGL_CMD0(cmd, obj, len));
}

/* ---- options ---- */
static struct {
	int warm, iters_a, progs_a, iters_b, progs_b;
	bool skip_destroy, fresh, stop_on_fail;
	double tol_pct;
	const char *report;
	bool verbose;
} opt = {1, 20, 2000, 20, 300, false, false, false, 1.0, NULL, false};

/* ---- the ops table under test ---- */
static const struct lkl_gpu_host_ops *ops;

/* No fences.  gpu_host.c forwards vrend's context-fence completions through the sink the core installs (set_fence_cb), and every context fence
 * makes Zink export a sync file from the RADV winsys.  In the host model of that winsys the export always fails (VK_ERROR_OUT_OF_HOST_MEMORY):
 * deps/mesa/ps5_syncfd.c compiled for the host includes glibc's <threads.h> (mtx_plain == 0) but links Mesa's own mtx_init, which rejects
 * type 0 and returns thrd_error, so init_exports() never marks the export machinery initialised.  The GPU is therefore awaited the way a guest
 * does without fences: a one-pixel read of the render target (glReadPixels inside vrend: Zink flushes and waits on its own batch fence). */
static unsigned long fences_seen;

static void fence_cb(void *cookie, unsigned int ctx_id, unsigned int ring_idx, unsigned long fence_id)
{
	(void)cookie;
	(void)ctx_id;
	(void)ring_idx;
	(void)fence_id;
	__atomic_add_fetch(&fences_seen, 1, __ATOMIC_RELAXED);
}

static void gpu_wait(unsigned ctx, uint32_t rt)
{
	uint8_t px[4];
	struct iovec iov = {px, sizeof px};
	struct virgl_box box = {0, 0, 0, 1, 1, 1};
	int rc = ops->transfer_read_iov(rt, ctx, 0, 4, 0, &box, 0, &iov, 1);
	if (rc)
		die("gpu_wait: transfer_read_iov ctx %u: %d", ctx, rc);
}

static void submit(unsigned ctx, struct cmdbuf *c, const char *what)
{
	if (!c->n)
		return;
	int rc = ops->submit_cmd(c->dw, (int)ctx, (int)c->n);
	if (rc)
		die("submit_cmd (%s) ctx %u: %d (%zu dwords)", what, ctx, rc, c->n);
	c->n = 0;
}

/* ---- TGSI text of "game sized" shaders ----
 * Every shader is a chain of vec4 ALU ops over four temporaries (each result is read two and three ops later, so nothing is dead), seeded from
 * the attributes / varyings / texture samples, with per-program immediates and opcode mix, plus constants of buffer 0. The program id fixes
 * everything: program i of one iteration is distinct from every other program of it. */
struct rng {
	uint64_t s;
};
static uint32_t rnd(struct rng *r)
{
	r->s = r->s * 6364136223846793005ull + 1442695040888963407ull;
	return (uint32_t)(r->s >> 33);
}

struct text {
	char *p;
	size_t n, cap;
};
static void tx(struct text *t, const char *fmt, ...)
{
	va_list ap;
	for (;;) {
		va_start(ap, fmt);
		int w = vsnprintf(t->p + t->n, t->cap - t->n, fmt, ap);
		va_end(ap);
		if (w < 0)
			die("vsnprintf");
		if ((size_t)w < t->cap - t->n) {
			t->n += (size_t)w;
			return;
		}
		t->cap = t->cap ? t->cap * 2 : 8192;
		t->p = realloc(t->p, t->cap);
		if (!t->p)
			die("out of memory");
	}
}

/* Four independent dependency chains (TEMP[c] = op(TEMP[c], leaf, leaf)); the leaves are constants, immediates and the stage's inputs.  The chains
 * meet only in the few closing ops.  (Chains whose every result feeds several later ops make Mesa's nir_opt_varyings gather_used_input_loads walk
 * the shared expression tree without memoisation: exponential in the op count.  That is a property of Mesa's pass, not of the lifecycle under test.) */
static void emit_chain(struct text *t, struct rng *r, int nops, int *line, int nin)
{
	static const char *const op3[] = {"MAD", "LRP"};
	static const char *const op2[] = {"MUL", "ADD", "MAX", "MIN", "DP3", "DP4"};
	static const char *const op1[] = {"FRC", "ABS"};
	static const char sw[] = "xyzw";
	const int nimm = nops / 2 + 1;
	for (int k = 0; k < nops; k++) {
		const int d = k & 3;
		const unsigned kind = rnd(r) % 8;
		char leaf[2][40];
		for (int l = 0; l < 2; l++) {
			const unsigned w = rnd(r) % 3;
			char swz[8] = {'.', sw[rnd(r) & 3], sw[rnd(r) & 3], sw[rnd(r) & 3], sw[rnd(r) & 3], 0};
			if (w == 0)
				snprintf(leaf[l], sizeof leaf[l], "CONST[%u]%s", rnd(r) % 32, swz);
			else if (w == 1)
				snprintf(leaf[l], sizeof leaf[l], "IMM[%u]%s", rnd(r) % (unsigned)nimm, swz);
			else
				snprintf(leaf[l], sizeof leaf[l], "IN[%u]%s", rnd(r) % (unsigned)nin, swz);
		}
		if (kind < 3)
			tx(t, "%3d: %s TEMP[%d], TEMP[%d], %s, %s\n", (*line)++, op3[kind & 1], d, d, leaf[0], leaf[1]);
		else if (kind < 7)
			tx(t, "%3d: %s TEMP[%d], TEMP[%d], %s\n", (*line)++, op2[rnd(r) % 6], d, d, leaf[0]);
		else
			tx(t, "%3d: %s TEMP[%d], TEMP[%d]\n", (*line)++, op1[rnd(r) % 2], d, d);
	}
}

static void emit_imms(struct text *t, struct rng *r, int n)
{
	for (int i = 0; i < n; i++) {
		float v[4];
		for (int j = 0; j < 4; j++)
			v[j] = ((float)(rnd(r) % 20001) - 10000.0f) / 5000.0f;
		tx(t, "IMM[%d] FLT32 {%9.4f, %9.4f, %9.4f, %9.4f}\n", i, v[0], v[1], v[2], v[3]);
	}
}

static char *gen_vs(uint32_t seed, uint32_t *ntok)
{
	struct rng r = {0x5eed0000ull + seed * 2654435761ull};
	struct text t = {0};
	const int nops = 48 + (int)(seed % 33);
	tx(&t, "VERT\nDCL IN[0]\nDCL IN[1]\nDCL IN[2]\nDCL IN[3]\n");
	tx(&t, "DCL OUT[0], POSITION\nDCL OUT[1], GENERIC[0]\nDCL OUT[2], GENERIC[1]\nDCL OUT[3], GENERIC[2]\n");
	tx(&t, "DCL CONST[0..31]\nDCL TEMP[0..3]\n");
	emit_imms(&t, &r, nops / 2 + 1);
	int line = 0;
	tx(&t, "%3d: MOV TEMP[0], IN[1]\n", line++);
	tx(&t, "%3d: MOV TEMP[1], IN[2]\n", line++);
	tx(&t, "%3d: MOV TEMP[2], IN[3]\n", line++);
	tx(&t, "%3d: MOV TEMP[3], IN[0]\n", line++);
	emit_chain(&t, &r, nops, &line, 4);
	tx(&t, "%3d: MOV OUT[0], IN[0]\n", line++);
	tx(&t, "%3d: MOV OUT[1], TEMP[0]\n", line++);
	tx(&t, "%3d: MUL OUT[2], TEMP[1], TEMP[2]\n", line++);
	tx(&t, "%3d: ADD OUT[3], TEMP[3], IN[3]\n", line++);
	tx(&t, "%3d: END\n", line++);
	*ntok = 64 + 24 * (uint32_t)line;
	return t.p;
}

static char *gen_fs(uint32_t seed, uint32_t *ntok)
{
	struct rng r = {0xf5eed000ull + seed * 2654435761ull};
	struct text t = {0};
	const int nops = 96 + (int)(seed % 65);
	const int nsamp = 1 + (int)(seed % 4);
	tx(&t, "FRAG\nPROPERTY FS_COLOR0_WRITES_ALL_CBUFS 1\n");
	tx(&t, "DCL IN[0], GENERIC[0], PERSPECTIVE\nDCL IN[1], GENERIC[1], PERSPECTIVE\nDCL IN[2], GENERIC[2], PERSPECTIVE\n");
	tx(&t, "DCL OUT[0], COLOR\n");
	for (int s = 0; s < nsamp; s++)
		tx(&t, "DCL SAMP[%d]\nDCL SVIEW[%d], 2D, FLOAT\n", s, s);
	tx(&t, "DCL CONST[0..31]\nDCL TEMP[0..3]\n");
	emit_imms(&t, &r, nops / 2 + 1);
	int line = 0;
	tx(&t, "%3d: TEX TEMP[0], IN[0], SAMP[0], 2D\n", line++);
	tx(&t, "%3d: MOV TEMP[1], IN[1]\n", line++);
	tx(&t, "%3d: MOV TEMP[2], IN[2]\n", line++);
	tx(&t, "%3d: MOV TEMP[3], IN[0]\n", line++);
	for (int s = 1; s < nsamp; s++) {
		tx(&t, "%3d: TEX TEMP[%d], TEMP[%d], SAMP[%d], 2D\n", line++, s % 4, (s + 1) % 4, s);
	}
	emit_chain(&t, &r, nops, &line, 3);
	tx(&t, "%3d: MAD TEMP[0], TEMP[0], TEMP[1], TEMP[2]\n", line++);
	tx(&t, "%3d: MAD OUT[0], TEMP[2], TEMP[3], TEMP[0]\n", line++);
	tx(&t, "%3d: END\n", line++);
	*ntok = 64 + 24 * (uint32_t)line;
	return t.p;
}

static void put_shader(struct cmdbuf *c, uint32_t handle, unsigned type, const char *text, uint32_t ntok)
{
	const uint32_t len = (uint32_t)strlen(text) + 1;
	const uint32_t tdw = (len + 3) / 4;
	cb_cmd(c, VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJECT_SHADER, 5 + tdw);
	cb_put(c, handle);
	cb_put(c, type);
	cb_put(c, VIRGL_OBJ_SHADER_OFFSET_VAL(len));
	cb_put(c, ntok);
	cb_put(c, 0); /* no stream output */
	const size_t at = c->n;
	for (uint32_t i = 0; i < tdw; i++)
		cb_put(c, 0);
	memcpy(&c->dw[at], text, len);
}

static void put_bind_shader(struct cmdbuf *c, uint32_t handle, unsigned type)
{
	cb_cmd(c, VIRGL_CCMD_BIND_SHADER, 0, 2);
	cb_put(c, handle);
	cb_put(c, type);
}

static void put_bind(struct cmdbuf *c, unsigned obj, uint32_t handle)
{
	cb_cmd(c, VIRGL_CCMD_BIND_OBJECT, obj, 1);
	cb_put(c, handle);
}

static void put_draw(struct cmdbuf *c)
{
	cb_cmd(c, VIRGL_CCMD_DRAW_VBO, 0, VIRGL_DRAW_VBO_SIZE);
	cb_put(c, 0);                  /* start */
	cb_put(c, 3);                  /* count */
	cb_put(c, PIPE_PRIM_TRIANGLES);
	cb_put(c, 0);                  /* indexed */
	cb_put(c, 1);                  /* instances */
	cb_put(c, 0);                  /* index bias */
	cb_put(c, 0);                  /* start instance */
	cb_put(c, 0);                  /* primitive restart */
	cb_put(c, 0);                  /* restart index */
	cb_put(c, 0);                  /* min index */
	cb_put(c, ~0u);                /* max index */
	cb_put(c, 0);                  /* count from SO */
}

static void put_consts(struct cmdbuf *c, unsigned shader, const float *v, unsigned nvec4)
{
	cb_cmd(c, VIRGL_CCMD_SET_CONSTANT_BUFFER, 0, nvec4 * 4 + 2);
	cb_put(c, shader);
	cb_put(c, 0);
	for (unsigned i = 0; i < nvec4 * 4; i++)
		cb_put(c, fui(v[i]));
}

/* The allocation-site census (heapsites.c, LD_PRELOAD via run.py --census) is optional: its dump function is looked up weakly. */
extern void heapsites_dump(const char *tag) __attribute__((weak));
static void census_dump(const char *what, int n)
{
	if (!heapsites_dump)
		return;
	char tag[64];
	snprintf(tag, sizeof tag, "%s %d", what, n);
	heapsites_dump(tag);
}

/* ---- measurements ---- */
struct sample {
	size_t heap, uord, hblk, arena;
	long rss_kb, anon_kb;
	int maps;
};

static void proc_status(long *rss, long *anon, int *maps)
{
	*rss = *anon = 0;
	FILE *f = fopen("/proc/self/status", "r");
	char line[256];
	while (f && fgets(line, sizeof line, f)) {
		if (!strncmp(line, "VmRSS:", 6))
			*rss = atol(line + 6);
		else if (!strncmp(line, "RssAnon:", 8))
			*anon = atol(line + 8);
	}
	if (f)
		fclose(f);
	*maps = 0;
	f = fopen("/proc/self/maps", "r");
	while (f && fgets(line, sizeof line, f))
		(*maps)++;
	if (f)
		fclose(f);
}

static void sample_now(struct sample *s)
{
	struct mallinfo2 mi = mallinfo2();
	s->uord = mi.uordblks;
	s->hblk = mi.hblkhd;
	s->arena = mi.arena;
	s->heap = mi.uordblks + mi.hblkhd;
	proc_status(&s->rss_kb, &s->anon_kb, &s->maps);
}

/* wait until the heap is quiet: other threads (vrend sync, Zink/RADV queues) may still be freeing after the destroy */
static void sample_settled(struct sample *s)
{
	struct sample prev;
	sample_now(&prev);
	int stable = 0;
	for (int i = 0; i < 200 && stable < 5; i++) {
		usleep(50 * 1000);
		sample_now(s);
		stable = (s->heap == prev.heap) ? stable + 1 : 0;
		prev = *s;
	}
	sample_now(s);
}

/* ---- one context's life ---- */
struct res {
	uint32_t rt, tex, vbo;
};

static unsigned res_serial = 1000;

static void res_create(struct res *r)
{
	struct virgl_renderer_resource_create_args a;
	memset(&a, 0, sizeof a);
	a.handle = r->rt = ++res_serial;
	a.target = PIPE_TEXTURE_2D;
	a.format = VIRGL_FORMAT_R8G8B8A8_UNORM;
	a.bind = VIRGL_BIND_RENDER_TARGET | VIRGL_BIND_SAMPLER_VIEW;
	a.width = a.height = 64;
	a.depth = a.array_size = 1;
	if (ops->resource_create(&a, NULL, 0))
		die("resource_create rt");
	memset(&a, 0, sizeof a);
	a.handle = r->tex = ++res_serial;
	a.target = PIPE_TEXTURE_2D;
	a.format = VIRGL_FORMAT_R8G8B8A8_UNORM;
	a.bind = VIRGL_BIND_SAMPLER_VIEW;
	a.width = a.height = 64;
	a.depth = a.array_size = 1;
	if (ops->resource_create(&a, NULL, 0))
		die("resource_create tex");
	memset(&a, 0, sizeof a);
	a.handle = r->vbo = ++res_serial;
	a.target = PIPE_BUFFER;
	a.format = VIRGL_FORMAT_R8_UNORM;
	a.bind = VIRGL_BIND_VERTEX_BUFFER;
	a.width = 3 * 64;
	a.height = a.depth = a.array_size = 1;
	if (ops->resource_create(&a, NULL, 0))
		die("resource_create vbo");
}

static void res_attach(unsigned ctx, const struct res *r)
{
	ops->ctx_attach_resource((int)ctx, (int)r->rt);
	ops->ctx_attach_resource((int)ctx, (int)r->tex);
	ops->ctx_attach_resource((int)ctx, (int)r->vbo);
}

static void res_release(unsigned ctx, const struct res *r)
{
	const uint32_t ids[3] = {r->rt, r->tex, r->vbo};
	for (int i = 0; i < 3; i++)
		ops->ctx_detach_resource((int)ctx, (int)ids[i]);
	for (int i = 0; i < 3; i++)
		ops->resource_unref(ids[i]);
}

enum { H_SURF = 1, H_BLEND, H_DSA, H_RS, H_VE, H_SVIEW, H_SSTATE, H_PROG = 100 };

static void put_state(struct cmdbuf *c, const struct res *r)
{
	/* render target */
	cb_cmd(c, VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJECT_SURFACE, VIRGL_OBJ_SURFACE_SIZE);
	cb_put(c, H_SURF);
	cb_put(c, r->rt);
	cb_put(c, VIRGL_FORMAT_R8G8B8A8_UNORM);
	cb_put(c, 0);
	cb_put(c, 0);
	cb_cmd(c, VIRGL_CCMD_SET_FRAMEBUFFER_STATE, 0, VIRGL_SET_FRAMEBUFFER_STATE_SIZE(1));
	cb_put(c, 1);
	cb_put(c, 0);
	cb_put(c, H_SURF);
	/* blend: RGBA writes, no blending */
	cb_cmd(c, VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJECT_BLEND, VIRGL_OBJ_BLEND_SIZE);
	cb_put(c, H_BLEND);
	cb_put(c, 0);
	cb_put(c, 0);
	for (int i = 0; i < VIRGL_MAX_COLOR_BUFS; i++)
		cb_put(c, VIRGL_OBJ_BLEND_S2_RT_COLORMASK(0xf));
	put_bind(c, VIRGL_OBJECT_BLEND, H_BLEND);
	/* depth/stencil/alpha: all off */
	cb_cmd(c, VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJECT_DSA, VIRGL_OBJ_DSA_SIZE);
	cb_put(c, H_DSA);
	for (int i = 0; i < 4; i++)
		cb_put(c, 0);
	put_bind(c, VIRGL_OBJECT_DSA, H_DSA);
	/* rasterizer: fill, no culling, depth clip, half-pixel centre */
	cb_cmd(c, VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJECT_RASTERIZER, VIRGL_OBJ_RS_SIZE);
	cb_put(c, H_RS);
	cb_put(c, VIRGL_OBJ_RS_S0_DEPTH_CLIP(1) | VIRGL_OBJ_RS_S0_HALF_PIXEL_CENTER(1) | VIRGL_OBJ_RS_S0_BOTTOM_EDGE_RULE(1));
	cb_put(c, fui(1.0f));
	cb_put(c, 0);
	cb_put(c, 0);
	cb_put(c, fui(1.0f));
	cb_put(c, 0);
	cb_put(c, 0);
	cb_put(c, 0);
	put_bind(c, VIRGL_OBJECT_RASTERIZER, H_RS);
	/* four float4 attributes of one interleaved buffer */
	cb_cmd(c, VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJECT_VERTEX_ELEMENTS, VIRGL_OBJ_VERTEX_ELEMENTS_SIZE(4));
	cb_put(c, H_VE);
	for (int i = 0; i < 4; i++) {
		cb_put(c, 16 * i);
		cb_put(c, 0);
		cb_put(c, 0);
		cb_put(c, VIRGL_FORMAT_R32G32B32A32_FLOAT);
	}
	put_bind(c, VIRGL_OBJECT_VERTEX_ELEMENTS, H_VE);
	cb_cmd(c, VIRGL_CCMD_SET_VERTEX_BUFFERS, 0, VIRGL_SET_VERTEX_BUFFERS_SIZE(1));
	cb_put(c, 64);
	cb_put(c, 0);
	cb_put(c, r->vbo);
	/* one oversized triangle covering the target; attributes 1..3 are texcoord / colours */
	static const float verts[3][16] = {
		{-1, -1, 0, 1, 0, 0, 0, 1, 0.1f, 0.2f, 0.3f, 1, 1, 0, 0, 1},
		{3, -1, 0, 1, 2, 0, 0, 1, 0.4f, 0.5f, 0.6f, 1, 0, 1, 0, 1},
		{-1, 3, 0, 1, 0, 2, 0, 1, 0.7f, 0.8f, 0.9f, 1, 0, 0, 1, 1},
	};
	cb_cmd(c, VIRGL_CCMD_RESOURCE_INLINE_WRITE, 0, 11 + 48);
	cb_put(c, r->vbo);
	cb_put(c, 0);
	cb_put(c, 0);
	cb_put(c, 0);
	cb_put(c, 0);
	cb_put(c, 0);
	cb_put(c, 0);
	cb_put(c, 0);
	cb_put(c, 3 * 64);
	cb_put(c, 1);
	cb_put(c, 1);
	for (int i = 0; i < 48; i++)
		cb_put(c, fui(((const float *)verts)[i]));
	cb_cmd(c, VIRGL_CCMD_SET_VIEWPORT_STATE, 0, VIRGL_SET_VIEWPORT_STATE_SIZE(1));
	cb_put(c, 0);
	cb_put(c, fui(32.0f));
	cb_put(c, fui(32.0f));
	cb_put(c, fui(0.5f));
	cb_put(c, fui(32.0f));
	cb_put(c, fui(32.0f));
	cb_put(c, fui(0.5f));
	/* four samplers of the fragment stage, all the same texture */
	cb_cmd(c, VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJECT_SAMPLER_VIEW, VIRGL_OBJ_SAMPLER_VIEW_SIZE);
	cb_put(c, H_SVIEW);
	cb_put(c, r->tex);
	cb_put(c, VIRGL_FORMAT_R8G8B8A8_UNORM | (PIPE_TEXTURE_2D << 24));
	cb_put(c, 0);
	cb_put(c, 0);
	cb_put(c, VIRGL_OBJ_SAMPLER_VIEW_SWIZZLE_R(0) | VIRGL_OBJ_SAMPLER_VIEW_SWIZZLE_G(1) | VIRGL_OBJ_SAMPLER_VIEW_SWIZZLE_B(2) |
		       VIRGL_OBJ_SAMPLER_VIEW_SWIZZLE_A(3));
	cb_cmd(c, VIRGL_CCMD_SET_SAMPLER_VIEWS, 0, VIRGL_SET_SAMPLER_VIEWS_SIZE(4));
	cb_put(c, PIPE_SHADER_FRAGMENT);
	cb_put(c, 0);
	for (int i = 0; i < 4; i++)
		cb_put(c, H_SVIEW);
	cb_cmd(c, VIRGL_CCMD_CREATE_OBJECT, VIRGL_OBJECT_SAMPLER_STATE, VIRGL_OBJ_SAMPLER_STATE_SIZE);
	cb_put(c, H_SSTATE);
	cb_put(c, VIRGL_OBJ_SAMPLE_STATE_S0_WRAP_S(0) | VIRGL_OBJ_SAMPLE_STATE_S0_WRAP_T(0) | VIRGL_OBJ_SAMPLE_STATE_S0_WRAP_R(0) |
		       VIRGL_OBJ_SAMPLE_STATE_S0_MIN_IMG_FILTER(1) | VIRGL_OBJ_SAMPLE_STATE_S0_MAG_IMG_FILTER(1));
	cb_put(c, 0);
	cb_put(c, 0);
	cb_put(c, fui(1000.0f));
	for (int i = 0; i < 4; i++)
		cb_put(c, 0);
	cb_cmd(c, VIRGL_CCMD_BIND_SAMPLER_STATES, 0, VIRGL_BIND_SAMPLER_STATES(4));
	cb_put(c, PIPE_SHADER_FRAGMENT);
	cb_put(c, 0);
	for (int i = 0; i < 4; i++)
		cb_put(c, H_SSTATE);
	/* constants of both stages */
	float k[32 * 4];
	for (int i = 0; i < 32 * 4; i++)
		k[i] = 0.25f + (float)(i % 7) * 0.125f;
	put_consts(c, PIPE_SHADER_VERTEX, k, 32);
	put_consts(c, PIPE_SHADER_FRAGMENT, k, 32);
}

/* one draw with a plain fragment colour, read back: proves the whole stream (state, shaders, draw, Zink, RADV model) really executes */
struct ctxlife {
	double t_build, t_destroy;
	size_t heap_before_destroy;
};

static unsigned ctx_serial = 1;

static void run_context(int nprogs, uint32_t seed_base, struct ctxlife *life)
{
	const unsigned ctx = ctx_serial++;
	char name[32];
	const int nlen = snprintf(name, sizeof name, "leakgate-%u", ctx);
	double t0 = now_s();
	int rc = ops->ctx_create(ctx, 2 /* VIRTGPU_DRM_CAPSET_VIRGL2 */, (unsigned)nlen, name);
	if (rc)
		die("ctx_create %u: %d", ctx, rc);
	struct res r;
	res_create(&r);
	res_attach(ctx, &r);
	struct cmdbuf c = {0};
	put_state(&c, &r);
	submit(ctx, &c, "state");
	for (int i = 0; i < nprogs; i++) {
		uint32_t nt_v, nt_f;
		char *vs = gen_vs(seed_base + (uint32_t)i, &nt_v);
		char *fs = gen_fs(seed_base + (uint32_t)i, &nt_f);
		const uint32_t hv = H_PROG + 2 * (uint32_t)i, hf = hv + 1;
		put_shader(&c, hv, PIPE_SHADER_VERTEX, vs, nt_v);
		put_shader(&c, hf, PIPE_SHADER_FRAGMENT, fs, nt_f);
		put_bind_shader(&c, hv, PIPE_SHADER_VERTEX);
		put_bind_shader(&c, hf, PIPE_SHADER_FRAGMENT);
		put_draw(&c);
		free(vs);
		free(fs);
		submit(ctx, &c, "program");
		if ((i + 1) % 50 == 0) {
			gpu_wait(ctx, r.rt);
			if (opt.verbose) {
				struct sample sm;
				sample_now(&sm);
				printf("  ctx %u: %d programs, %.1fs, heap %zu rss_kb %ld\n", ctx, i + 1, now_s() - t0, sm.heap, sm.rss_kb);
			}
		}
	}
	gpu_wait(ctx, r.rt);
	free(c.dw);
	/* vrend's GL context of this context is current on this thread: any GL error of the stream (a failed link shows up at the draw) is reported */
	for (GLenum e; (e = glGetError()) != GL_NO_ERROR;)
		printf("leakgate: ctx %u: glGetError 0x%x after the stream\n", ctx, e);
	life->t_build = now_s() - t0;
	struct sample pre;
	sample_now(&pre);
	life->heap_before_destroy = pre.heap;
	t0 = now_s();
	res_release(ctx, &r);
	if (!opt.skip_destroy)
		ops->ctx_destroy(ctx);
	life->t_destroy = now_s() - t0;
}

/* ---- main ---- */
struct row {
	const char *phase;
	int iter;
	struct sample s;
	struct ctxlife life;
	double dev_pct;
	bool ok;
};

int main(int argc, char **argv)
{
	for (int i = 1; i < argc; i++) {
		const char *a = argv[i];
		if (!strcmp(a, "--mutant") && i + 1 < argc) {
			if (strcmp(argv[++i], "skip_ctx_destroy"))
				die("unknown mutant %s (skip_ctx_destroy)", argv[i]);
			opt.skip_destroy = true;
		} else if (!strcmp(a, "--fresh"))
			opt.fresh = true;
		else if (!strcmp(a, "--stop-on-fail"))
			opt.stop_on_fail = true;
		else if (!strcmp(a, "--warm") && i + 1 < argc)
			opt.warm = atoi(argv[++i]);
		else if (!strcmp(a, "--iters-a") && i + 1 < argc)
			opt.iters_a = atoi(argv[++i]);
		else if (!strcmp(a, "--progs-a") && i + 1 < argc)
			opt.progs_a = atoi(argv[++i]);
		else if (!strcmp(a, "--iters-b") && i + 1 < argc)
			opt.iters_b = atoi(argv[++i]);
		else if (!strcmp(a, "--progs-b") && i + 1 < argc)
			opt.progs_b = atoi(argv[++i]);
		else if (!strcmp(a, "--tol-pct") && i + 1 < argc)
			opt.tol_pct = atof(argv[++i]);
		else if (!strcmp(a, "--report") && i + 1 < argc)
			opt.report = argv[++i];
		else if (!strcmp(a, "-v"))
			opt.verbose = true;
		else
			die("usage: leakgate [--mutant skip_ctx_destroy] [--fresh] [--warm N] [--iters-a N --progs-a N] [--iters-b N --progs-b N] "
			    "[--tol-pct P] [--stop-on-fail] [--report file] [-v]");
	}
	setvbuf(stdout, NULL, _IOLBF, 0);

	ops = ps5wl_gpu_host_ops();
	if (ops->version != LKL_GPU_HOST_OPS_VERSION || ops->size != sizeof(*ops))
		die("ops table ABI mismatch");
	ops->set_fence_cb(fence_cb, NULL);
	/* what the core does at BOOT: ask for the capset, which initialises virglrenderer on this thread */
	unsigned max_ver = 0, max_size = 0;
	if (ops->get_cap_set(2, &max_ver, &max_size))
		die("get_cap_set(VIRGL2) failed: the host GL stack did not come up");
	void *caps = calloc(1, max_size);
	ops->fill_caps(2, max_ver, caps);
	free(caps);

	struct sample init;
	sample_settled(&init);
	printf("init: heap=%zu rss_kb=%ld anon_kb=%ld maps=%d (virglrenderer up, no context yet)\n", init.heap, init.rss_kb, init.anon_kb, init.maps);

	struct ctxlife life;
	struct sample baseline = init;
	bool have_base = false;
	for (int w = 0; w < opt.warm; w++) {
		double t0 = now_s();
		run_context(opt.progs_a, 0, &life);
		sample_settled(&baseline);
		census_dump("warm", w);
		have_base = true;
		printf("warm-up %d: %d programs built+drawn in %.1fs (heap before destroy %zu), destroy %.2fs, heap after %zu rss_kb=%ld total %.1fs\n", w,
		       opt.progs_a, life.t_build, life.heap_before_destroy, life.t_destroy, baseline.heap, baseline.rss_kb, now_s() - t0);
	}
	if (!have_base)
		die("--warm 0: no baseline");
	printf("baseline (after warm-up destroy): heap=%zu rss_kb=%ld anon_kb=%ld maps=%d tolerance=%.2f%% = %.0f bytes\n", baseline.heap,
	       baseline.rss_kb, baseline.anon_kb, baseline.maps, opt.tol_pct, (double)baseline.heap * opt.tol_pct / 100.0);

	const int planned = opt.iters_a + opt.iters_b;
	if (planned == 0) { /* a probe of the warm-up only */
		ps5wl_gpu_host_stop();
		return 0;
	}
	int total = planned; /* shrinks when --stop-on-fail ends the run early */
	struct row *rows = calloc((size_t)planned + 1, sizeof *rows);
	bool fail = false;
	printf("%-5s %4s %12s %9s %12s %12s %9s %8s %8s %7s %s\n", "phase", "iter", "heap_after", "dev_%", "heap_before", "rss_kb", "anon_kb", "maps", "build_s", "dstr_s",
	       "verdict");
	for (int n = 0; n < planned; n++) {
		const bool a = n < opt.iters_a;
		struct row *row = &rows[n];
		row->phase = a ? "A" : "B";
		row->iter = a ? n + 1 : n - opt.iters_a + 1;
		run_context(a ? opt.progs_a : opt.progs_b, opt.fresh ? (uint32_t)(10000 * (n + 1)) : 0, &row->life);
		sample_settled(&row->s);
		census_dump(row->phase, row->iter);
		row->dev_pct = 100.0 * ((double)row->s.heap - (double)baseline.heap) / (double)baseline.heap;
		row->ok = fabs(row->dev_pct) <= opt.tol_pct;
		fail |= !row->ok;
		printf("%-5s %4d %12zu %+9.3f %12zu %12ld %9ld %8d %8.1f %7.2f %s\n", row->phase, row->iter, row->s.heap, row->dev_pct, row->life.heap_before_destroy,
		       row->s.rss_kb, row->s.anon_kb, row->s.maps, row->life.t_build, row->life.t_destroy, row->ok ? "ok" : "OUT");
		if (!row->ok && opt.stop_on_fail) {
			total = n + 1;
			printf("stopped after the first out-of-tolerance iteration (--stop-on-fail)\n");
			break;
		}
	}

	struct sample trimmed;
	malloc_trim(0);
	sample_settled(&trimmed);
	printf("after malloc_trim(0): heap=%zu rss_kb=%ld anon_kb=%ld\n", trimmed.heap, trimmed.rss_kb, trimmed.anon_kb);

	double worst = 0;
	for (int n = 0; n < total; n++)
		if (fabs(rows[n].dev_pct) > fabs(worst))
			worst = rows[n].dev_pct;
	const struct sample *last = &rows[total - 1].s;
	printf("summary: mutant=%s fresh=%d baseline_heap=%zu last_heap=%zu (%+.3f%%) worst=%+.3f%% tol=%.2f%% baseline_rss_kb=%ld last_rss_kb=%ld\n",
	       opt.skip_destroy ? "skip_ctx_destroy" : "none", opt.fresh, baseline.heap, last->heap, rows[total - 1].dev_pct, worst, opt.tol_pct,
	       baseline.rss_kb, last->rss_kb);
	/* informational drift: least-squares bytes per context cycle over the graded iterations (the gate's verdict is the tolerance above, not this) */
	if (total >= 3) {
		double sx = 0, sy = 0, sxx = 0, sxy = 0;
		for (int n = 0; n < total; n++) {
			sx += n;
			sy += (double)rows[n].s.heap;
			sxx += (double)n * n;
			sxy += (double)n * (double)rows[n].s.heap;
		}
		const double slope = (total * sxy - sx * sy) / (total * sxx - sx * sx);
		printf("drift: %+.1f bytes per context cycle (least squares over %d graded cycles) = %+.4f%% of the baseline per 100 cycles\n", slope, total, 100.0 * slope * 100.0 / (double)baseline.heap);
	}
	if (opt.report) {
		FILE *f = fopen(opt.report, "w");
		if (f) {
			fprintf(f, "phase,iter,heap_after,dev_pct,heap_before,rss_kb,anon_kb,maps,build_s,destroy_s,ok\n");
			fprintf(f, "init,0,%zu,,,%ld,%ld,%d,,,\n", init.heap, init.rss_kb, init.anon_kb, init.maps);
			fprintf(f, "baseline,0,%zu,0,,%ld,%ld,%d,,,\n", baseline.heap, baseline.rss_kb, baseline.anon_kb, baseline.maps);
			for (int n = 0; n < total; n++)
				fprintf(f, "%s,%d,%zu,%.4f,%zu,%ld,%ld,%d,%.2f,%.3f,%d\n", rows[n].phase, rows[n].iter, rows[n].s.heap, rows[n].dev_pct,
					rows[n].life.heap_before_destroy, rows[n].s.rss_kb, rows[n].s.anon_kb, rows[n].s.maps, rows[n].life.t_build, rows[n].life.t_destroy,
					rows[n].ok);
			fclose(f);
		}
	}
	printf("VERDICT: %s\n", fail ? "FAIL" : "PASS");
	fflush(stdout);
	ps5wl_gpu_host_stop();
	return fail ? 1 : 0;
}
