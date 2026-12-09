// SPDX-License-Identifier: BSD-3-Clause
// Copyright (c) 2026 Open-IOV contributors
//
// mt_cuda_probe.c - Self-contained CUDA Driver API (dlopen libcuda.so.1 + PTX)
// multi-tenant isolation, VRAM zero-scrub, fault-containment, and throughput probe.
//
// Build (guest or host, zero CUDA toolkit needed):
//   gcc -O2 -Wall -Wextra -o mt_cuda_probe mt_cuda_probe.c -ldl
//
// Modes:
//   canary       --tenant-id ID --mb MB --iters N [--sleep-ms MS]
//   scrub-write  --mb MB --magic HEX64
//   scrub-scan   --mb MB --magic HEX64
//   fault-inject [--streams S] [--illegal-addr]
//   bench        --mb MB --iters N

#define _GNU_SOURCE
#include <dlfcn.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

typedef int CUresult;
typedef int CUdevice;
typedef void *CUcontext;
typedef void *CUmodule;
typedef void *CUfunction;
typedef void *CUstream;
typedef void *CUevent;
typedef uint64_t CUdeviceptr;

#define CUDA_SUCCESS 0

static CUresult (*p_cuInit)(unsigned int);
static CUresult (*p_cuDeviceGet)(CUdevice *, int);
static CUresult (*p_cuDeviceGetName)(char *, int, CUdevice);
static CUresult (*p_cuCtxCreate)(CUcontext *, unsigned int, CUdevice);
static CUresult (*p_cuCtxDestroy)(CUcontext);
static CUresult (*p_cuCtxSynchronize)(void);
static CUresult (*p_cuMemAlloc)(CUdeviceptr *, size_t);
static CUresult (*p_cuMemFree)(CUdeviceptr);
static CUresult (*p_cuMemcpyHtoD)(CUdeviceptr, const void *, size_t);
static CUresult (*p_cuMemcpyDtoH)(void *, CUdeviceptr, size_t);
static CUresult (*p_cuMemcpyDtoD)(CUdeviceptr, CUdeviceptr, size_t);
static CUresult (*p_cuModuleLoadData)(CUmodule *, const void *);
static CUresult (*p_cuModuleGetFunction)(CUfunction *, CUmodule, const char *);
static CUresult (*p_cuLaunchKernel)(CUfunction,
	unsigned int, unsigned int, unsigned int,
	unsigned int, unsigned int, unsigned int,
	unsigned int, CUstream, void **, void **);
static CUresult (*p_cuStreamCreate)(CUstream *, unsigned int);
static CUresult (*p_cuStreamDestroy)(CUstream);
static CUresult (*p_cuStreamSynchronize)(CUstream);
static CUresult (*p_cuEventCreate)(CUevent *, unsigned int);
static CUresult (*p_cuEventDestroy)(CUevent);
static CUresult (*p_cuEventRecord)(CUevent, CUstream);
static CUresult (*p_cuEventSynchronize)(CUevent);
static CUresult (*p_cuEventElapsedTime)(float *, CUevent, CUevent);

static double now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
}

