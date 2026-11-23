/* sdl_cap.c - LD_PRELOAD GL capture shim for the GZDoom-on-X11 video.
 *
 * Interposes glXSwapBuffers: before the real swap, glFinish + glReadPixels
 * the current drawable's back buffer and streams RGBA frames into a FIFO
 * (rawvideo 1280x720 rgba, top-down).  This captures what the NVIDIA GL
 * driver in the guest actually rendered; it does not change the rendering
 * path (GZDoom still runs its OpenGL renderer on the X11 GLX drawable).
 *
 * Env: GZCAP_FIFO (output FIFO/path), GZCAP_W/H (default 1280x720),
 *      GZCAP_MAX (stop after N frames, 0=unlimited), GZCAP_ONCE (debug: log
 *      one line per frame to stderr).
 * Build: cc -shared -fPIC -O2 -o sdl_cap.so sdl_cap.c -lX11 -lGL -ldl
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <fcntl.h>
#include <stdio.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <time.h>
#include <X11/Xlib.h>
#include <GL/glx.h>
#include <GL/gl.h>

typedef void (*swap_fn)(Display *, GLXDrawable);
typedef int64_t (*swap_msc_fn)(Display *, GLXDrawable, int64_t, int64_t, int64_t);
typedef void *(*getproc_fn)(const GLubyte *);
typedef void (*rp_fn)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *);
typedef void (*fin_fn)(void);
typedef void (*gi_fn)(GLenum, GLint *);
typedef void (*ps_fn)(GLenum, GLint);
typedef void (*rb_fn)(GLenum);
typedef void *(*gp_fn)(const GLubyte *);

static swap_fn real_swap;
static swap_msc_fn real_swap_msc;
static getproc_fn real_getprocarb;
static getproc_fn real_getproc;
static rp_fn p_readpixels;
static fin_fn p_finish;
static gi_fn p_getint;
static ps_fn p_pixstore;
static rb_fn p_readbuffer;
static gp_fn p_getproc;

static int out_fd = -1;
static int cap_w = 1280, cap_h = 720;
static long max_frames = 0;
static long frames = 0;
static int once = 0;
static int noswap = 0;
static int inited = 0;
static unsigned char *buf;
static struct timespec t_first;
static int have_t_first;

static void init_once(void)
{
    const char *e;
    if (inited)
        return;
    inited = 1;
    signal(SIGPIPE, SIG_IGN);
    real_swap = (swap_fn)dlsym(RTLD_NEXT, "glXSwapBuffers");
    real_swap_msc = (swap_msc_fn)dlsym(RTLD_NEXT, "glXSwapBuffersMscOML");
    if (!real_getprocarb)
        real_getprocarb = (getproc_fn)dlsym(RTLD_NEXT, "glXGetProcAddressARB");
    p_getproc = (gp_fn)glXGetProcAddressARB((const GLubyte *)"glXGetProcAddressARB");
    p_readpixels = (rp_fn)glXGetProcAddressARB((const GLubyte *)"glReadPixels");
    p_finish = (fin_fn)glXGetProcAddressARB((const GLubyte *)"glFinish");
    p_getint = (gi_fn)glXGetProcAddressARB((const GLubyte *)"glGetIntegerv");
    p_pixstore = (ps_fn)glXGetProcAddressARB((const GLubyte *)"glPixelStorei");
    p_readbuffer = (rb_fn)glXGetProcAddressARB((const GLubyte *)"glReadBuffer");
    e = getenv("GZCAP_W");
    if (e) cap_w = atoi(e);
    e = getenv("GZCAP_H");
    if (e) cap_h = atoi(e);
    e = getenv("GZCAP_MAX");
    if (e) max_frames = atol(e);
    once = getenv("GZCAP_ONCE") != NULL;
    noswap = getenv("GZCAP_NOSWAP") != NULL;
    e = getenv("GZCAP_FIFO");
    if (e) {
        out_fd = open(e, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (out_fd < 0) { perror("sdl_cap: open fifo"); }
    }
    buf = malloc((size_t)cap_w * cap_h * 4);
    if (!buf) { fprintf(stderr, "sdl_cap: no buf\n"); out_fd = -1; }
}

static void capture(void)
{
    GLint vp[4] = {0, 0, 0, 0};
    int w, h, stride, y;
    unsigned char *row;

    if (out_fd < 0 || !p_readpixels || !p_finish)
        return;
    if (max_frames && frames >= max_frames)
        return;
    p_finish();
    p_getint(GL_VIEWPORT, vp);
    w = vp[2];
    h = vp[3];
    if (w <= 0 || h <= 0)
        return;
    if (w > cap_w) w = cap_w;
    if (h > cap_h) h = cap_h;
    p_pixstore(GL_PACK_ALIGNMENT, 1);
    if (p_readbuffer)
        p_readbuffer(GL_BACK);
    memset(buf, 0, (size_t)cap_w * cap_h * 4);
    /* Read into the top-left region of the fixed-size frame; flip rows. */
    {
        unsigned char *tmp = malloc((size_t)w * h * 4);
        if (!tmp) return;
        p_readpixels(vp[0], vp[1], w, h, GL_RGBA, GL_UNSIGNED_BYTE, tmp);
        stride = cap_w * 4;
        for (y = 0; y < h; y++) {
            row = buf + (size_t)(cap_h - 1 - y) * stride;
            memcpy(row, tmp + (size_t)y * w * 4, (size_t)w * 4);
        }
        free(tmp);
    }
    if (write(out_fd, buf, (size_t)cap_w * cap_h * 4) < 0)
        out_fd = -1;
    frames++;
    if (once) {
        struct timespec now;
        long long ms;

        clock_gettime(CLOCK_MONOTONIC, &now);
        if (!have_t_first) {
            t_first = now;
            have_t_first = 1;
        }
        ms = (long long)(now.tv_sec - t_first.tv_sec) * 1000 +
             (now.tv_nsec - t_first.tv_nsec) / 1000000;
        fprintf(stderr, "sdl_cap: frame=%ld viewport=%dx%d t=%lldms\n",
                frames, w, h, ms);
    }
}

