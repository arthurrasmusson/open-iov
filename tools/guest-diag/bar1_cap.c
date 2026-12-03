// SPDX-License-Identifier: BSD-3-Clause
// bar1_cap - fast host-side reader for /sys/kernel/debug/vgsp/gsp-phys-bar1.
//
// Reads one full frame per tick with a single pread (the debugfs read path
// stages the requested range in one kmalloc and caps at 16 MiB), writes raw
// frames to a directory (or stdout) and prints a per-second RGB witness.
//
// Usage:
//   bar1_cap -o OUTDIR --off 0x999000 -w 1552 -h 991 --fps 60 --seconds 60 \
//            --tag fbo [--stdout] [--pixfmt bgra|rgba]
//
// The raw files are named <tag>-NNNNNN.<ext>. A manifest.txt records the
// monotonic timestamp and an RGB-only nonzero count for every frame.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <time.h>
#include <sys/stat.h>

static double now_s(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}

static int write_all(int fd, const void *buf, size_t len)
{
	const char *p = buf;
	while (len) {
		ssize_t n = write(fd, p, len);
		if (n < 0) {
			if (errno == EINTR) continue;
			return -1;
		}
		p += n;
		len -= (size_t)n;
	}
	return 0;
}

static int pread_all(int fd, void *buf, size_t len, off_t off)
{
	char *p = buf;
	while (len) {
		ssize_t n = pread(fd, p, len, off);
		if (n < 0) {
			if (errno == EINTR) continue;
			return -1;
		}
		if (!n) return -1;
		p += n;
		len -= (size_t)n;
		off += n;
	}
	return 0;
}

static uint64_t rgb_nonzero(const uint8_t *p, size_t pixels, int bgra)
{
	size_t i;
	uint64_t nz = 0;
	for (i = 0; i < pixels; i++) {
		const uint8_t *q = p + i * 4;
		uint8_t r = bgra ? q[2] : q[0];
		uint8_t g = q[1];
		uint8_t b = bgra ? q[0] : q[2];
		if (r > 8 || g > 8 || b > 8) nz++;
	}
	return nz;
}

int main(int argc, char **argv)
{
	const char *outdir = NULL, *tag = "fbo", *pixfmt = "bgra";
	const char *dev = "/sys/kernel/debug/vgsp/gsp-phys-bar1";
	unsigned long long off = 0x999000;
	int w = 1552, h = 991, fps = 60, stdout_mode = 0, fd, i;
	double seconds = 30.0, t0, next;
	uint8_t *buf;
	FILE *mf = NULL;
	char path[512];
	long frame = 0;
	int bgra = 1;

	for (i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "-o") && i + 1 < argc) outdir = argv[++i];
		else if (!strcmp(argv[i], "--off") && i + 1 < argc) off = strtoull(argv[++i], NULL, 0);
		else if (!strcmp(argv[i], "-w") && i + 1 < argc) w = atoi(argv[++i]);
		else if (!strcmp(argv[i], "-h") && i + 1 < argc) h = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--fps") && i + 1 < argc) fps = atoi(argv[++i]);
		else if (!strcmp(argv[i], "--seconds") && i + 1 < argc) seconds = atof(argv[++i]);
		else if (!strcmp(argv[i], "--tag") && i + 1 < argc) tag = argv[++i];
		else if (!strcmp(argv[i], "--pixfmt") && i + 1 < argc) pixfmt = argv[++i];
		else if (!strcmp(argv[i], "--stdout")) stdout_mode = 1;
		else if (!strcmp(argv[i], "--dev") && i + 1 < argc) dev = argv[++i];
		else { fprintf(stderr, "bar1_cap: unknown arg %s\n", argv[i]); return 2; }
	}
	if (fps <= 0) fps = 60;
	if (!strcmp(pixfmt, "rgba")) bgra = 0;
	if (!stdout_mode && !outdir) { fprintf(stderr, "bar1_cap: need -o or --stdout\n"); return 2; }

	size_t sz = (size_t)w * (size_t)h * 4;
	buf = malloc(sz);
	if (!buf) { fprintf(stderr, "bar1_cap: oom\n"); return 2; }

	fd = open(dev, O_RDONLY);
	if (fd < 0) { perror("bar1_cap: open"); return 3; }

	if (outdir) {
		mkdir(outdir, 0755);
		snprintf(path, sizeof(path), "%s/manifest-%s.txt", outdir, tag);
		mf = fopen(path, "w");
		if (mf) fprintf(mf, "# tag=%s off=0x%llx %dx%d fps=%d pixfmt=%s\n",
				tag, off, w, h, fps, pixfmt);
	}

	t0 = now_s();
	next = t0;
	while (seconds <= 0 || now_s() - t0 < seconds) {
		double t = now_s();
		uint64_t nz;

		if (t < next) {
			double d = next - t;
			struct timespec ts;
			ts.tv_sec = (time_t)d;
			ts.tv_nsec = (long)((d - ts.tv_sec) * 1e9);
			nanosleep(&ts, NULL);
		}
		t = now_s();
		next += 1.0 / fps;
		if (next < t) next = t + 1.0 / fps; /* fell behind: resync */

		if (pread_all(fd, buf, sz, (off_t)off)) {
			fprintf(stderr, "bar1_cap: pread failed: %s\n", strerror(errno));
			break;
		}
		nz = rgb_nonzero(buf, (size_t)w * h, bgra);

		if (stdout_mode) {
			if (write_all(1, buf, sz)) break;
		} else {
			int of;
			snprintf(path, sizeof(path), "%s/%s-%06ld.%s", outdir, tag,
				 frame, bgra ? "bgra" : "rgba");
			of = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
			if (of < 0) { perror("bar1_cap: frame open"); break; }
			if (write_all(of, buf, sz)) { close(of); perror("bar1_cap: frame write"); break; }
			close(of);
			if (mf) {
				fprintf(mf, "%ld %.6f %llu\n", frame, t - t0,
					(unsigned long long)nz);
				if (!(frame % fps)) fflush(mf);
			}
		}
		if (!(frame % fps))
			fprintf(stderr, "bar1_cap: frame=%ld t=%.1fs rgb_nonzero=%llu/%zu\n",
				frame, t - t0, (unsigned long long)nz, (size_t)w * h);
		frame++;
	}
	if (mf) { fprintf(mf, "# frames=%ld\n", frame); fclose(mf); }
	close(fd);
	free(buf);
	fprintf(stderr, "bar1_cap: done frames=%ld\n", frame);
	return 0;
}