static int load_cuda(void)
{
	void *h = dlopen("libcuda.so.1", RTLD_NOW);

	if (!h)
		h = dlopen("libcuda.so", RTLD_NOW);
	if (!h) {
		fprintf(stderr, "FAIL dlopen libcuda.so.1: %s\n", dlerror());
		return -1;
	}
#define LOAD(var, sym) do { \
	var = dlsym(h, sym); \
	if (!var) { fprintf(stderr, "FAIL dlsym %s\n", sym); return -1; } \
} while (0)
	LOAD(p_cuInit, "cuInit");
	LOAD(p_cuDeviceGet, "cuDeviceGet");
	LOAD(p_cuDeviceGetName, "cuDeviceGetName");
	LOAD(p_cuCtxCreate, "cuCtxCreate_v2");
	LOAD(p_cuCtxDestroy, "cuCtxDestroy_v2");
	LOAD(p_cuCtxSynchronize, "cuCtxSynchronize");
	LOAD(p_cuMemAlloc, "cuMemAlloc_v2");
	LOAD(p_cuMemFree, "cuMemFree_v2");
	LOAD(p_cuMemcpyHtoD, "cuMemcpyHtoD_v2");
	LOAD(p_cuMemcpyDtoH, "cuMemcpyDtoH_v2");
	LOAD(p_cuMemcpyDtoD, "cuMemcpyDtoD_v2");
	LOAD(p_cuModuleLoadData, "cuModuleLoadData");
	LOAD(p_cuModuleGetFunction, "cuModuleGetFunction");
	LOAD(p_cuLaunchKernel, "cuLaunchKernel");
	LOAD(p_cuStreamCreate, "cuStreamCreate");
	LOAD(p_cuStreamDestroy, "cuStreamDestroy");
	LOAD(p_cuStreamSynchronize, "cuStreamSynchronize");
	LOAD(p_cuEventCreate, "cuEventCreate");
	LOAD(p_cuEventDestroy, "cuEventDestroy");
	LOAD(p_cuEventRecord, "cuEventRecord");
	LOAD(p_cuEventSynchronize, "cuEventSynchronize");
	LOAD(p_cuEventElapsedTime, "cuEventElapsedTime");
#undef LOAD
	return 0;
}

/*
 * PTX 7.0 / sm_75: JIT-compiles cleanly on Turing (sm_75), Ampere, Ada,
 * Hopper, and Blackwell (GB10 sm_121).
 */