__attribute__((constructor)) static void cap_boot(void)
{
    fprintf(stderr, "sdl_cap: preloaded pid=%d\n", (int)getpid());
}

/*
 * GZDoom's SDL2 framebuffer calls SDL_GL_SwapWindow; interpose the SDL API
 * directly because SDL may reach glXSwapBuffers through its own dispatch
 * table rather than the exported libGLX symbol.
 */
typedef void (*sdl_swap_fn)(void *window);

void SDL_GL_SwapWindow(void *window)
{
    static sdl_swap_fn real;

    if (!real)
        real = (sdl_swap_fn)dlsym(RTLD_NEXT, "SDL_GL_SwapWindow");
    init_once();
    capture();
    if (!noswap && real)
        real(window);
}

void glXSwapBuffers(Display *dpy, GLXDrawable drawable)
{
    init_once();
    capture();
    if (!noswap && real_swap)
        real_swap(dpy, drawable);
}

/*
 * SDL2's X11 GL backend obtains glXSwapBuffers through glXGetProcAddress(ARB),
 * i.e. a function pointer, so plain symbol interposition above is bypassed.
 * Interpose the getter too and hand back our wrapper for the swap entry
 * points; everything else forwards to the real libGLX.
 */
static int64_t my_swap_msc(Display *dpy, GLXDrawable drawable,
                           int64_t a, int64_t b, int64_t c)
{
    init_once();
    capture();
    if (noswap)
        return 0;
    if (real_swap_msc)
        return real_swap_msc(dpy, drawable, a, b, c);
    if (real_swap) {
        real_swap(dpy, drawable);
        return 0;
    }
    return -1;
}

static void *cap_getproc(const GLubyte *name)
{
    const char *n = (const char *)name;

    if (n) {
        if (!strcmp(n, "glXSwapBuffers"))
            return (void *)glXSwapBuffers;
        if (!strcmp(n, "glXSwapBuffersMscOML"))
            return (void *)my_swap_msc;
    }
    if (!real_getprocarb)
        real_getprocarb = (getproc_fn)dlsym(RTLD_NEXT, "glXGetProcAddressARB");
    return real_getprocarb ? real_getprocarb(name) : NULL;
}

__GLXextFuncPtr glXGetProcAddressARB(const GLubyte *name)
{
    return (__GLXextFuncPtr)cap_getproc(name);
}

__GLXextFuncPtr glXGetProcAddress(const GLubyte *name)
{
    return (__GLXextFuncPtr)cap_getproc(name);
}
