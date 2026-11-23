/* glTexImage3D with a compressed internal format and uncompressed data, then glGetTexImage (RGBA8) into a PBO / client memory:
 * which layers come back non-zero.   cc s3tcpbo.c -o s3tcpbo -lEGL -lGL -ldl */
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
    GLenum ifmt = argc > 1 && !strcmp(argv[1], "plain") ? GL_RGBA8 : GL_COMPRESSED_RGBA_S3TC_DXT5_EXT;
    const int L = 7, W = 32, H = 32;
    PFNEGLGETPLATFORMDISPLAYEXTPROC gd = (PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress("eglGetPlatformDisplayEXT");
    EGLDisplay dpy = gd(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL); EGLint a, b; eglInitialize(dpy, &a, &b); eglBindAPI(EGL_OPENGL_API);
    EGLint ca[] = { EGL_SURFACE_TYPE, 0, EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT, EGL_NONE }; EGLConfig cfg; EGLint nc = 0; eglChooseConfig(dpy, ca, &cfg, 1, &nc);
    EGLint xa[] = { EGL_CONTEXT_MAJOR_VERSION, 4, EGL_CONTEXT_MINOR_VERSION, 3, EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_COMPATIBILITY_PROFILE_BIT, EGL_NONE };
    EGLContext ctx = eglCreateContext(dpy, nc ? cfg : EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, xa);
    eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx);
    unsigned char *src = malloc(W * H * 4 * L), *dst = malloc(W * H * 4 * L);
    for (int z = 0; z < L; z++) for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) { unsigned char *p = src + ((z * H + y) * W + x) * 4; p[0] = x * 8; p[1] = y * 8; p[2] = 30 * (z + 1); p[3] = 255; }
    GLuint tex; glGenTextures(1, &tex); glBindTexture(GL_TEXTURE_2D_ARRAY, tex);
    glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAX_LEVEL, 0);
    glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, ifmt, W, H, L, 0, GL_RGBA, GL_UNSIGNED_BYTE, src);
    for (int pbo = 0; pbo < 2; pbo++) {
        GLuint buf = 0; memset(dst, 0xee, W * H * 4 * L);
        if (pbo) { glGenBuffers(1, &buf); glBindBuffer(GL_PIXEL_PACK_BUFFER, buf); glBufferData(GL_PIXEL_PACK_BUFFER, W * H * 4 * L, NULL, GL_STREAM_READ); }
        glGetTexImage(GL_TEXTURE_2D_ARRAY, 0, GL_RGBA, GL_UNSIGNED_BYTE, pbo ? NULL : dst);
        if (pbo) { void *m = glMapBuffer(GL_PIXEL_PACK_BUFFER, GL_READ_ONLY); memcpy(dst, m, W * H * 4 * L); glUnmapBuffer(GL_PIXEL_PACK_BUFFER); }
        printf("%s blue of texel (0,0) per layer:", pbo ? "PBO " : "client");
        for (int z = 0; z < L; z++) printf(" %u(%u)", dst[(z * H * W) * 4 + 2], src[(z * H * W) * 4 + 2]);
        printf("\n");
    }
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    const char *vs = "#version 130\nvoid main(){vec2 p=vec2((gl_VertexID&1)*2-1,(gl_VertexID>>1)*2-1);gl_Position=vec4(p,0,1);}";
    const char *fs = "#version 130\nuniform sampler2DArray t;uniform float l;out vec4 c;void main(){c=texture(t,vec3(0.02,0.02,l));}";
    GLuint vsh = glCreateShader(GL_VERTEX_SHADER), fsh = glCreateShader(GL_FRAGMENT_SHADER), prog = glCreateProgram();
    glShaderSource(vsh, 1, &vs, 0); glCompileShader(vsh); glShaderSource(fsh, 1, &fs, 0); glCompileShader(fsh);
    glAttachShader(prog, vsh); glAttachShader(prog, fsh); glLinkProgram(prog); glUseProgram(prog);
    GLuint fbt, fbo, vao; glGenTextures(1, &fbt); glBindTexture(GL_TEXTURE_2D, fbt); glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 4, 4, 0, GL_RGBA, GL_UNSIGNED_BYTE, 0);
    glGenFramebuffers(1, &fbo); glBindFramebuffer(GL_FRAMEBUFFER, fbo); glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, fbt, 0);
    glGenVertexArrays(1, &vao); glBindVertexArray(vao); glViewport(0, 0, 4, 4);
    glBindTexture(GL_TEXTURE_2D_ARRAY, tex); glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_NEAREST); glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    printf("shader sample blue per layer:");
    for (int z = 0; z < L; z++) { glUniform1f(glGetUniformLocation(prog, "l"), (float)z); glDrawArrays(GL_TRIANGLE_STRIP, 0, 4); unsigned char px[4]; glReadPixels(1, 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px); printf(" %u", px[2]); }
    printf("\n");
    /* draw into each layer of an RGBA8 array through one FBO, re-attaching the layer between draws (what the host blitter does) */
    GLuint dt; glGenTextures(1, &dt); glBindTexture(GL_TEXTURE_2D_ARRAY, dt);
    glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_RGBA8, 4, 4, L, 0, GL_RGBA, GL_UNSIGNED_BYTE, 0);
    glBindTexture(GL_TEXTURE_2D_ARRAY, tex);
    for (int z = 0; z < L; z++) {
        glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, dt, 0, z);
        glUniform1f(glGetUniformLocation(prog, "l"), (float)z); glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }
    unsigned char out[4 * 4 * 4 * 7]; glBindTexture(GL_TEXTURE_2D_ARRAY, dt); glGetTexImage(GL_TEXTURE_2D_ARRAY, 0, GL_RGBA, GL_UNSIGNED_BYTE, out);
    printf("layered draw blue per layer:"); for (int z = 0; z < L; z++) printf(" %u", out[z * 64 + 2]); printf("\n");
    return 0;
}