static const char PTX_SRC[] =
	".version 7.0\n"
	".target sm_75\n"
	".address_size 64\n"
	"\n"
	".visible .entry fill_canary(\n"
	"    .param .u64 p_buf,\n"
	"    .param .u64 p_n,\n"
	"    .param .u64 p_tag\n"
	") {\n"
	"    .reg .pred %p<2>;\n"
	"    .reg .u32 %r<4>;\n"
	"    .reg .u64 %rd<8>;\n"
	"    ld.param.u64 %rd0, [p_buf];\n"
	"    ld.param.u64 %rd1, [p_n];\n"
	"    ld.param.u64 %rd2, [p_tag];\n"
	"    mov.u32 %r0, %ctaid.x;\n"
	"    mov.u32 %r1, %ntid.x;\n"
	"    mov.u32 %r2, %tid.x;\n"
	"    mad.lo.u32 %r3, %r0, %r1, %r2;\n"
	"    cvt.u64.u32 %rd3, %r3;\n"
	"    setp.ge.u64 %p0, %rd3, %rd1;\n"
	"    @%p0 bra DONE;\n"
	"    shl.b64 %rd4, %rd3, 3;\n"
	"    add.u64 %rd5, %rd0, %rd4;\n"
	"    xor.b64 %rd6, %rd2, %rd3;\n"
	"    st.global.u64 [%rd5], %rd6;\n"
	"DONE:\n"
	"    ret;\n"
	"}\n"
	"\n"
	".visible .entry verify_canary(\n"
	"    .param .u64 p_buf,\n"
	"    .param .u64 p_n,\n"
	"    .param .u64 p_tag,\n"
	"    .param .u64 p_err\n"
	") {\n"
	"    .reg .pred %p<3>;\n"
	"    .reg .u32 %r<4>;\n"
	"    .reg .u64 %rd<10>;\n"
	"    ld.param.u64 %rd0, [p_buf];\n"
	"    ld.param.u64 %rd1, [p_n];\n"
	"    ld.param.u64 %rd2, [p_tag];\n"
	"    ld.param.u64 %rd9, [p_err];\n"
	"    mov.u32 %r0, %ctaid.x;\n"
	"    mov.u32 %r1, %ntid.x;\n"
	"    mov.u32 %r2, %tid.x;\n"
	"    mad.lo.u32 %r3, %r0, %r1, %r2;\n"
	"    cvt.u64.u32 %rd3, %r3;\n"
	"    setp.ge.u64 %p0, %rd3, %rd1;\n"
	"    @%p0 bra DONE;\n"
	"    shl.b64 %rd4, %rd3, 3;\n"
	"    add.u64 %rd5, %rd0, %rd4;\n"
	"    ld.global.u64 %rd6, [%rd5];\n"
	"    xor.b64 %rd7, %rd2, %rd3;\n"
	"    setp.eq.u64 %p1, %rd6, %rd7;\n"
	"    @%p1 bra DONE;\n"
	"    atom.global.add.u64 %rd8, [%rd9], 1;\n"
	"DONE:\n"
	"    ret;\n"
	"}\n"
	"\n"
	".visible .entry fill_const(\n"
	"    .param .u64 p_buf,\n"
	"    .param .u64 p_n,\n"
	"    .param .u64 p_val\n"
	") {\n"
	"    .reg .pred %p<2>;\n"
	"    .reg .u32 %r<4>;\n"
	"    .reg .u64 %rd<7>;\n"
	"    ld.param.u64 %rd0, [p_buf];\n"
	"    ld.param.u64 %rd1, [p_n];\n"
	"    ld.param.u64 %rd2, [p_val];\n"
	"    mov.u32 %r0, %ctaid.x;\n"
	"    mov.u32 %r1, %ntid.x;\n"
	"    mov.u32 %r2, %tid.x;\n"
	"    mad.lo.u32 %r3, %r0, %r1, %r2;\n"
	"    cvt.u64.u32 %rd3, %r3;\n"
	"    setp.ge.u64 %p0, %rd3, %rd1;\n"
	"    @%p0 bra DONE;\n"
	"    shl.b64 %rd4, %rd3, 3;\n"
	"    add.u64 %rd5, %rd0, %rd4;\n"
	"    st.global.u64 [%rd5], %rd2;\n"
	"DONE:\n"
	"    ret;\n"
	"}\n"
	"\n"
	".visible .entry scan_magic(\n"
	"    .param .u64 p_buf,\n"
	"    .param .u64 p_n,\n"
	"    .param .u64 p_magic,\n"
	"    .param .u64 p_hits\n"
	") {\n"
	"    .reg .pred %p<3>;\n"
	"    .reg .u32 %r<4>;\n"
	"    .reg .u64 %rd<10>;\n"
	"    ld.param.u64 %rd0, [p_buf];\n"
	"    ld.param.u64 %rd1, [p_n];\n"
	"    ld.param.u64 %rd2, [p_magic];\n"
	"    ld.param.u64 %rd9, [p_hits];\n"
	"    mov.u32 %r0, %ctaid.x;\n"
	"    mov.u32 %r1, %ntid.x;\n"
	"    mov.u32 %r2, %tid.x;\n"
	"    mad.lo.u32 %r3, %r0, %r1, %r2;\n"
	"    cvt.u64.u32 %rd3, %r3;\n"
	"    setp.ge.u64 %p0, %rd3, %rd1;\n"
	"    @%p0 bra DONE;\n"
	"    shl.b64 %rd4, %rd3, 3;\n"
	"    add.u64 %rd5, %rd0, %rd4;\n"
	"    ld.global.u64 %rd6, [%rd5];\n"
	"    setp.ne.u64 %p1, %rd6, %rd2;\n"
	"    @%p1 bra DONE;\n"
	"    atom.global.add.u64 %rd8, [%rd9], 1;\n"
	"DONE:\n"
	"    ret;\n"
	"}\n"
	"\n"
	".visible .entry fault_write(\n"
	"    .param .u64 p_bad_va\n"
	") {\n"
	"    .reg .u64 %rd<2>;\n"
	"    .reg .u32 %r0;\n"
	"    ld.param.u64 %rd0, [p_bad_va];\n"
	"    mov.u32 %r0, 0xdeadbeef;\n"
	"    st.global.u32 [%rd0], %r0;\n"
	"    ret;\n"
	"}\n"
	"\n"
	".visible .entry fma_bench(\n"
	"    .param .u64 p_out,\n"
	"    .param .u32 p_loops\n"
	") {\n"
	"    .reg .pred %p0;\n"
	"    .reg .u32 %r<6>;\n"
	"    .reg .u64 %rd<3>;\n"
	"    .reg .f32 %f<10>;\n"
	"    ld.param.u64 %rd0, [p_out];\n"
	"    ld.param.u32 %r4, [p_loops];\n"
	"    mov.u32 %r0, %ctaid.x;\n"
	"    mov.u32 %r1, %ntid.x;\n"
	"    mov.u32 %r2, %tid.x;\n"
	"    mad.lo.u32 %r3, %r0, %r1, %r2;\n"
	"    mov.f32 %f0, 0f3f800001;\n"
	"    mov.f32 %f1, 0f3f7ffffe;\n"
	"    mov.f32 %f2, 0f3f800002;\n"
	"    mov.f32 %f3, 0f3f7ffffd;\n"
	"    mov.f32 %f4, 0f3f800003;\n"
	"    mov.f32 %f5, 0f3f7ffffc;\n"
	"    mov.f32 %f6, 0f3f800004;\n"
	"    mov.f32 %f7, 0f3f7ffffb;\n"
	"    mov.f32 %f8, 0f3f800000;\n"
	"    mov.f32 %f9, 0f3c23d70a;\n"
	"    mov.u32 %r5, 0;\n"
	"LOOP:\n"
	"    fma.rn.f32 %f0, %f0, %f8, %f9;\n"
	"    fma.rn.f32 %f1, %f1, %f8, %f9;\n"
	"    fma.rn.f32 %f2, %f2, %f8, %f9;\n"
	"    fma.rn.f32 %f3, %f3, %f8, %f9;\n"
	"    fma.rn.f32 %f4, %f4, %f8, %f9;\n"
	"    fma.rn.f32 %f5, %f5, %f8, %f9;\n"
	"    fma.rn.f32 %f6, %f6, %f8, %f9;\n"
	"    fma.rn.f32 %f7, %f7, %f8, %f9;\n"
	"    fma.rn.f32 %f0, %f0, %f8, %f9;\n"
	"    fma.rn.f32 %f1, %f1, %f8, %f9;\n"
	"    fma.rn.f32 %f2, %f2, %f8, %f9;\n"
	"    fma.rn.f32 %f3, %f3, %f8, %f9;\n"
	"    fma.rn.f32 %f4, %f4, %f8, %f9;\n"
	"    fma.rn.f32 %f5, %f5, %f8, %f9;\n"
	"    fma.rn.f32 %f6, %f6, %f8, %f9;\n"
	"    fma.rn.f32 %f7, %f7, %f8, %f9;\n"
	"    add.u32 %r5, %r5, 1;\n"
	"    setp.lt.u32 %p0, %r5, %r4;\n"
	"    @%p0 bra LOOP;\n"
	"    add.f32 %f0, %f0, %f1;\n"
	"    add.f32 %f2, %f2, %f3;\n"
	"    add.f32 %f4, %f4, %f5;\n"
	"    add.f32 %f6, %f6, %f7;\n"
	"    add.f32 %f0, %f0, %f2;\n"
	"    add.f32 %f4, %f4, %f6;\n"
	"    add.f32 %f0, %f0, %f4;\n"
	"    cvt.u64.u32 %rd1, %r3;\n"
	"    shl.b64 %rd1, %rd1, 2;\n"
	"    add.u64 %rd2, %rd0, %rd1;\n"
	"    st.global.f32 [%rd2], %f0;\n"
	"    ret;\n"
	"}\n";

