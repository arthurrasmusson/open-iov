// gz_es.c - give SDL2's offscreen driver a real NVIDIA EGL desktop-GL
// context and publish every presented frame to /dev/shm for a desktop
// viewer.
//
// The guest's vGPU 3D stream is replayed by vgsp; GZDoom renders through
// the real NVIDIA EGL/GL driver (GL_RENDERER = NVIDIA GeForce RTX 2080
// SUPER, 4.6.0 NVIDIA 570.144).  gz_view displays the published frames in
// an X11 window on the guest desktop - a capture surface, not a renderer.
//
// c1040 fix.  The c1030/c1037 shim created a desktop GL 4.6 context, tried
// to make it current on a pbuffer, got EGL_BAD_ALLOC (0x3003), DESTROYED
// the desktop context and fell back to an ES 3.3 context whose surfaceless
// default framebuffer read back all-black.  This version:
//   1. creates the desktop GL 4.6 (then 3.3) context first and never
//      destroys it on the pbuffer bind failure - the same context is made
//      current surfaceless (the c1020 path), then the pbuffer bind is
//      retried once;
//   2. always renders through a shim FBO.  SDL_GL_GetProcAddress hands
//      GZDoom wrappers for glBindFramebuffer/glBindFramebufferEXT (default
//      framebuffer 0 maps to the shim FBO) and glGetIntegerv (reports 0
//      while the shim FBO is bound), so GZDoom's final blit to framebuffer
//      0 lands in the shim FBO;
//   3. at SwapWindow glFinish() + glReadPixels from the shim FBO (or the
//      last non-zero FBO GZDoom rendered into).  GL_FRONT/GL_BACK are
//      never read on a surfaceless context.
// ES is used only as a last resort (desktop context creation failed).
//
// build: gcc -shared -fPIC -O2 -o gz_es.so gz_es.c -lEGL -lGLESv2 -ldl
#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <stdarg.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>

#ifndef GL_BACK
#define GL_BACK 0x0405
#endif
#ifndef GL_FRONT
#define GL_FRONT 0x0404
#endif
#ifndef GL_RGBA8
#define GL_RGBA8 0x8058
#endif
#ifndef GL_DEPTH_COMPONENT24
#define GL_DEPTH_COMPONENT24 0x81A6
#endif
#ifndef GL_DRAW_FRAMEBUFFER
#define GL_DRAW_FRAMEBUFFER 0x8CA9
#endif
#ifndef GL_READ_FRAMEBUFFER
#define GL_READ_FRAMEBUFFER 0x8CA8
#endif
#ifndef GL_DRAW_FRAMEBUFFER_BINDING
#define GL_DRAW_FRAMEBUFFER_BINDING 0x8CA6
#endif
#ifndef GL_READ_FRAMEBUFFER_BINDING
#define GL_READ_FRAMEBUFFER_BINDING 0x8CAA
#endif

#define GZFRAME_MAGIC 0x31465a47u	/* "GZF1" */
struct gzframe_hdr {
	unsigned int magic;
	unsigned int w;
	unsigned int h;
	unsigned int seq;
	unsigned int nonblack;
	unsigned int pad[3];
};

static EGLDisplay dpy;
static EGLContext ctx;
static EGLSurface surf;
static int fw = 640, fh = 480;
static int desktop_ctx;
static int (*real_make)(void *, void *);
static void *(*real_getproc)(const char *);
static struct gzframe_hdr *shm;
static unsigned char *shm_px;
static size_t shm_len;
static unsigned int seq;
static int logfd = -1;

/*
 * Shim FBO: the desktop context is surfaceless, so framebuffer 0 has no
 * colour attachment.  GZDoom's default-framebuffer rendering is redirected
 * here and this FBO is what SwapWindow reads back.
 */
static GLuint shim_fbo, shim_color_rb, shim_depth_rb;
static int fbo_ready;
static int shim_draw_bound;	/* draw binding is shim_fbo (reported as 0) */
static int shim_read_bound;	/* read binding is shim_fbo (reported as 0) */
static GLuint user_fbo;		/* last non-zero draw FBO GZDoom used */
static int default_since_user;	/* a shim/0 draw bind happened after it */

