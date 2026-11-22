/* globjprobe - GLX object/buffer gate probe for the vGPU video campaign.
 *
 * Creates a window + direct GLX context, prints the renderer, then exercises
 * the exact driver path GZDoom hits at startup: glBufferData(data) (a data
 * upload, not a NULL allocation), glMapBufferRange, an FBO + clear + readback
 * (nonblack witness).  Prints PROBE lines for parsing by the host gate.
 * Link: -lGL -lX11
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <X11/Xlib.h>
#include <GL/gl.h>
#include <GL/glx.h>

static void *gp(const char *n)
{
    void *p = (void *)glXGetProcAddressARB((const GLubyte *)n);
    if (!p) { fprintf(stderr, "no proc %s\n", n); exit(2); }
    return p;
}

int main(int argc, char **argv)
{
    int w = 1280, h = 720;
    Display *dpy = XOpenDisplay(NULL);
    if (!dpy) { printf("PROBE rc=no-display\n"); return 1; }
    int screen = DefaultScreen(dpy);
    Window root = RootWindow(dpy, screen);
    XSetWindowAttributes swa;
    swa.colormap = DefaultColormap(dpy, screen);
    swa.event_mask = ExposureMask | StructureNotifyMask;
    Window win = XCreateWindow(dpy, root, 0, 0, w, h, 0,
                               DefaultDepth(dpy, screen), InputOutput,
                               DefaultVisual(dpy, screen),
                               CWColormap | CWEventMask, &swa);
    XMapWindow(dpy, win);
    XSync(dpy, False);

    int attribs[] = { GLX_RGBA, GLX_DOUBLEBUFFER, GLX_RED_SIZE, 8,
                      GLX_GREEN_SIZE, 8, GLX_BLUE_SIZE, 8, GLX_DEPTH_SIZE, 24,
                      None };
    XVisualInfo *vi = glXChooseVisual(dpy, screen, attribs);
    if (!vi) { printf("PROBE rc=no-visual\n"); return 1; }
    GLXContext ctx = glXCreateContext(dpy, vi, NULL, True);
    if (!ctx) { printf("PROBE rc=no-context\n"); return 1; }
    if (!glXMakeCurrent(dpy, win, ctx)) { printf("PROBE rc=no-current\n"); return 1; }

    const char *ver = (const char *)glGetString(GL_VERSION);
    const char *ren = (const char *)glGetString(GL_RENDERER);
    printf("PROBE GL version=%s\n", ver ? ver : "?");
    printf("PROBE GL renderer=%s\n", ren ? ren : "?");
    fflush(stdout);
    if (ren && (strstr(ren, "llvmpipe") || strstr(ren, "softpipe") ||
                strstr(ren, "Software Rasterizer"))) {
        printf("PROBE rc=software-renderer\n");
        return 1;
    }

    /* Buffer data upload, exactly GZDoom's FFlatVertexBuffer shape: a
     * non-NULL data pointer and a real size (512 bytes). */
    void *(*pGenBuffers)(GLsizei, GLuint *) = gp("glGenBuffers");
    void (*pBindBuffer)(GLenum, GLuint) = gp("glBindBuffer");
    void (*pBufferData)(GLenum, GLsizeiptr, const void *, GLenum) = gp("glBufferData");
    void *(*pMapBufferRange)(GLenum, GLintptr, GLsizeiptr, GLbitfield) =
        gp("glMapBufferRange");
    unsigned char *data = malloc(512);
    memset(data, 0xa5, 512);
    GLuint bo = 0;
    pGenBuffers(1, &bo);
    glGetError();
    pBindBuffer(GL_ARRAY_BUFFER, bo);
    pBufferData(GL_ARRAY_BUFFER, 512, data, GL_STATIC_DRAW);
    GLenum e1 = glGetError();
    printf("PROBE BUFFER_DATA err=0x%x bo=%u\n", e1, bo);
    void *m = pMapBufferRange(GL_ARRAY_BUFFER, 0, 512,
                              GL_MAP_WRITE_BIT | GL_MAP_READ_BIT);
    GLenum e2 = glGetError();
    printf("PROBE MAP_RANGE ptr=%p err=0x%x\n", m, e2);
    if (m) {
        unsigned char *b = (unsigned char *)m;
        printf("PROBE MAP_CONTENT b0=0x%02x b511=0x%02x\n", b[0], b[511]);
        memset(b, 0x5a, 512);
        pMapBufferRange; /* no-op to keep the symbol */
        glBindBuffer(GL_ARRAY_BUFFER, 0);
    }

    /* FBO + texture + clear + readback: the nonblack pixel witness. */
    GLuint tex = 0, fbo = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 320, 240, 0, GL_RGBA,
                 GL_UNSIGNED_BYTE, NULL);
    glGetError();
    glGenFramebuffers(1, &fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0,
                           GL_TEXTURE_2D, tex, 0);
    GLenum st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    printf("PROBE FBO status=0x%x complete=%d\n", st, st == GL_FRAMEBUFFER_COMPLETE);
    glViewport(0, 0, 320, 240);
    glClearColor(1.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glFinish();
    static unsigned char px[320 * 240 * 4];
    memset(px, 0, sizeof(px));
    glReadPixels(0, 0, 320, 240, GL_RGBA, GL_UNSIGNED_BYTE, px);
    GLenum e3 = glGetError();
    long nb = 0;
    for (int i = 0; i < 320 * 240; i++)
        if (px[i * 4] || px[i * 4 + 1] || px[i * 4 + 2]) nb++;
    printf("PROBE WINDOW nonblack=%ld total=%d err=0x%x px0=(%u,%u,%u,%u)\n",
           nb, 320 * 240, e3, px[0], px[1], px[2], px[3]);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);

    /* On-screen clear + swap so the window is not black for a grab. */
    glViewport(0, 0, w, h);
    glClearColor(0.1f, 0.2f, 0.6f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glXSwapBuffers(dpy, win);
    printf("PROBE DONE\n");
    fflush(stdout);
    glXMakeCurrent(dpy, None, NULL);
    glXDestroyContext(dpy, ctx);
    XDestroyWindow(dpy, win);
    XCloseDisplay(dpy);
    return 0;
}