#define CU_CHECK(call) do { \
	CUresult _rc = (call); \
	if (_rc != CUDA_SUCCESS) { \
		fprintf(stderr, "FAIL %s rc=%d\n", #call, _rc); \
		return 1; \
	} \
} while (0)

static int run_canary(CUmodule mod, uint64_t tenant_id, uint64_t mb,
		      unsigned int iters, unsigned int sleep_ms)
{
	CUfunction fn_fill, fn_ver;
	CUdeviceptr d_buf = 0, d_err = 0;
	size_t bytes = (size_t)mb << 20;
	uint64_t n = bytes / sizeof(uint64_t);
	unsigned int threads = 256;
	unsigned int blocks = (unsigned int)((n + threads - 1) / threads);
	uint64_t total_mismatches = 0;
	uint64_t sample[1024];
	double t0 = now_ms();

	CU_CHECK(p_cuModuleGetFunction(&fn_fill, mod, "fill_canary"));
	CU_CHECK(p_cuModuleGetFunction(&fn_ver, mod, "verify_canary"));
	CU_CHECK(p_cuMemAlloc(&d_buf, bytes));
	CU_CHECK(p_cuMemAlloc(&d_err, sizeof(uint64_t)));

	for (unsigned int it = 0; it < iters; it++) {
		uint64_t tag = (tenant_id << 48) | ((uint64_t)(it + 1) << 32) |
			       0x5a5a0000ULL;
		uint64_t zero = 0, errs = 0;
		void *args_fill[3] = { &d_buf, &n, &tag };
		void *args_ver[4] = { &d_buf, &n, &tag, &d_err };

		CU_CHECK(p_cuMemcpyHtoD(d_err, &zero, sizeof(zero)));
		CU_CHECK(p_cuLaunchKernel(fn_fill, blocks, 1, 1, threads, 1, 1,
					  0, NULL, args_fill, NULL));
		CU_CHECK(p_cuCtxSynchronize());
		if (sleep_ms)
			usleep(sleep_ms * 1000u);
		CU_CHECK(p_cuLaunchKernel(fn_ver, blocks, 1, 1, threads, 1, 1,
					  0, NULL, args_ver, NULL));
		CU_CHECK(p_cuCtxSynchronize());
		CU_CHECK(p_cuMemcpyDtoH(&errs, d_err, sizeof(errs)));
		total_mismatches += errs;

		/* Also read back head + tail slices via D2H to verify DMA coherency. */
		CU_CHECK(p_cuMemcpyDtoH(sample, d_buf, sizeof(sample)));
		for (uint64_t i = 0; i < 1024; i++) {
			if (sample[i] != (tag ^ i))
				total_mismatches++;
		}
		if (n > 1024) {
			uint64_t tail_off = n - 1024;
			CU_CHECK(p_cuMemcpyDtoH(sample,
						d_buf + tail_off * sizeof(uint64_t),
						sizeof(sample)));
			for (uint64_t i = 0; i < 1024; i++) {
				if (sample[i] != (tag ^ (tail_off + i)))
					total_mismatches++;
			}
		}
	}

	p_cuMemFree(d_err);
	p_cuMemFree(d_buf);

	double dt = now_ms() - t0;
	if (total_mismatches) {
		printf("FAIL canary tenant=%" PRIu64 " mb=%" PRIu64 " iters=%u mismatches=%" PRIu64 " elapsed_ms=%.1f\n",
		       tenant_id, mb, iters, total_mismatches, dt);
		return 2;
	}
	printf("PASS canary tenant=%" PRIu64 " mb=%" PRIu64 " iters=%u mismatches=0 elapsed_ms=%.1f\n",
	       tenant_id, mb, iters, dt);
	return 0;
}

