#define _GNU_SOURCE
#include <stdarg.h>
#include <dlfcn.h>
#include <unistd.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>

static int (*real_ioctl)(int, unsigned long, ...) = NULL;

static void marker(const char *s) {
    int fd = open("/dev/ttyS0", O_WRONLY | O_NOCTTY);
    if (fd >= 0) { write(fd, s, strlen(s)); close(fd); }
    fd = open("/tmp/a083_pause", O_CREAT | O_WRONLY, 0644);
    if (fd >= 0) close(fd);
}

int ioctl(int fd, unsigned long req, ...) {
    va_list ap;
    void *arg;
    va_start(ap, req);
    arg = va_arg(ap, void *);
    va_end(ap);
    if (!real_ioctl) real_ioctl = dlsym(RTLD_NEXT, "ioctl");
    if (req == 0x2A && arg) {
        unsigned int *p = (unsigned int *)arg;
        if (p[2] == 0x800292) {
            marker("A083-PAUSE\n");
            for (int i = 0; i < 1200; i++) {
                if (access("/tmp/a083_resume", F_OK) == 0) break;
                usleep(100000);
            }
            marker("A083-RESUME\n");
        }
    }
    return real_ioctl(fd, req, arg);
}