struct gl_api {
	void (*bind_fb)(GLenum, GLuint);
	void (*gen_fb)(GLsizei, GLuint *);
	void (*gen_rb)(GLsizei, GLuint *);
	void (*bind_rb)(GLenum, GLuint);
	void (*rb_storage)(GLenum, GLenum, GLsizei, GLsizei);
	void (*fb_rb)(GLenum, GLenum, GLenum, GLuint);
	GLenum (*check_fb)(GLenum);
	void (*read_px)(GLint, GLint, GLsizei, GLsizei, GLenum, GLenum, void *);
	void (*finish)(void);
	void (*get_iv)(GLenum, GLint *);
	GLenum (*get_err)(void);
};

static struct gl_api glapi;

static void gzlog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void gzlog(const char *fmt, ...)
{
	char buf[512];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (n < 0)
		return;
	if (n > (int)sizeof(buf) - 1)
		n = sizeof(buf) - 1;
	if (logfd >= 0)
		(void)write(logfd, buf, n);
	(void)write(2, buf, n);
}

static int env_int(const char *name, int def)
{
	const char *v = getenv(name);

	return (v && *v) ? atoi(v) : def;
}

static void *gz_glsym(const char *name)
{
	void *p = NULL;

	if (dpy != EGL_NO_DISPLAY)
		p = (void *)eglGetProcAddress(name);
	if (!p)
		p = dlsym(RTLD_NEXT, name);
	if (!p)
		p = dlsym(RTLD_DEFAULT, name);
	return p;
}

static int resolve_glapi(void)
{
	if (glapi.bind_fb && glapi.get_iv)
		return 0;
	glapi.bind_fb = (void (*)(GLenum, GLuint))gz_glsym("glBindFramebuffer");
	glapi.gen_fb = (void (*)(GLsizei, GLuint *))gz_glsym("glGenFramebuffers");
	glapi.gen_rb = (void (*)(GLsizei, GLuint *))gz_glsym("glGenRenderbuffers");
	glapi.bind_rb = (void (*)(GLenum, GLuint))gz_glsym("glBindRenderbuffer");
	glapi.rb_storage = (void (*)(GLenum, GLenum, GLsizei, GLsizei))
		gz_glsym("glRenderbufferStorage");
	glapi.fb_rb = (void (*)(GLenum, GLenum, GLenum, GLuint))
		gz_glsym("glFramebufferRenderbuffer");
	glapi.check_fb = (GLenum (*)(GLenum))gz_glsym("glCheckFramebufferStatus");
	glapi.read_px = (void (*)(GLint, GLint, GLsizei, GLsizei, GLenum,
				  GLenum, void *))gz_glsym("glReadPixels");
	glapi.finish = (void (*)(void))gz_glsym("glFinish");
	glapi.get_iv = (void (*)(GLenum, GLint *))gz_glsym("glGetIntegerv");
	glapi.get_err = (GLenum (*)(void))gz_glsym("glGetError");
	if (!glapi.bind_fb || !glapi.gen_fb || !glapi.gen_rb ||
	    !glapi.bind_rb || !glapi.rb_storage || !glapi.fb_rb ||
	    !glapi.check_fb || !glapi.read_px || !glapi.finish ||
	    !glapi.get_iv) {
		gzlog("[gzes] gl api resolve failed bind_fb=%p get_iv=%p\n",
		      glapi.bind_fb, glapi.get_iv);
		return -1;
	}
	return 0;
}

