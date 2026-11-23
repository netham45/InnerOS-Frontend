/* Which part of a 3D texture upload goes wrong: create a 3D RG8/RGBA8 texture with full mips, glTexSubImage3D a pattern into
 * every level / box, read every texel back (FBO layer + glReadPixels) and compare.  tex3d [fmt] ; fmt = rg8|rgba8|rgba32f */
#define EGL_EGLEXT_PROTOTYPES
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

int main(int argc, char **argv) {
	const char *f = argc > 1 ? argv[1] : "rg8";
	GLenum ifmt = GL_RG8, fmt = GL_RG, type = GL_UNSIGNED_BYTE; int ncomp = 2, bpc = 1;
	if (!strcmp(f, "rgba8")) { ifmt = GL_RGBA8; fmt = GL_RGBA; ncomp = 4; }
	if (!strcmp(f, "rgba32f")) { ifmt = GL_RGBA32F; fmt = GL_RGBA; type = GL_FLOAT; ncomp = 4; bpc = 4; }
	PFNEGLGETPLATFORMDISPLAYEXTPROC gpd = (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
	EGLDisplay dpy = gpd(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
	eglInitialize(dpy, NULL, NULL);
	eglBindAPI(EGL_OPENGL_ES_API);
	EGLint ca[] = { EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT, EGL_SURFACE_TYPE, 0, EGL_NONE };
	EGLConfig cfg; EGLint n;
	eglChooseConfig(dpy, ca, &cfg, 1, &n);
	EGLint xa[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
	EGLContext ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, xa);
	eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx);
	GLuint tex, fbo; glGenTextures(1, &tex); glBindTexture(GL_TEXTURE_3D, tex);
	glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
	int W = 32, H = 64, D = 8, L = 7;
	for (int l = 0; l < L; l++) {
		int w = W >> l ? W >> l : 1, h = H >> l ? H >> l : 1, d = D >> l ? D >> l : 1;
		{ size_t texel = (size_t)ncomp * bpc; uint8_t *ini = malloc((size_t)w * h * d * texel);
		for (int z = 0; z < d; z++) for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) for (int c = 0; c < ncomp; c++) {
			uint8_t v = (uint8_t)(200 - ((x * 3 + y * 5 + z * 7 + l * 11 + c * 17) % 100));
			size_t o = (((size_t)z * h + y) * w + x) * texel + (size_t)c * bpc;
			if (bpc == 1) ini[o] = v; else { float fv = v / 255.0f; memcpy(ini + o, &fv, 4); }
		}
		glTexImage3D(GL_TEXTURE_3D, l, ifmt, w, h, d, 0, fmt, type, ini); free(ini); }
	}
	glTexParameteri(GL_TEXTURE_3D, GL_TEXTURE_MIN_FILTER, GL_NEAREST_MIPMAP_NEAREST);
	/* upload: for each level one box covering everything minus a 1-texel border where possible, texel value = f(x,y,z,l,c) */
	#define VAL(x,y,z,l,c) ((uint8_t)(1 + ((x) * 7 + (y) * 13 + (z) * 29 + (l) * 53 + (c) * 101) % 250))
	int bad = 0, checked = 0;
	glGenFramebuffers(1, &fbo); glBindFramebuffer(GL_FRAMEBUFFER, fbo);
	for (int l = 0; l < L; l++) {
		int w = W >> l ? W >> l : 1, h = H >> l ? H >> l : 1, d = D >> l ? D >> l : 1;
		static const int B[7][6] = { {0,15,2,30,18,6}, {1,7,0,12,1,3}, {1,1,1,4,2,1}, {0,2,0,4,4,1}, {0,3,0,1,1,1}, {0,1,0,1,1,1}, {0,0,0,1,1,1} };
		int x0 = B[l][0], y0 = B[l][1], z0 = B[l][2], bw = B[l][3], bh = B[l][4], bd = B[l][5];
		size_t texel = (size_t)ncomp * bpc;
		uint8_t *src = malloc((size_t)bw * bh * bd * texel);
		for (int z = 0; z < bd; z++) for (int y = 0; y < bh; y++) for (int x = 0; x < bw; x++) for (int c = 0; c < ncomp; c++) {
			uint8_t v = VAL(x, y, z, l, c);
			size_t o = (((size_t)z * bh + y) * bw + x) * texel + (size_t)c * bpc;
			if (bpc == 1) src[o] = v; else { float fv = v / 255.0f; memcpy(src + o, &fv, 4); }
		}
		if (getenv("ROWIMG")) { glPixelStorei(GL_UNPACK_ROW_LENGTH, bw); glPixelStorei(GL_UNPACK_IMAGE_HEIGHT, bh); }
		glTexSubImage3D(GL_TEXTURE_3D, l, x0, y0, z0, bw, bh, bd, fmt, type, src);
		glPixelStorei(GL_UNPACK_ROW_LENGTH, 0); glPixelStorei(GL_UNPACK_IMAGE_HEIGHT, 0);
		free(src);
		for (int z = 0; z < d; z++) {
			glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, tex, l, z);
			uint8_t *px = malloc((size_t)w * h * 4);
			glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px);
			int lbad = 0;
			for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) for (int c = 0; c < (ncomp > 2 ? 4 : 2); c++) {
				int inbox = x >= x0 && x < x0 + bw && y >= y0 && y < y0 + bh && z >= z0 && z < z0 + bd;
				int want = inbox ? VAL(x - x0, y - y0, z - z0, l, c) : (200 - ((x * 3 + y * 5 + z * 7 + l * 11 + c * 17) % 100)), got = px[((size_t)y * w + x) * 4 + c];
				if (bpc == 4) { /* RGBA32F read as UNORM8 */ }
				checked++;
				if (abs(want - got) > 3) { if (!lbad) printf("MISMATCH level %d layer %d (%dx%dx%d box at %d,%d,%d) first at x=%d y=%d c=%d want %d got %d\n", l, z, w, h, d, x0, y0, z0, x, y, c, want, got); lbad++; bad++; }
			}
			free(px);
		}
	}
	printf("%s: checked %d texel components, %d bad\n", f, checked, bad);
	return bad != 0;
}