static int run_scrub_write(CUmodule mod, uint64_t mb, uint64_t magic)
{
	CUfunction fn_fill;
	CUdeviceptr d_buf = 0;
	size_t bytes = (size_t)mb << 20;
	uint64_t n = bytes / sizeof(uint64_t);
	unsigned int threads = 256;
	unsigned int blocks = (unsigned int)((n + threads - 1) / threads);
	void *args[3] = { &d_buf, &n, &magic };
	uint64_t check = 0;

	CU_CHECK(p_cuModuleGetFunction(&fn_fill, mod, "fill_const"));
	CU_CHECK(p_cuMemAlloc(&d_buf, bytes));
	CU_CHECK(p_cuLaunchKernel(fn_fill, blocks, 1, 1, threads, 1, 1,
				  0, NULL, args, NULL));
	CU_CHECK(p_cuCtxSynchronize());
	CU_CHECK(p_cuMemcpyDtoH(&check, d_buf, sizeof(check)));
	if (check != magic) {
		printf("FAIL scrub-write verify want=0x%016" PRIx64 " got=0x%016" PRIx64 "\n",
		       magic, check);
		p_cuMemFree(d_buf);
		return 2;
	}
	printf("PASS scrub-write mb=%" PRIu64 " magic=0x%016" PRIx64 " d_buf=0x%" PRIx64 "\n",
	       mb, magic, (uint64_t)d_buf);
	p_cuMemFree(d_buf);
	return 0;
}