static int gl_setup_fbo(void)
{
	GLenum status;

	if (fbo_ready)
		return 0;
	if (resolve_glapi())
		return -1;
	glapi.gen_fb(1, &shim_fbo);
	if (!shim_fbo) {
		gzlog("[gzes] fbo create failed\n");
		return -1;
	}
	glapi.bind_fb(GL_FRAMEBUFFER, shim_fbo);
	glapi.gen_rb(1, &shim_color_rb);
	glapi.bind_rb(GL_RENDERBUFFER, shim_color_rb);
	glapi.rb_storage(GL_RENDERBUFFER, GL_RGBA8, fw, fh);
	glapi.fb_rb(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER,
		    shim_color_rb);
	glapi.gen_rb(1, &shim_depth_rb);
	glapi.bind_rb(GL_RENDERBUFFER, shim_depth_rb);
	glapi.rb_storage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, fw, fh);
	glapi.fb_rb(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER,
		    shim_depth_rb);
	status = glapi.check_fb(GL_FRAMEBUFFER);
	fbo_ready = (status == GL_FRAMEBUFFER_COMPLETE);
	/* Framebuffer 0 now means this FBO to every wrapped caller. */
	shim_draw_bound = shim_read_bound = fbo_ready;
	default_since_user = 1;
	gzlog("[gzes] shim fbo id=%u color_rb=%u depth_rb=%u status=0x%x "
	      "%dx%d ready=%d\n", shim_fbo, shim_color_rb, shim_depth_rb,
	      status, fw, fh, fbo_ready);
	return fbo_ready ? 0 : -1;
}

static void shm_open_frame(void)
{
	const char *path = getenv("GZFRAME");
	int fd;
	size_t need;
	void *p;

	if (!path || !*path)
		path = "/dev/shm/gzframes.bin";
	fw = env_int("GZFRAME_W", fw);
	fh = env_int("GZFRAME_H", fh);
	if (fw <= 0 || fw > 4096 || fh <= 0 || fh > 4096) {
		fw = 640;
		fh = 480;
	}
	need = sizeof(struct gzframe_hdr) + (size_t)fw * fh * 4;
	fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0666);
	if (fd < 0)
		return;
	if (ftruncate(fd, need) != 0) {
		close(fd);
		return;
	}
	p = mmap(NULL, need, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	close(fd);
	if (p == MAP_FAILED)
		return;
	shm = p;
	shm_px = (unsigned char *)(shm + 1);
	shm_len = need;
	memset(shm, 0, need);
	shm->magic = GZFRAME_MAGIC;
	shm->w = fw;
	shm->h = fh;
	gzlog("[gzes] frame shm %s w=%d h=%d len=%zu\n", path, fw, fh, need);
}

static unsigned int count_nonblack(void)
{
	unsigned int i, nb = 0;

	for (i = 0; i < (unsigned int)fw * fh; i++) {
		const unsigned char *p = shm_px + i * 4;

		if (p[0] || p[1] || p[2])
			nb++;
	}
	return nb;
}

static void read_fbo(GLuint fbo)
{
	struct timespec ts0, ts1;
	double ms;
	GLenum err;
	GLint prev = 0;

	clock_gettime(CLOCK_MONOTONIC, &ts0);
	glapi.get_iv(GL_READ_FRAMEBUFFER_BINDING, &prev);
	glapi.bind_fb(GL_READ_FRAMEBUFFER, fbo);
	glapi.read_px(0, 0, fw, fh, GL_RGBA, GL_UNSIGNED_BYTE, shm_px);
	err = glapi.get_err ? glapi.get_err() : 0;
	glapi.bind_fb(GL_READ_FRAMEBUFFER, (GLuint)prev);
	clock_gettime(CLOCK_MONOTONIC, &ts1);
	ms = (double)(ts1.tv_sec - ts0.tv_sec) * 1000.0 +
	     (double)(ts1.tv_nsec - ts0.tv_nsec) / 1e6;
	gzlog("[gzes] readback fbo=%u ms=%.1f err=0x%x\n", fbo, ms, err);
}

static void publish_frame(void)
{
	unsigned int nb = 0;
	GLuint target;

	if (!shm || !shm_px)
		return;
	if (fbo_ready) {
		glapi.finish();
		/*
		 * Normally GZDoom's last bind is framebuffer 0 (its final
		 * blit), which we redirected into the shim FBO.  If it
		 * never bound 0, read the last non-zero FBO it drew into.
		 */
		target = default_since_user ? shim_fbo : user_fbo;
		if (!target)
			target = shim_fbo;
		read_fbo(target);
		nb = count_nonblack();
		if (!nb && target != shim_fbo) {
			read_fbo(shim_fbo);
			nb = count_nonblack();
			target = shim_fbo;
		}
		gzlog("[gzes] frame seq=%u fbo=%u nonblack=%u\n",
		      seq + 2, target, nb);
	} else if (surf != EGL_NO_SURFACE) {
		/*
		 * Last-resort pbuffer fallback (no FBO).  A pbuffer is
		 * single buffered, so the default read buffer is front.
		 */
		glFinish();
		glReadPixels(0, 0, fw, fh, GL_RGBA, GL_UNSIGNED_BYTE, shm_px);
		nb = count_nonblack();
		gzlog("[gzes] pbuffer frame seq=%u nonblack=%u\n", seq + 2, nb);
	} else {
		return;
	}
	seq += 2;
	shm->seq = seq;
	shm->nonblack = nb;
	__sync_synchronize();
	shm->seq = seq + 1;
}

