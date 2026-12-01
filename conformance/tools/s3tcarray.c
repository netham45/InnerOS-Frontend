/* Upload a compressed (DXT1) 2D array / cube array / 3D texture with distinct data per layer, read it back with
 * glGetCompressedTexImage, and report which bytes differ.  Run direct (Zink) and through the virgl client.
 *   cc s3tcarray.c -o s3tcarray -lEGL -lGL -ldl */
#define EGL_EGLEXT_PROTOTYPES
#define GL_GLEXT_PROTOTYPES
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GL/gl.h>
#include <GL/glext.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int main(int argc, char **argv)
{
    const int layers = argc > 1 ? atoi(argv[1]) : 7, w = 32, h = 32;
    PFNEGLGETPLATFORMDISPLAYEXTPROC gd = (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
    EGLDisplay dpy = gd(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL); EGLint a, b; eglInitialize(dpy, &a, &b); eglBindAPI(EGL_OPENGL_API);
    EGLint ca[] = { EGL_SURFACE_TYPE, 0, EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT, EGL_NONE }; EGLConfig cfg; EGLint nc = 0; eglChooseConfig(dpy, ca, &cfg, 1, &nc);
    EGLint xa[] = { EGL_CONTEXT_MAJOR_VERSION, 4, EGL_CONTEXT_MINOR_VERSION, 3, EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_COMPATIBILITY_PROFILE_BIT, EGL_NONE };
    EGLContext ctx = eglCreateContext(dpy, nc ? cfg : EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, xa);
    if (!eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) { printf("no context\n"); return 2; }
    printf("renderer: %s\n", glGetString(GL_RENDERER));
    const GLenum targets[] = { GL_TEXTURE_2D_ARRAY, GL_TEXTURE_3D };
    int bad_total = 0; setvbuf(stdout, NULL, _IONBF, 0);
    for (int t = 0; t < (getenv("S3_3D") ? 2 : 1); t++) {
        const int block = 8, lsz = (w / 4) * (h / 4) * block, total = lsz * layers;
        unsigned char *src = malloc(total), *dst = calloc(1, total);
        for (int z = 0; z < layers; z++) for (int i = 0; i < lsz; i++) src[z * lsz + i] = (unsigned char)(z * 37 + i * 11 + (i >> 3) * 5);
        GLuint tex; glGenTextures(1, &tex); glBindTexture(targets[t], tex);
        glTexParameteri(targets[t], GL_TEXTURE_MAX_LEVEL, 0);
        glCompressedTexImage3D(targets[t], 0, GL_COMPRESSED_RGBA_S3TC_DXT1_EXT, w, h, layers, 0, total, src);
        GLenum err = glGetError();
        glGetCompressedTexImage(targets[t], 0, dst);
        int bad = 0, first = -1;
        for (int i = 0; i < total; i++) if (src[i] != dst[i]) { if (first < 0) first = i; bad++; }
        printf("%s: upload err=0x%x, %d of %d bytes differ%s", targets[t] == GL_TEXTURE_3D ? "3D" : "2D_ARRAY", err, bad, total, bad ? "" : "\n");
        if (bad) printf(" (first at layer %d offset %d: sent %02x got %02x)\n", first / lsz, first % lsz, src[first], dst[first]);
        /* Test a single-layer update and a multi-layer transfer: vrend must
         * pass all layers' bytes to glCompressedTexSubImage3D. */
        for (int i = 0; i < lsz; i++) src[2 * lsz + i] ^= 0x5a;
        glCompressedTexSubImage3D(targets[t], 0, 0, 0, 2, w, h, 1, GL_COMPRESSED_RGBA_S3TC_DXT1_EXT, lsz, src + 2 * lsz);
        glGetCompressedTexImage(targets[t], 0, dst);
        bad = 0; for (int i = 0; i < total; i++) if (src[i] != dst[i]) bad++;
        printf("%s after layer-2 sub-upload: %d bytes differ\n", targets[t] == GL_TEXTURE_3D ? "3D" : "2D_ARRAY", bad);
        bad_total += bad;
        if (layers > 3) {
            const int z = 1, depth = layers - z;
            for (int i = z * lsz; i < total; i++) src[i] ^= 0xa5;
            glCompressedTexSubImage3D(targets[t], 0, 0, 0, z, w, h, depth,
                                      GL_COMPRESSED_RGBA_S3TC_DXT1_EXT, depth * lsz, src + z * lsz);
            err = glGetError();
            glGetCompressedTexImage(targets[t], 0, dst);
            bad = 0; first = -1;
            for (int i = 0; i < total; i++) if (src[i] != dst[i]) { if (first < 0) first = i; bad++; }
            printf("%s after %d-layer sub-upload: err=0x%x, %d bytes differ%s",
                   targets[t] == GL_TEXTURE_3D ? "3D" : "2D_ARRAY", depth, err, bad, bad ? "" : "\n");
            if (bad) printf(" (first at layer %d offset %d: sent %02x got %02x)\n",
                            first / lsz, first % lsz, src[first], dst[first]);
            bad_total += bad + (err != GL_NO_ERROR);
        }
    }
    return bad_total != 0;
}