static int run_scrub_scan(CUmodule mod, uint64_t mb, uint64_t magic)
{
	CUfunction fn_scan;
	CUdeviceptr d_buf = 0, d_hits = 0;
	size_t bytes = (size_t)mb << 20;
	uint64_t n = bytes / sizeof(uint64_t);
	unsigned int threads = 256;
	unsigned int blocks = (unsigned int)((n + threads - 1) / threads);
	uint64_t zero = 0, hits = 0;
	void *args[4] = { &d_buf, &n, &magic, &d_hits };

	CU_CHECK(p_cuModuleGetFunction(&fn_scan, mod, "scan_magic"));
	CU_CHECK(p_cuMemAlloc(&d_buf, bytes));
	CU_CHECK(p_cuMemAlloc(&d_hits, sizeof(uint64_t)));
	CU_CHECK(p_cuMemcpyHtoD(d_hits, &zero, sizeof(zero)));
	CU_CHECK(p_cuLaunchKernel(fn_scan, blocks, 1, 1, threads, 1, 1,
				  0, NULL, args, NULL));
	CU_CHECK(p_cuCtxSynchronize());
	CU_CHECK(p_cuMemcpyDtoH(&hits, d_hits, sizeof(hits)));
	p_cuMemFree(d_hits);
	p_cuMemFree(d_buf);

	if (hits) {
		printf("FAIL scrub-scan mb=%" PRIu64 " magic=0x%016" PRIx64 " leaked_words=%" PRIu64 "\n",
		       mb, magic, hits);
		return 2;
	}
	printf("PASS scrub-scan mb=%" PRIu64 " magic=0x%016" PRIx64 " leaked_words=0\n",
	       mb, magic);
	return 0;
}

static int run_fault_inject(CUmodule mod, unsigned int n_streams,
			    int illegal_addr)
{
	CUfunction fn_fill, fn_fault;
	CUdeviceptr d_buf = 0;
	CUstream *streams = NULL;
	uint64_t n = 4096;
	uint64_t val = 0x123456789abcdef0ULL;

	CU_CHECK(p_cuModuleGetFunction(&fn_fill, mod, "fill_const"));
	CU_CHECK(p_cuModuleGetFunction(&fn_fault, mod, "fault_write"));
	CU_CHECK(p_cuMemAlloc(&d_buf, n * sizeof(uint64_t)));

	if (n_streams > 0) {
		streams = calloc(n_streams, sizeof(*streams));
		if (!streams)
			return 1;
		for (unsigned int i = 0; i < n_streams; i++) {
			if (p_cuStreamCreate(&streams[i], 0) != CUDA_SUCCESS) {
				n_streams = i;
				break;
			}
			void *args[3] = { &d_buf, &n, &val };
			p_cuLaunchKernel(fn_fill, 16, 1, 1, 256, 1, 1,
					 0, streams[i], args, NULL);
		}
		for (unsigned int i = 0; i < n_streams; i++) {
			p_cuStreamSynchronize(streams[i]);
			p_cuStreamDestroy(streams[i]);
		}
		free(streams);
	}

	if (illegal_addr) {
		uint64_t bad_va = 0x00000000deadbee0ULL;
		void *args[1] = { &bad_va };
		CUresult rc;

		p_cuLaunchKernel(fn_fault, 1, 1, 1, 1, 1, 1,
				 0, NULL, args, NULL);
		rc = p_cuCtxSynchronize();
		printf("PASS fault-inject streams=%u illegal_addr_rc=%d\n",
		       n_streams, rc);
		p_cuMemFree(d_buf);
		return 0;
	}

	p_cuMemFree(d_buf);
	printf("PASS fault-inject streams=%u illegal_addr=0\n", n_streams);
	return 0;
}