static void wrap_bind_framebuffer(GLenum target, GLuint fb)
{
	if (resolve_glapi()) {
		(void)fb;
		return;
	}
	if (!fbo_ready) {
		glapi.bind_fb(target, fb);
		return;
	}
	if (fb == 0) {
		glapi.bind_fb(target, shim_fbo);
		if (target != GL_READ_FRAMEBUFFER) {
			shim_draw_bound = 1;
			default_since_user = 1;
		}
		if (target != GL_DRAW_FRAMEBUFFER)
			shim_read_bound = 1;
		return;
	}
	glapi.bind_fb(target, fb);
	if (target != GL_READ_FRAMEBUFFER) {
		shim_draw_bound = 0;
		user_fbo = fb;
		default_since_user = 0;
	}
	if (target != GL_DRAW_FRAMEBUFFER)
		shim_read_bound = 0;
}

static void wrap_bind_framebuffer_ext(GLenum target, GLuint fb)
{
	wrap_bind_framebuffer(target, fb);
}

static void wrap_get_integerv(GLenum pname, GLint *data)
{
	if (resolve_glapi()) {
		(void)pname;
		if (data)
			*data = 0;
		return;
	}
	glapi.get_iv(pname, data);
	if (!fbo_ready || !data)
		return;
	if (pname == GL_FRAMEBUFFER_BINDING ||
	    pname == GL_DRAW_FRAMEBUFFER_BINDING) {
		if (shim_draw_bound)
			*data = 0;
	} else if (pname == GL_READ_FRAMEBUFFER_BINDING) {
		if (shim_read_bound)
			*data = 0;
	}
}

static int make_surfaceless(void)
{
	if (!eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) {
		gzlog("[gzes] surfaceless current 0x%x\n", eglGetError());
		return -1;
	}
	return 0;
}

