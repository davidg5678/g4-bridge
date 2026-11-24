/* Toolchain smoke test: libc, pthreads, AltiVec, OpenGL (CGL) on the G4. */
#include <stdio.h>
#include <string.h>
#include <pthread.h>
#include <sys/utsname.h>
#include <altivec.h>
#include <ApplicationServices/ApplicationServices.h>
#include <OpenGL/OpenGL.h>
#include <OpenGL/gl.h>

static void *worker(void *arg) { *(int *)arg = 42; return NULL; }

int main(void) {
    struct utsname u; uname(&u);
    printf("uname: %s %s %s\n", u.sysname, u.release, u.machine);

    int v = 0; pthread_t t;
    pthread_create(&t, NULL, worker, &v); pthread_join(t, NULL);
    printf("pthread: %s\n", v == 42 ? "ok" : "FAIL");

    vector unsigned char a = vec_splat_u8(7), b = vec_splat_u8(5);
    union { vector unsigned char v; unsigned char c[16]; } r;
    r.v = vec_adds(a, b);
    printf("altivec: %s (7+5=%u)\n", r.c[0] == 12 && r.c[15] == 12 ? "ok" : "FAIL", r.c[0]);

    long long x = 1234567890123LL; printf("64-bit div: %lld\n", x / 7);   /* libgcc */
    double d = 2.0; printf("float: %.6f\n", d / 3.0);

    /* Offscreen-capable CGL context on the main display: no window needed. */
    CGLPixelFormatAttribute attrs[] = { kCGLPFAAccelerated, kCGLPFANoRecovery,
        kCGLPFADisplayMask, (CGLPixelFormatAttribute)CGDisplayIDToOpenGLDisplayMask(CGMainDisplayID()),
        (CGLPixelFormatAttribute)0 };
    CGLPixelFormatObj pf; GLint npf = 0; CGLContextObj ctx;
    if (CGLChoosePixelFormat(attrs, &pf, &npf) || !pf) { printf("cgl: no pixel format\n"); return 1; }
    if (CGLCreateContext(pf, NULL, &ctx)) { printf("cgl: no context\n"); return 1; }
    CGLSetCurrentContext(ctx);
    printf("GL_RENDERER: %s\nGL_VERSION: %s\n", glGetString(GL_RENDERER), glGetString(GL_VERSION));
    const char *ext = (const char *)glGetString(GL_EXTENSIONS);
    const char *want[] = { "GL_APPLE_client_storage", "GL_APPLE_texture_range",
        "GL_APPLE_ycbcr_422", "GL_EXT_texture_rectangle", "GL_ARB_texture_rectangle",
        "GL_APPLE_pixel_buffer", "GL_ARB_pixel_buffer_object", "GL_ARB_vertex_buffer_object",
        "GL_NV_register_combiners", "GL_ARB_texture_env_combine", NULL };
    for (int i = 0; want[i]; i++)
        printf("  %-30s %s\n", want[i], ext && strstr(ext, want[i]) ? "yes" : "no");
    GLint maxtex = 0, maxrect = 0;
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &maxtex);
    glGetIntegerv(0x84F8 /* GL_MAX_RECTANGLE_TEXTURE_SIZE_EXT */, &maxrect);
    printf("max texture: %d  max rect texture: %d\n", maxtex, maxrect);
    CGLSetCurrentContext(NULL); CGLDestroyContext(ctx); CGLDestroyPixelFormat(pf);
    return 0;
}
