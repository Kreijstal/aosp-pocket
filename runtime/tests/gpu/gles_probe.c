// GLES-on-GPU probe for the rootless guest: loads Mesa EGL/GLES (Zink on Turnip)
// directly, renders a full-screen-sized pbuffer with many blended quads
// and reports frame time plus a pixel check.
// Build: aarch64-linux-android32-clang -O2 gles_probe.c -ldl -o pocket-gles-probe
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <stdarg.h>
// Interpose liblog (link with -rdynamic) so Mesa's diagnostics reach stderr.
__attribute__((visibility("default"))) int __android_log_vprint(int prio, const char *tag, const char *fmt, va_list ap) {
    fprintf(stderr, "[%d %s] ", prio, tag ? tag : "-"); vfprintf(stderr, fmt, ap); fputc('\n', stderr); return 1;
}
__attribute__((visibility("default"))) int __android_log_print(int prio, const char *tag, const char *fmt, ...) {
    va_list ap; va_start(ap, fmt); int r = __android_log_vprint(prio, tag, fmt, ap); va_end(ap); return r;
}
__attribute__((visibility("default"))) int __android_log_write(int prio, const char *tag, const char *msg) {
    fprintf(stderr, "[%d %s] %s\n", prio, tag ? tag : "-", msg); return 1;
}

static double now_ms(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec * 1e3 + t.tv_nsec / 1e6; }

