/* glburn - keep-alive GLX client for the vGPU video campaign.
 * Holds a direct GLX context and swaps a spinning colour for N seconds so
 * the X/GLX provider is not torn down while the next client starts.
 * Link: -lGL -lX11
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <X11/Xlib.h>
#include <GL/gl.h>
#include <GL/glx.h>

static double now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

int main(int argc, char **argv)
{
    int secs = argc > 1 ? atoi(argv[1]) : 60;
    Display *dpy = XOpenDisplay(NULL);
    if (!dpy) { printf("BURN rc=no-display\n"); return 1; }
    int screen = DefaultScreen(dpy);
    Window root = RootWindow(dpy, screen);
    XSetWindowAttributes swa;
    swa.colormap = DefaultColormap(dpy, screen);
    swa.event_mask = ExposureMask | StructureNotifyMask;
    Window win = XCreateWindow(dpy, root, 0, 0, 64, 64, 0,
                               DefaultDepth(dpy, screen), InputOutput,
                               DefaultVisual(dpy, screen),
                               CWColormap | CWEventMask, &swa);
    XMapWindow(dpy, win);
    XSync(dpy, False);
    int attribs[] = { GLX_RGBA, GLX_DOUBLEBUFFER, None };
    XVisualInfo *vi = glXChooseVisual(dpy, screen, attribs);
    GLXContext ctx = vi ? glXCreateContext(dpy, vi, NULL, True) : NULL;
    if (!ctx || !glXMakeCurrent(dpy, win, ctx)) {
        printf("BURN rc=no-context\n");
        return 1;
    }
    printf("BURN start renderer=%s\n",
           (const char *)glGetString(GL_RENDERER));
    fflush(stdout);
    double t0 = now();
    long frames = 0;
    while (now() - t0 < secs) {
        float p = (float)((now() - t0) * 2.0);
        glClearColor(0.5f + 0.5f * (p - (int)p), 0.2f, 0.8f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        glXSwapBuffers(dpy, win);
        frames++;
        XEvent ev;
        while (XPending(dpy)) XNextEvent(dpy, &ev);
        usleep(16000);
    }
    printf("BURN frames=%ld secs=%d\n", frames, secs);
    fflush(stdout);
    glXMakeCurrent(dpy, None, NULL);
    glXDestroyContext(dpy, ctx);
    XDestroyWindow(dpy, win);
    XCloseDisplay(dpy);
    return 0;
}
