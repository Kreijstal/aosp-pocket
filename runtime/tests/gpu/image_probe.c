// SPDX-License-Identifier: GPL-3.0-only
// Run inside API 32 with the normal platform EGL wrapper and graphics HALs.
// Exercise both directions of native-buffer sharing, as used in composition.
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <android/hardware_buffer.h>
#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "POCKET_IMAGE_FAIL %s line=%d egl=%x gl=%x\n", \
    #x, __LINE__, eglGetError(), glGetError()); return 1; } } while (0)

int main(void) {
    setbuf(stdout, NULL);
    EGLDisplay display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    CHECK(eglInitialize(display, NULL, NULL));
    EGLConfig config;
    EGLint count;
    const EGLint request[] = { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
                               EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_NONE };
    CHECK(eglChooseConfig(display, request, &config, 1, &count) && count == 1);
    const EGLint attrs[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
    EGLContext context = eglCreateContext(display, config, EGL_NO_CONTEXT, attrs);
    const EGLint size[] = { EGL_WIDTH, 8, EGL_HEIGHT, 8, EGL_NONE };
    EGLSurface surface = eglCreatePbufferSurface(display, config, size);
    CHECK(surface && context && eglMakeCurrent(display, surface, surface, context));
    const char *renderer = (const char *)glGetString(GL_RENDERER);
    printf("GL_RENDERER=%s\n", renderer);
    CHECK(renderer && strstr(renderer, "zink") && strstr(renderer, "Turnip"));

    AHardwareBuffer_Desc desc = {
        .width = 259, .height = 137, .layers = 1, .format = AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM,
        .usage = AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN | AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN |
                 AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT | AHARDWAREBUFFER_USAGE_GPU_SAMPLED_IMAGE
    };
    AHardwareBuffer *buffer = NULL;
    CHECK(!AHardwareBuffer_allocate(&desc, &buffer));
    AHardwareBuffer_describe(buffer, &desc);
    CHECK(desc.stride >= desc.width);
    uint32_t *pixels;
    CHECK(!AHardwareBuffer_lock(buffer, AHARDWAREBUFFER_USAGE_CPU_WRITE_OFTEN, -1, NULL, (void **)&pixels));
    for (unsigned y = 0; y < desc.height; ++y)
        for (unsigned x = 0; x < desc.width; ++x)
            pixels[y * desc.stride + x] = 0xff336699;
    CHECK(!AHardwareBuffer_unlock(buffer, NULL));

    PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC getClient =
        (PFNEGLGETNATIVECLIENTBUFFERANDROIDPROC)eglGetProcAddress("eglGetNativeClientBufferANDROID");
    PFNEGLCREATEIMAGEKHRPROC create = (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
    PFNEGLDESTROYIMAGEKHRPROC destroy = (PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC bind =
        (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)eglGetProcAddress("glEGLImageTargetTexture2DOES");
    CHECK(getClient && create && destroy && bind);
    EGLClientBuffer client = getClient(buffer);
    CHECK(client);
    const EGLint preserved[] = { EGL_IMAGE_PRESERVED_KHR, EGL_TRUE, EGL_NONE };
    EGLImageKHR image = create(display, EGL_NO_CONTEXT, EGL_NATIVE_BUFFER_ANDROID, client, preserved);
    CHECK(image != EGL_NO_IMAGE_KHR);
    GLuint texture, framebuffer;
    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_2D, texture);
    bind(GL_TEXTURE_2D, image);
    CHECK(glGetError() == GL_NO_ERROR);
    glGenFramebuffers(1, &framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, texture, 0);
    CHECK(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
    uint32_t pixel = 0;
    glReadPixels(desc.width - 1, desc.height - 1, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, &pixel);
    CHECK(glGetError() == GL_NO_ERROR && pixel == 0xff336699);
    glClearColor(0, 0, 1, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glFinish();
    CHECK(glGetError() == GL_NO_ERROR);
    glDeleteFramebuffers(1, &framebuffer);
    glDeleteTextures(1, &texture);
    CHECK(destroy(display, image));
    CHECK(!AHardwareBuffer_lock(buffer, AHARDWAREBUFFER_USAGE_CPU_READ_OFTEN, -1, NULL, (void **)&pixels));
    for (unsigned y = 0; y < desc.height; ++y)
        for (unsigned x = 0; x < desc.width; ++x)
            CHECK(pixels[y * desc.stride + x] == 0xffff0000);
    CHECK(!AHardwareBuffer_unlock(buffer, NULL));
    AHardwareBuffer_release(buffer);
    CHECK(eglMakeCurrent(display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT));
    CHECK(eglDestroySurface(display, surface) && eglDestroyContext(display, context) && eglTerminate(display));
    printf("POCKET_IMAGE_PASS stride=%u cpu_to_gl=1 gl_to_cpu=1\n", desc.stride);
    return 0;
}