#define LOAD(lib, name) __typeof__(name) *p_##name = (__typeof__(name) *)dlsym(lib, #name); \
    if (!p_##name) { printf("FAIL missing %s\n", #name); return 1; }

int main(int argc, char **argv) {
    const char *egl_path = argc > 1 ? argv[1] : "libEGL_mesa.so";
    const char *gles_path = argc > 2 ? argv[2] : "libGLESv2_mesa.so";
    int w = argc > 3 ? atoi(argv[3]) : 1080, h = argc > 4 ? atoi(argv[4]) : 2400;
    int frames = argc > 5 ? atoi(argv[5]) : 60;
    if (w <= 0 || h <= 0 || frames <= 0) return 1;
    void *egl = dlopen(egl_path, RTLD_NOW | RTLD_GLOBAL);
    if (!egl) { printf("FAIL dlopen %s: %s\n", egl_path, dlerror()); return 1; }
    void *gl = dlopen(gles_path, RTLD_NOW | RTLD_GLOBAL);
    if (!gl) { printf("FAIL dlopen %s: %s\n", gles_path, dlerror()); return 1; }
    LOAD(egl, eglGetDisplay) LOAD(egl, eglInitialize) LOAD(egl, eglChooseConfig) LOAD(egl, eglCreatePbufferSurface)
    LOAD(egl, eglCreateContext) LOAD(egl, eglMakeCurrent) LOAD(egl, eglQueryString) LOAD(egl, eglGetError)
    LOAD(gl, glGetString) LOAD(gl, glViewport) LOAD(gl, glClearColor) LOAD(gl, glClear) LOAD(gl, glFinish)
    LOAD(gl, glReadPixels) LOAD(gl, glCreateShader) LOAD(gl, glShaderSource) LOAD(gl, glCompileShader)
    LOAD(gl, glCreateProgram) LOAD(gl, glAttachShader) LOAD(gl, glLinkProgram) LOAD(gl, glUseProgram)
    LOAD(gl, glGetAttribLocation) LOAD(gl, glGetUniformLocation) LOAD(gl, glUniform4f) LOAD(gl, glVertexAttribPointer)
    LOAD(gl, glEnableVertexAttribArray) LOAD(gl, glDrawArrays) LOAD(gl, glEnable) LOAD(gl, glBlendFunc)
    LOAD(gl, glGetError) LOAD(gl, glGetShaderiv) LOAD(gl, glGetProgramiv)

    EGLDisplay d = p_eglGetDisplay(EGL_DEFAULT_DISPLAY);
    EGLint maj = 0, min = 0;
    if (!p_eglInitialize(d, &maj, &min)) { printf("FAIL eglInitialize 0x%x\n", p_eglGetError()); return 1; }
    printf("EGL %d.%d vendor=%s\n", maj, min, p_eglQueryString(d, EGL_VENDOR));
    EGLint ca[] = { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                    EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE };
    EGLConfig cfg; EGLint n = 0;
    if (!p_eglChooseConfig(d, ca, &cfg, 1, &n) || !n) { printf("FAIL eglChooseConfig 0x%x\n", p_eglGetError()); return 1; }
    EGLint sa[] = { EGL_WIDTH, w, EGL_HEIGHT, h, EGL_NONE };
    EGLSurface s = p_eglCreatePbufferSurface(d, cfg, sa);
    if (s == EGL_NO_SURFACE) { printf("FAIL pbuffer 0x%x\n", p_eglGetError()); return 1; }
    EGLint xa[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
    EGLContext c = p_eglCreateContext(d, cfg, EGL_NO_CONTEXT, xa);
    if (c == EGL_NO_CONTEXT || !p_eglMakeCurrent(d, s, s, c)) { printf("FAIL context 0x%x\n", p_eglGetError()); return 1; }
    printf("GL_RENDERER=%s\nGL_VERSION=%s\n", p_glGetString(GL_RENDERER), p_glGetString(GL_VERSION));

    const char *renderer = (const char *)p_glGetString(GL_RENDERER);
    if (!renderer || !strstr(renderer, "zink") || !strstr(renderer, "Turnip")) {
        printf("FAIL expected Zink on Turnip\n"); return 1;
    }
    const char *vs = "attribute vec2 p; uniform vec4 r; void main(){ gl_Position = vec4(r.xy + p * r.zw, 0.0, 1.0); }";
    const char *fs = "precision mediump float; uniform vec4 col; void main(){ gl_FragColor = col; }";
    GLuint v = p_glCreateShader(GL_VERTEX_SHADER), f = p_glCreateShader(GL_FRAGMENT_SHADER), prog = p_glCreateProgram();
    p_glShaderSource(v, 1, &vs, NULL); p_glCompileShader(v);
    p_glShaderSource(f, 1, &fs, NULL); p_glCompileShader(f);
    GLint ok = 0; p_glGetShaderiv(v, GL_COMPILE_STATUS, &ok); if (!ok) { printf("FAIL vertex shader\n"); return 1; }
    p_glGetShaderiv(f, GL_COMPILE_STATUS, &ok); if (!ok) { printf("FAIL shader\n"); return 1; }
    p_glAttachShader(prog, v); p_glAttachShader(prog, f); p_glLinkProgram(prog);
    p_glGetProgramiv(prog, GL_LINK_STATUS, &ok); if (!ok) { printf("FAIL link\n"); return 1; }
    p_glUseProgram(prog);
    static const float quad[] = { 0,0, 1,0, 0,1, 1,1 };
    GLint ap = p_glGetAttribLocation(prog, "p"), ur = p_glGetUniformLocation(prog, "r"), uc = p_glGetUniformLocation(prog, "col");
    p_glVertexAttribPointer(ap, 2, GL_FLOAT, GL_FALSE, 0, quad); p_glEnableVertexAttribArray(ap);
    p_glViewport(0, 0, w, h);
    p_glEnable(GL_BLEND); p_glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

    // Each "frame": clear + 40 half-transparent overlapping quads (~10x overdraw, UI-like).
    double t0 = now_ms(), worst = 0;
    for (int fr = 0; fr < frames; fr++) {
        double ft = now_ms();
        p_glClearColor(0.1f, 0.1f, 0.1f, 1.0f); p_glClear(GL_COLOR_BUFFER_BIT);
        for (int i = 0; i < 40; i++) {
            float x = -1.0f + (float)((i * 7 + fr) % 20) / 20.0f;
            p_glUniform4f(ur, x, -1.0f + (i % 10) * 0.1f, 1.0f, 1.0f);
            p_glUniform4f(uc, (i % 3) / 2.0f, ((i + 1) % 3) / 2.0f, ((i + 2) % 3) / 2.0f, 0.5f);
            p_glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        }
        p_glFinish();
        double dt = now_ms() - ft; if (dt > worst) worst = dt;
    }
    double total = now_ms() - t0;
    // Confirm that both the shader and blending work independently of timing.
    p_glClearColor(1, 0, 0, 1); p_glClear(GL_COLOR_BUFFER_BIT);
    p_glUniform4f(ur, -1, -1, 2, 2);
    p_glUniform4f(uc, 0, 1, 0, 0.5f);
    p_glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    unsigned char px[4] = {0};
    p_glReadPixels(w / 2, h / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, px);
    printf("%dx%d: %d frames avg %.2f ms (%.1f fps) worst %.2f ms; pixel=%u,%u,%u,%u\n", w, h, frames,
           total / frames, frames * 1000.0 / total, worst, px[0], px[1], px[2], px[3]);
    if (p_glGetError() != GL_NO_ERROR || abs(px[0] - 128) > 1 || abs(px[1] - 128) > 1 || px[2] != 0) { printf("POCKET_GLES_PROBE_FAIL\n"); return 1; }
    printf("POCKET_GLES_PROBE_PASS\n");
    return 0;
}