static int run_bench(CUmodule mod, uint64_t mb, unsigned int iters)
{
	CUfunction fn_fma;
	CUdeviceptr d_a = 0, d_b = 0, d_out = 0;
	CUevent ev0, ev1;
	size_t bytes = (size_t)mb << 20;
	void *h_buf = NULL;
	unsigned int blocks = 256, threads = 256;
	unsigned int loops = 4096;
	float ms_fma = 0, ms_d2d = 0, ms_h2d = 0, ms_d2h = 0;
	double t0 = now_ms();

	CU_CHECK(p_cuModuleGetFunction(&fn_fma, mod, "fma_bench"));
	CU_CHECK(p_cuMemAlloc(&d_a, bytes));
	CU_CHECK(p_cuMemAlloc(&d_b, bytes));
	CU_CHECK(p_cuMemAlloc(&d_out, (size_t)blocks * threads * sizeof(float)));
	CU_CHECK(p_cuEventCreate(&ev0, 0));
	CU_CHECK(p_cuEventCreate(&ev1, 0));
	h_buf = malloc(bytes);
	if (!h_buf)
		return 1;
	memset(h_buf, 0x3c, bytes);

	/* Warmup */
	void *args[2] = { &d_out, &loops };
	CU_CHECK(p_cuLaunchKernel(fn_fma, blocks, 1, 1, threads, 1, 1,
				  0, NULL, args, NULL));
	CU_CHECK(p_cuCtxSynchronize());

	/* Compute FMA throughput (16 FMAs = 32 FLOPs per loop per thread) */
	CU_CHECK(p_cuEventRecord(ev0, NULL));
	for (unsigned int i = 0; i < iters; i++) {
		CU_CHECK(p_cuLaunchKernel(fn_fma, blocks, 1, 1, threads, 1, 1,
					  0, NULL, args, NULL));
	}
	CU_CHECK(p_cuEventRecord(ev1, NULL));
	CU_CHECK(p_cuEventSynchronize(ev1));
	CU_CHECK(p_cuEventElapsedTime(&ms_fma, ev0, ev1));

	/* H2D */
	CU_CHECK(p_cuEventRecord(ev0, NULL));
	for (unsigned int i = 0; i < iters; i++)
		CU_CHECK(p_cuMemcpyHtoD(d_a, h_buf, bytes));
	CU_CHECK(p_cuEventRecord(ev1, NULL));
	CU_CHECK(p_cuEventSynchronize(ev1));
	CU_CHECK(p_cuEventElapsedTime(&ms_h2d, ev0, ev1));

	/* D2D (2x bytes transferred: read + write) */
	CU_CHECK(p_cuEventRecord(ev0, NULL));
	for (unsigned int i = 0; i < iters; i++)
		CU_CHECK(p_cuMemcpyDtoD(d_b, d_a, bytes));
	CU_CHECK(p_cuEventRecord(ev1, NULL));
	CU_CHECK(p_cuEventSynchronize(ev1));
	CU_CHECK(p_cuEventElapsedTime(&ms_d2d, ev0, ev1));

	/* D2H */
	CU_CHECK(p_cuEventRecord(ev0, NULL));
	for (unsigned int i = 0; i < iters; i++)
		CU_CHECK(p_cuMemcpyDtoH(h_buf, d_b, bytes));
	CU_CHECK(p_cuEventRecord(ev1, NULL));
	CU_CHECK(p_cuEventSynchronize(ev1));
	CU_CHECK(p_cuEventElapsedTime(&ms_d2h, ev0, ev1));

	double total_flops = (double)iters * blocks * threads * loops * 32.0;
	double gflops = (ms_fma > 0.0f) ? (total_flops / ((double)ms_fma * 1e6)) : 0.0;
	double d2d_gbps = (ms_d2d > 0.0f) ? (((double)iters * bytes * 2.0) / ((double)ms_d2d * 1e6)) : 0.0;
	double h2d_gbps = (ms_h2d > 0.0f) ? (((double)iters * bytes) / ((double)ms_h2d * 1e6)) : 0.0;
	double d2h_gbps = (ms_d2h > 0.0f) ? (((double)iters * bytes) / ((double)ms_d2h * 1e6)) : 0.0;

	printf("PASS bench mb=%" PRIu64 " iters=%u gflops=%.1f d2d_gbps=%.2f h2d_gbps=%.2f d2h_gbps=%.2f elapsed_ms=%.1f\n",
	       mb, iters, gflops, d2d_gbps, h2d_gbps, d2h_gbps, now_ms() - t0);

	free(h_buf);
	p_cuEventDestroy(ev0);
	p_cuEventDestroy(ev1);
	p_cuMemFree(d_out);
	p_cuMemFree(d_b);
	p_cuMemFree(d_a);
	return 0;
}

