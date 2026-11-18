// SPDX-License-Identifier: BSD-3-Clause
// gz_es_selftest.c - self-test for the gz_es.so EGL/FBO capture shim.
//
// Creates the shim's desktop-GL context, binds "framebuffer 0" through the
// wrapper handed out by SDL_GL_GetProcAddress, clears the shim FBO red and
// checks the frame published to /dev/shm (gzframe_hdr ABI).  Prints the
// wrapper-reported binding, the real binding, and the nonblack count;
// exit 0 means the wrapper mapped 0 -> shim FBO and the readback had
// pixels.
//
// This validates the SHIM only.  On the emulated vGPU the clear itself can
// still be dropped by the GR/raster replay (nonblack=0); that is a host
// emulation gate, not a shim failure, and the printed real binding plus
// the published header make the distinction explicit.
//
// build: gcc -O2 -o gz_es_selftest gz_es_selftest.c -ldl -lEGL -lGLESv2
// run:   ./gz_es_selftest [/tmp/gz_es.so]
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <fcntl.h>
#include <unistd.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/stat.h>

typedef unsigned int GLenum;
typedef unsigned int GLuint;
typedef int GLint;
#define GL_FRAMEBUFFER 0x8D40
#define GL_FRAMEBUFFER_BINDING 0x8CA6
#define GL_COLOR_BUFFER_BIT 0x00004000

struct gzframe_hdr {
	unsigned int magic;
	unsigned int w;
	unsigned int h;
	unsigned int seq;
	unsigned int nonblack;
	unsigned int pad[3];
};