static int create_desktop_context(void)
{
	PFNEGLGETPLATFORMDISPLAYEXTPROC gp =
		(PFNEGLGETPLATFORMDISPLAYEXTPROC)eglGetProcAddress(
			"eglGetPlatformDisplayEXT");
	PFNEGLQUERYDEVICESEXTPROC qd =
		(PFNEGLQUERYDEVICESEXTPROC)eglGetProcAddress(
			"eglQueryDevicesEXT");
	EGLint maj, min, nc = 0;
	EGLConfig cfg;
	EGLint ca_gl[] = { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
			EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
			EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8,
			EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
			EGL_DEPTH_SIZE, 24, EGL_NONE };
	EGLint at46[] = { EGL_CONTEXT_MAJOR_VERSION, 4,
			EGL_CONTEXT_MINOR_VERSION, 6,
			EGL_CONTEXT_OPENGL_PROFILE_MASK,
			EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT, EGL_NONE };
	EGLint at33[] = { EGL_CONTEXT_MAJOR_VERSION, 3,
			EGL_CONTEXT_MINOR_VERSION, 3,
			EGL_CONTEXT_OPENGL_PROFILE_MASK,
			EGL_CONTEXT_OPENGL_CORE_PROFILE_BIT, EGL_NONE };
	EGLint at33any[] = { EGL_CONTEXT_MAJOR_VERSION, 3,
			EGL_CONTEXT_MINOR_VERSION, 3, EGL_NONE };
	EGLint pb[] = { EGL_WIDTH, fw, EGL_HEIGHT, fh, EGL_NONE };
	void (*load)(const char *) = dlsym(RTLD_NEXT, "SDL_GL_LoadLibrary");
	EGLSurface pb_surf;
	EGLint err;

	if (load)
		load(NULL);
	if (!gp || !qd) {
		gzlog("[gzes] no EGL platform ext\n");
		return -1;
	}
	{
		EGLDeviceEXT devs[8];
		EGLint n = 0;

		if (qd(8, devs, &n) && n > 0)
			dpy = gp(EGL_PLATFORM_DEVICE_EXT, devs[0], NULL);
	}
	if (dpy == EGL_NO_DISPLAY)
		dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
	if (!eglInitialize(dpy, &maj, &min)) {
		gzlog("[gzes] eglInitialize 0x%x\n", eglGetError());
		return -1;
	}
	if (!eglBindAPI(EGL_OPENGL_API))
		gzlog("[gzes] eglBindAPI(GL) 0x%x\n", eglGetError());
	if (!eglChooseConfig(dpy, ca_gl, &cfg, 1, &nc) || nc < 1) {
		gzlog("[gzes] choose desktop 0x%x nc=%d\n", eglGetError(), nc);
		return -1;
	}
	ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, at46);
	if (ctx == EGL_NO_CONTEXT) {
		gzlog("[gzes] ctx 4.6 core 0x%x, trying 3.3\n",
		      eglGetError());
		ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, at33);
	}
	if (ctx == EGL_NO_CONTEXT) {
		gzlog("[gzes] ctx 3.3 core 0x%x, trying 3.3 any profile\n",
		      eglGetError());
		ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, at33any);
	}
	if (ctx == EGL_NO_CONTEXT) {
		gzlog("[gzes] desktop ctx 0x%x\n", eglGetError());
		return -1;
	}
	desktop_ctx = 1;

	/*
	 * Try the pbuffer first; a displayless vGPU can create it but reject
	 * the bind with EGL_BAD_ALLOC (0x3003).  Never destroy the desktop
	 * context for that: make the SAME context current surfaceless.
	 */
	pb_surf = eglCreatePbufferSurface(dpy, cfg, pb);
	if (pb_surf != EGL_NO_SURFACE) {
		if (eglMakeCurrent(dpy, pb_surf, pb_surf, ctx)) {
			surf = pb_surf;
		} else {
			err = eglGetError();
			eglDestroySurface(dpy, pb_surf);
			gzlog("[gzes] pbuffer bind 0x%x; keep desktop ctx, "
			      "surfaceless\n", err);
		}
	} else {
		gzlog("[gzes] pbuffer create 0x%x; surfaceless\n",
		      eglGetError());
	}
	if (surf == EGL_NO_SURFACE) {
		if (make_surfaceless())
			return -1;
		/* 2a: some paths only fail the first bind - retry once. */
		pb_surf = eglCreatePbufferSurface(dpy, cfg, pb);
		if (pb_surf != EGL_NO_SURFACE &&
		    eglMakeCurrent(dpy, pb_surf, pb_surf, ctx)) {
			surf = pb_surf;
			gzlog("[gzes] pbuffer retry OK after surfaceless\n");
		} else {
			err = eglGetError();
			if (pb_surf != EGL_NO_SURFACE)
				eglDestroySurface(dpy, pb_surf);
			gzlog("[gzes] pbuffer retry 0x%x; remain surfaceless\n",
			      err);
			if (make_surfaceless())
				return -1;
		}
	}
	gzlog("[gzes] desktop ctx=%p surf=%s version=%s renderer=%s\n",
	      (void *)ctx, surf != EGL_NO_SURFACE ? "pbuffer" : "none",
	      glGetString(GL_VERSION) ?
		      (const char *)glGetString(GL_VERSION) : "?",
	      glGetString(GL_RENDERER) ?
		      (const char *)glGetString(GL_RENDERER) : "?");
	return 0;
}

