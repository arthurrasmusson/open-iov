/* nvrm_clslog.c - LD_PRELOAD observer/injector for the NVIDIA RM class list.
 *
 * Wraps ioctl(2); after a successful NV_ESC_RM_CONTROL whose NVOS54 cmd is
 * NV0080_CTRL_CMD_GPU_GET_CLASSLIST_V2 (0x800292), copies the reply buffer
 * (num + class IDs) to /tmp/clslog.txt.  With CLSLOG_INJECT set it replaces
 * the first NVA082 entry with NVA083 in the caller's reply buffer, which is
 * the same one-record class-list patch the host-side injector performs in
 * guest RAM (the DDX then scans NVA083 instead of the physical display
 * class).  Read-only unless injection is explicitly requested; never touches
 * a driver file.
 */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <fcntl.h>
#include <sys/types.h>
#include <errno.h>

#define CLS_GET_CLASSLIST_V2 0x800292u
#define CLS_NV04_DISPLAY     0x00000073u
#define CLS_NVA082           0x0000a082u
#define CLS_NVA083           0x0000a083u

typedef int (*ioctl_fn)(int, unsigned long, ...);

static void logline(const char *buf)
{
    int f = open("/tmp/clslog.txt", O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (f >= 0) {
        ssize_t n = write(f, buf, strlen(buf));
        (void)n;
        close(f);
    }
}

int ioctl(int fd, unsigned long req, ...)
{
    static ioctl_fn real;
    va_list ap;
    void *arg = NULL;
    int r;

    va_start(ap, req);
    arg = va_arg(ap, void *);
    va_end(ap);
    if (!real)
        real = (ioctl_fn)dlsym(RTLD_NEXT, "ioctl");
    r = real(fd, req, arg);

    if ((req & 0xffUL) == 0x2bUL && arg) {
        uint8_t *p = (uint8_t *)arg;
        uint32_t hClass = 0;
        char b2[160];
        memcpy(&hClass, p + 0x0c, 4);
        if (hClass == 0xa083u || (hClass >= 0xa080u && hClass <= 0xa08fu)) {
            snprintf(b2, sizeof(b2),
                     "ALLOCLOG pid=%d hClass=0x%x rc=%d errno=%d\n",
                     (int)getpid(), hClass, r, errno);
            logline(b2);
        }
    }
    if ((req & 0xffUL) == 0x2aUL && arg) {
        uint8_t *p = (uint8_t *)arg;
        uint32_t c = 0;
        uint64_t pp = 0;
        uint32_t ps = 0;
        char b3[256];
        int o3;
        memcpy(&c, p + 8, 4);
        memcpy(&pp, p + 0x10, 8);
        memcpy(&ps, p + 0x18, 4);
        if ((c >> 16) == 0xa083u || (c >> 16) == 0xa080u ||
            c == 0x800289u || c == 0x20810103u || c == 0x20801701u ||
            c == 0x20810105u || c == 0x20810108u || c == 0x20810109u) {
            uint32_t before = 0;
            if (pp && ps >= 4)
                memcpy(&before, (void *)(uintptr_t)pp, 4);
            o3 = snprintf(b3, sizeof(b3),
                          "CTRLLOG pid=%d cmd=0x%x ps=%u rc=%d errno=%d before=%x:",
                          (int)getpid(), c, ps, r, errno, before);
            for (int i = 0; i < 8 && pp && (u_int32_t)(4 * i + 4) <= ps; i++) {
                uint32_t v = 0;
                memcpy(&v, (void *)(uintptr_t)(pp + 4 * i), 4);
                o3 += snprintf(b3 + o3, sizeof(b3) - o3, " %x", v);
            }
            snprintf(b3 + o3, sizeof(b3) - o3, "\n");
            logline(b3);
            if (r >= 0 && pp && c == 0x20810108u && ps > 0x87) {
                uint8_t isv = 0;
                uint32_t nfeat = 0;
                memcpy(&isv, (void *)(uintptr_t)pp, 1);
                memcpy(&nfeat, (void *)(uintptr_t)(pp + 0x84), 4);
                snprintf(b3, sizeof(b3),
                         "CTRLLOG-20810108 isVgpu=%u nfeat=%u ps=%u\n",
                         isv, nfeat, ps);
                logline(b3);
                if (!isv && getenv("CLSLOG_VGPU")) {
                    uint8_t one = 1;
                    memcpy((void *)(uintptr_t)pp, &one, 1);
                    logline("CTRLLOG-REWRITE 0x20810108 isVgpu -> 1\n");
                }
            }
            if (r >= 0 && pp) {
                if (c == 0x800289u && ps >= 4 && getenv("CLSLOG_VGX")) {
                    uint32_t vgx = 2;
                    memcpy((void *)(uintptr_t)pp, &vgx, 4);
                    logline("CTRLLOG-REWRITE 0x800289 -> 2\n");
                } else if (c == 0x20810103u && ps >= 1 &&
                           getenv("CLSLOG_VDS")) {
                    uint8_t one = 1;
                    memcpy((void *)(uintptr_t)pp, &one, 1);
                    logline("CTRLLOG-REWRITE 0x20810103 -> 1\n");
                }
            }
        }
    }
    if ((req & 0xffffUL) == 0x462aUL && arg && r >= 0) {
        uint8_t *p = (uint8_t *)arg;
        uint32_t cmd = 0, psize = 0;
        uint64_t params = 0;
        memcpy(&cmd, p + 8, 4);
        memcpy(&params, p + 0x10, 8);
        memcpy(&psize, p + 0x18, 4);
        if (cmd == CLS_GET_CLASSLIST_V2 && params) {
            uint32_t num = 0, i, idx82 = UINT32_MAX, has83 = 0, has73 = 0;
            uint32_t *classes;
            char buf[1200];
            int off;

            memcpy(&num, (void *)(uintptr_t)params, 4);
            if (num > 256)
                num = 256;
            classes = (uint32_t *)(uintptr_t)(params + 4);
            for (i = 0; i < num; i++) {
                if (classes[i] == CLS_NVA083)
                    has83 = 1;
                else if (classes[i] == CLS_NVA082 && idx82 == UINT32_MAX)
                    idx82 = i;
                if (classes[i] == CLS_NV04_DISPLAY)
                    has73 = 1;
            }
            off = snprintf(buf, sizeof(buf),
                           "CLSLOG pid=%d psize=%u num=%u has73=%u hasA083=%u idxA082=%d:",
                           (int)getpid(), psize, num, has73, has83,
                           idx82 == UINT32_MAX ? -1 : (int)idx82);
            for (i = 0; i < num && i < 80; i++)
                off += snprintf(buf + off, sizeof(buf) - off, " %x", classes[i]);
            snprintf(buf + off, sizeof(buf) - off, "\n");
            logline(buf);

            if (!has83 && idx82 != UINT32_MAX && getenv("CLSLOG_INJECT")) {
                classes[idx82] = CLS_NVA083;
                snprintf(buf, sizeof(buf),
                         "CLSLOG-INJECT pid=%d idx=%u 0x%x -> 0x%x\n",
                         (int)getpid(), idx82, CLS_NVA082, CLS_NVA083);
                logline(buf);
            }
            if (getenv("CLSLOG_GATE") && has73) {
                for (i = 0; i < num; i++) {
                    if (classes[i] == CLS_NV04_DISPLAY) {
                        classes[i] = CLS_NVA083;
                        snprintf(buf, sizeof(buf),
                                 "CLSLOG-GATE pid=%d idx=%u 0x73 -> 0xa083\n",
                                 (int)getpid(), i);
                        logline(buf);
                        break;
                    }
                }
            }
        }
    }
    return r;
}