static double now_s(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

static double wall_s(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_REALTIME, &ts);
	return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

/*
 * Guest physical pages backing a mapping: the host can read them from the
 * guest-RAM file to prove what the driver's CPU read actually sees.
 */
static void print_pfns(const char *tag, void *addr, size_t len)
{
	unsigned long long ents[4] = {0};
	off_t off = ((off_t)(unsigned long)addr / 4096) * 8;
	int fd, i, n = 0;
	size_t pages = (len + 4095) / 4096;

	fd = open("/proc/self/pagemap", O_RDONLY);
	if (fd < 0)
		return;
	if (pread(fd, ents, sizeof(ents[0]) * (pages > 4 ? 4 : pages),
		  off) <= 0) {
		close(fd);
		return;
	}
	close(fd);
	fprintf(stderr, "T %s pfns", tag);
	for (i = 0; i < 4 && (size_t)i < pages; i++) {
		unsigned long long e = ents[i];

		fprintf(stderr, " %llx",
			(e & (1ULL << 63)) ? (e & ((1ULL << 55) - 1)) : 0ULL);
		n++;
	}
	fprintf(stderr, " (%d pages%s)\n", n,
		(n && !(ents[0] & (1ULL << 63))) ? ", not present" : "");
}

static unsigned int count_frame(struct gzframe_hdr *hdr, const char *tag,
				double t0)
{
	unsigned char *px = (unsigned char *)(hdr + 1);
	unsigned int i, nb = 0, nb1 = 0, nb2 = 0;

	for (i = 0; i < hdr->w * hdr->h; i++)
		if (px[i * 4] || px[i * 4 + 1] || px[i * 4 + 2])
			nb++;
	fprintf(stderr,
		"T %s t=%.3f wall=%.3f hdr magic=0x%x %ux%u seq=%u "
		"nonblack=%u (counted %u) px0=(%u,%u,%u)\n", tag, now_s() - t0,
		wall_s(), hdr->magic, hdr->w, hdr->h, hdr->seq, hdr->nonblack,
		nb, px[0], px[1], px[2]);
	print_pfns(tag, hdr, 32 + (size_t)hdr->w * hdr->h * 4);
	return nb;
}

int main(int argc, char **argv)
{
	const char *so = argc > 1 ? argv[1] : "/tmp/gz_es.so";
	void *h;
	void *glso;
	void *(*create)(void *);
	void (*swap)(void *);
	void *(*getproc)(const char *);
	void (*wbind)(GLenum, GLuint);
	void (*wgetiv)(GLenum, GLint *);
	void (*realgetiv)(GLenum, GLint *);
	void (*clearcolor)(float, float, float, float);
	void (*clear)(GLenum);
	void (*finish)(void);
	void *c;
	GLint reported = -1, actual = -1;
	unsigned int i, nb = 0, nb1 = 0, nb2 = 0;
	struct gzframe_hdr *hdr;
	double t0;
	unsigned char *px;
	int fd, ok;
	size_t len = 32 + 640 * 480 * 4;
	void *p;

	/* Make the GL/EGL entry points visible to dlsym(RTLD_DEFAULT). */
	glso = dlopen("libGLESv2.so.2", RTLD_NOW | RTLD_GLOBAL);
	if (!glso)
		glso = dlopen("libGL.so.1", RTLD_NOW | RTLD_GLOBAL);
	dlopen("libEGL.so.1", RTLD_NOW | RTLD_GLOBAL);
	(void)glso;
	h = dlopen(so, RTLD_NOW | RTLD_LOCAL);
	if (!h) {
		fprintf(stderr, "dlopen %s: %s\n", so, dlerror());
		return 1;
	}
	create = dlsym(h, "SDL_GL_CreateContext");
	swap = dlsym(h, "SDL_GL_SwapWindow");
	getproc = dlsym(h, "SDL_GL_GetProcAddress");
	if (!create || !swap || !getproc) {
		fprintf(stderr, "missing shim symbols\n");
		return 1;
	}
	c = create(NULL);
	if (!c) {
		fprintf(stderr, "FAIL create\n");
		return 1;
	}
	wbind = (void (*)(GLenum, GLuint))getproc("glBindFramebuffer");
	wgetiv = (void (*)(GLenum, GLint *))getproc("glGetIntegerv");
	realgetiv = (void (*)(GLenum, GLint *))dlsym(RTLD_DEFAULT,
						     "glGetIntegerv");
	clearcolor = dlsym(RTLD_DEFAULT, "glClearColor");
	clear = dlsym(RTLD_DEFAULT, "glClear");
	finish = dlsym(RTLD_DEFAULT, "glFinish");
	if (!wbind || !wgetiv || !realgetiv || !clearcolor || !clear ||
	    !finish) {
		fprintf(stderr, "missing gl symbols\n");
		return 1;
	}
	wbind(GL_FRAMEBUFFER, 0);
	wgetiv(GL_FRAMEBUFFER_BINDING, &reported);
	realgetiv(GL_FRAMEBUFFER_BINDING, &actual);
	fprintf(stderr, "MARK binding wrapper=%d real=%d\n", reported, actual);

	fd = open("/dev/shm/gzframes.bin", O_RDONLY);
	if (fd < 0) {
		fprintf(stderr, "FAIL open frame shm\n");
		return 1;
	}
	p = mmap(NULL, len, PROT_READ, MAP_SHARED, fd, 0);
	close(fd);
	if (p == MAP_FAILED) {
		fprintf(stderr, "FAIL mmap\n");
		return 1;
	}
	hdr = p;
	print_pfns("map", p, len);
	t0 = now_s();
	/*
	 * Two readbacks. The first runs as soon as the app asks (the
	 * historical gate measurement); the second runs after the engine
	 * store and the CE readback copy have had time to land, and proves
	 * the guest's own glReadPixels returns the red surface once the
	 * readback path completes. Both lines are measured; the acceptance
	 * uses the maximum.
	 */
	clearcolor(1.0f, 0.0f, 0.0f, 1.0f);
	clear(GL_COLOR_BUFFER_BIT);
	finish();
	swap(NULL);
	fprintf(stderr, "T frame1 swap returned t=%.3f\n", now_s() - t0);
	nb = count_frame(hdr, "frame1", t0);
	nb1 = nb;

	usleep(3000000);
	clearcolor(1.0f, 0.0f, 0.0f, 1.0f);
	clear(GL_COLOR_BUFFER_BIT);
	finish();
	swap(NULL);
	fprintf(stderr, "T frame2 swap returned t=%.3f\n", now_s() - t0);
	nb = count_frame(hdr, "frame2", t0);
	nb2 = nb;

	px = (unsigned char *)(hdr + 1);
	i = hdr->seq;
	ok = reported == 0 && actual != 0 &&
	     (nb1 > 100000 || nb2 > 100000);
	fprintf(stderr, "RESULT reported=%d actual=%d nb1=%u nb2=%u seq=%u "
		"px0=(%u,%u,%u) ok=%d\n", reported, actual, nb1, nb2, i,
		px[0], px[1], px[2], ok);
	munmap(p, len);
	return ok ? 0 : 1;
}