static int create_es_context(void)
{
	EGLint nc = 0;
	EGLConfig cfg;
	EGLint ca_es[] = { EGL_SURFACE_TYPE, EGL_PBUFFER_BIT,
			EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
			EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8,
			EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE };
	EGLint at_es[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
	EGLint pb[] = { EGL_WIDTH, fw, EGL_HEIGHT, fh, EGL_NONE };

	gzlog("[gzes] ES fallback (desktop context unavailable)\n");
	eglBindAPI(EGL_OPENGL_ES_API);
	if (!eglChooseConfig(dpy, ca_es, &cfg, 1, &nc) || nc < 1) {
		gzlog("[gzes] choose es 0x%x\n", eglGetError());
		return -1;
	}
	ctx = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, at_es);
	if (ctx == EGL_NO_CONTEXT) {
		gzlog("[gzes] ctx es 0x%x\n", eglGetError());
		return -1;
	}
	surf = eglCreatePbufferSurface(dpy, cfg, pb);
	if (surf != EGL_NO_SURFACE && eglMakeCurrent(dpy, surf, surf, ctx))
		return 0;
	if (surf != EGL_NO_SURFACE) {
		gzlog("[gzes] es pbuffer bind 0x%x\n", eglGetError());
		eglDestroySurface(dpy, surf);
		surf = EGL_NO_SURFACE;
	}
	if (!eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) {
		gzlog("[gzes] es current 0x%x\n", eglGetError());
		return -1;
	}
	return 0;
}

static int create_context(void)
{
	if (create_desktop_context() && create_es_context())
		return -1;
	shm_open_frame();
	if (gl_setup_fbo())
		gzlog("[gzes] fbo path unavailable; capture may be limited\n");
	gzlog("[gzes] OK api=%s renderer=%s version=%s surf=%d desktop=%d "
	      "fbo=%d\n",
	      eglQueryString(dpy, EGL_CLIENT_APIS) ?: "?",
	      glGetString(GL_RENDERER) ?
		      (const char *)glGetString(GL_RENDERER) : "?",
	      glGetString(GL_VERSION) ?
		      (const char *)glGetString(GL_VERSION) : "?",
	      surf != EGL_NO_SURFACE, desktop_ctx, fbo_ready);
	return 0;
}

void *SDL_GL_CreateContext(void *win)
{
	(void)win;
	if (!logfd)
		logfd = open("/dev/shm/gzes.log",
			     O_WRONLY | O_CREAT | O_APPEND, 0666);
	if (create_context())
		return NULL;
	return (void *)ctx;
}

int SDL_GL_MakeCurrent(void *win, void *c)
{
	if (!real_make)
		real_make = dlsym(RTLD_NEXT, "SDL_GL_MakeCurrent");
	if (!dpy || !c)
		return real_make ? real_make(win, c) : -1;
	if (surf != EGL_NO_SURFACE)
		return eglMakeCurrent(dpy, surf, surf, (EGLContext)c) ? 0 : -1;
	return eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE,
			      (EGLContext)c) ? 0 : -1;
}

void SDL_GL_SwapWindow(void *win)
{
	(void)win;
	publish_frame();
	glFlush();
}

void SDL_GL_GetDrawableSize(void *win, int *w, int *h)
{
	(void)win;
	if (w)
		*w = fw;
	if (h)
		*h = fh;
}

void SDL_GL_GetWindowSize(void *win, int *w, int *h)
{
	SDL_GL_GetDrawableSize(win, w, h);
}

void *SDL_GL_GetCurrentContext(void)
{
	return (void *)ctx;
}

void SDL_GL_DeleteContext(void *c)
{
	(void)c;
}

/*
 * GZDoom loads every GL entry point through SDL_GL_GetProcAddress.  Return
 * the framebuffer is intercepted so the default framebuffer of the
 * surfaceless desktop context is the shim FBO; everything else passes
 * straight through.
 */
void *SDL_GL_GetProcAddress(const char *name)
{
	if (!real_getproc)
		real_getproc = dlsym(RTLD_NEXT, "SDL_GL_GetProcAddress");
	if (name) {
		if (!strcmp(name, "glBindFramebuffer"))
			return (void *)wrap_bind_framebuffer;
		if (!strcmp(name, "glBindFramebufferEXT"))
			return (void *)wrap_bind_framebuffer_ext;
		if (!strcmp(name, "glGetIntegerv"))
			return (void *)wrap_get_integerv;
	}
	if (real_getproc)
		return real_getproc(name);
	return dlsym(RTLD_DEFAULT, name);
}
