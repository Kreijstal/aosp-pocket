// SPDX-License-Identifier: GPL-3.0-only
// Exercise Mesa's Android window path and Pocket gralloc without a running
// SurfaceFlinger. Alternate buffers and inspect the submitted rows as HWC does.
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <dlfcn.h>
#include <errno.h>
#include <hardware/gralloc.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <system/window.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "POCKET_WINDOW_FAIL %s line=%d egl=%x gl=%x\n", \
    #x, __LINE__, eglGetError(), glGetError()); return 1; } } while (0)

enum { WIDTH = 259, HEIGHT = 137, FRAMES = 8 };
static const gralloc_module_t *gralloc;
static ANativeWindowBuffer buffers[2];
static int submitted, acquired, failed, fences;

static void ref(android_native_base_t *base) { (void)base; }

static int query(const ANativeWindow *window, int what, int *out) {
    (void)window;
    switch (what) {
    case NATIVE_WINDOW_WIDTH:
    case NATIVE_WINDOW_DEFAULT_WIDTH: *out = WIDTH; break;
    case NATIVE_WINDOW_HEIGHT:
    case NATIVE_WINDOW_DEFAULT_HEIGHT: *out = HEIGHT; break;
    case NATIVE_WINDOW_FORMAT: *out = buffers[0].format; break;
    case NATIVE_WINDOW_MIN_UNDEQUEUED_BUFFERS: *out = 1; break;
    default: return -EINVAL;
    }
    return 0;
}

static int perform(ANativeWindow *window, int op, ...) {
    (void)window;
    return op == NATIVE_WINDOW_SET_USAGE64 || op == NATIVE_WINDOW_SET_USAGE ? 0 : -EINVAL;
}

static int dequeue(ANativeWindow *window, ANativeWindowBuffer **out, int *fence) {
    (void)window;
    if (acquired) return -EBUSY;
    *out = &buffers[submitted % 2];
    *fence = -1;
    acquired = 1;
    return 0;
}

static int cancel(ANativeWindow *window, ANativeWindowBuffer *buffer, int fence) {
    (void)window;
    (void)buffer;
    if (fence >= 0) close(fence);
    acquired = 0;
    return 0;
}

static int enqueue(ANativeWindow *window, ANativeWindowBuffer *buffer, int fence) {
    (void)window;
    if (fence >= 0) {
        struct pollfd p = {fence, POLLIN, 0};
        int ready;
        do { ready = poll(&p, 1, 2000); } while (ready < 0 && errno == EINTR);
        close(fence);
        if (ready != 1 || p.revents != POLLIN) failed = 1;
        fences++;
    }
    if (!acquired || buffer != &buffers[submitted % 2]) failed = 1;
    acquired = 0;
    void *pixels = NULL;
    if (failed || gralloc->lock(gralloc, buffer->handle, GRALLOC_USAGE_SW_READ_OFTEN,
                               0, 0, WIDTH, HEIGHT, &pixels) || !pixels) {
        failed = 1;
        return -EIO;
    }
    // GLES origin is bottom left. The buffer must be top down, including the
    // last short row. Vary the color on reuse to catch stale frames.
    for (int y = 0; y < HEIGHT && !failed; ++y) {
        const unsigned char *row = (unsigned char *)pixels + y * buffer->stride * 4;
        for (int x = 0; x < WIDTH; ++x) {
            const unsigned char *p = row + x * 4;
            int green = y == HEIGHT - 1 && x < 17;
            if (p[0] != (green ? 0 : 32 + submitted) || p[1] != (green ? 255 : 0) ||
                p[2] != 0 || (buffer->format == HAL_PIXEL_FORMAT_RGBA_8888 && p[3] != 255)) {
                fprintf(stderr, "frame=%d x=%d y=%d rgba=%u,%u,%u,%u\n",
                        submitted, x, y, p[0], p[1], p[2], p[3]);
                failed = 1;
                break;
            }
        }
    }
    if (gralloc->unlock(gralloc, buffer->handle)) failed = 1;
    submitted++;
    return failed ? -EIO : 0;
}