int main(int argc, char **argv)
{
	const char *mode;
	uint64_t tenant_id = 1, mb = 64, magic = 0xdeadbeefcafe1234ULL;
	unsigned int iters = 10, sleep_ms = 0, streams = 16;
	int illegal_addr = 0;
	CUdevice dev;
	CUcontext ctx;
	CUmodule mod;
	char name[128] = {0};
	int rc;

	if (argc < 2) {
		fprintf(stderr, "Usage: %s <canary|scrub-write|scrub-scan|fault-inject|bench> [opts]\n",
			argv[0]);
		return 1;
	}
	mode = argv[1];
	for (int i = 2; i < argc; i++) {
		if (!strcmp(argv[i], "--tenant-id") && i + 1 < argc)
			tenant_id = strtoull(argv[++i], NULL, 0);
		else if (!strcmp(argv[i], "--mb") && i + 1 < argc)
			mb = strtoull(argv[++i], NULL, 0);
		else if (!strcmp(argv[i], "--iters") && i + 1 < argc)
			iters = (unsigned int)strtoul(argv[++i], NULL, 0);
		else if (!strcmp(argv[i], "--sleep-ms") && i + 1 < argc)
			sleep_ms = (unsigned int)strtoul(argv[++i], NULL, 0);
		else if (!strcmp(argv[i], "--magic") && i + 1 < argc)
			magic = strtoull(argv[++i], NULL, 0);
		else if (!strcmp(argv[i], "--streams") && i + 1 < argc)
			streams = (unsigned int)strtoul(argv[++i], NULL, 0);
		else if (!strcmp(argv[i], "--illegal-addr"))
			illegal_addr = 1;
	}

	if (load_cuda())
		return 1;
	CU_CHECK(p_cuInit(0));
	CU_CHECK(p_cuDeviceGet(&dev, 0));
	CU_CHECK(p_cuDeviceGetName(name, sizeof(name), dev));
	CU_CHECK(p_cuCtxCreate(&ctx, 0, dev));
	CU_CHECK(p_cuModuleLoadData(&mod, PTX_SRC));

	if (!strcmp(mode, "canary"))
		rc = run_canary(mod, tenant_id, mb, iters, sleep_ms);
	else if (!strcmp(mode, "scrub-write"))
		rc = run_scrub_write(mod, mb, magic);
	else if (!strcmp(mode, "scrub-scan"))
		rc = run_scrub_scan(mod, mb, magic);
	else if (!strcmp(mode, "fault-inject"))
		rc = run_fault_inject(mod, streams, illegal_addr);
	else if (!strcmp(mode, "bench"))
		rc = run_bench(mod, mb, iters);
	else {
		fprintf(stderr, "Unknown mode: %s\n", mode);
		rc = 1;
	}

	p_cuCtxDestroy(ctx);
	return rc;
}
