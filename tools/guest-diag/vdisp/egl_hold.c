#define _GNU_SOURCE
#include <unistd.h>
__attribute__((visibility("default"))) void eglTerminate(void *dpy) {
    (void)dpy;
    for (;;) sleep(3600);
}