static int test_window(int format) {
    submitted = acquired = failed = fences = 0;
    alloc_device_t *allocator = NULL;
    CHECK(gralloc && gralloc_open(&gralloc->common, &allocator) == 0);
    for (int i = 0; i < 2; ++i) {
        ANativeWindowBuffer *b = &buffers[i];
        b->common.magic = ANDROID_NATIVE_BUFFER_MAGIC;
        b->common.version = sizeof(*b);
        b->common.incRef = b->common.decRef = ref;
        b->width = WIDTH;
        b->height = HEIGHT;
        b->format = format;
        b->layerCount = 1;
        b->usage = GRALLOC_USAGE_HW_RENDER | GRALLOC_USAGE_HW_TEXTURE | GRALLOC_USAGE_SW_READ_OFTEN;
        int result = allocator->alloc(allocator, WIDTH, HEIGHT, format, b->usage, &b->handle, &b->stride);
        printf("buffer=%d alloc=%d stride=%d\n", i, result, b->stride);
        CHECK(!result && b->stride >= WIDTH && !(b->stride % 64));
    }
    ANativeWindow window = {
        .common = {.magic = ANDROID_NATIVE_WINDOW_MAGIC, .version = sizeof(window), .incRef = ref, .decRef = ref},
        .maxSwapInterval = 1, .query = query, .perform = perform,
        .dequeueBuffer = dequeue, .queueBuffer = enqueue, .cancelBuffer = cancel
    };
    EGLDisplay d = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    CHECK(eglInitialize(d, NULL, NULL));
    EGLint cfg[] = { EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
                     EGL_NATIVE_VISUAL_ID, format, EGL_NONE };
    EGLConfig config;
    EGLint count;
    CHECK(eglChooseConfig(d, cfg, &config, 1, &count) && count == 1);
    EGLSurface s = eglCreateWindowSurface(d, config, &window, NULL);
    CHECK(s != EGL_NO_SURFACE);
    EGLint attrs[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
    EGLContext c = eglCreateContext(d, config, EGL_NO_CONTEXT, attrs);
    CHECK(c != EGL_NO_CONTEXT && eglMakeCurrent(d, s, s, c));
    const char *renderer = (const char *)glGetString(GL_RENDERER);
    printf("GL_RENDERER=%s\n", renderer);
    CHECK(renderer && strstr(renderer, "zink") && strstr(renderer, "Turnip"));
    for (int i = 0; i < FRAMES; ++i) {
        glClearColor((32 + i) / 255.0f, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        glEnable(GL_SCISSOR_TEST);
        glScissor(0, 0, 17, 1);
        glClearColor(0, 1, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        glDisable(GL_SCISSOR_TEST);
        CHECK(glGetError() == GL_NO_ERROR && eglSwapBuffers(d, s));
        CHECK(!failed && submitted == i + 1);
    }
    CHECK(eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT));
    CHECK(eglDestroySurface(d, s) && eglDestroyContext(d, c) && eglTerminate(d));
    CHECK(!acquired && fences == FRAMES);
    for (int i = 0; i < 2; ++i) CHECK(!allocator->free(allocator, buffers[i].handle));
    CHECK(!gralloc_close(allocator));
    printf("POCKET_WINDOW_PASS format=%d frames=%d fences=%d\n", format, submitted, fences);
    return 0;
}

int main(int argc, char **argv) {
    setbuf(stdout, NULL);
    void *lib = dlopen(argc > 1 ? argv[1] : "gralloc.turnip.so", RTLD_NOW);
    if (!lib) { fprintf(stderr, "gralloc: %s\n", dlerror()); return 1; }
    gralloc = dlsym(lib, HAL_MODULE_INFO_SYM_AS_STR);
    if (argc > 2 && !strcmp(argv[2], "rgbx")) return test_window(HAL_PIXEL_FORMAT_RGBX_8888);
    if (test_window(HAL_PIXEL_FORMAT_RGBA_8888)) return 1;
    return test_window(HAL_PIXEL_FORMAT_RGBX_8888);
}
