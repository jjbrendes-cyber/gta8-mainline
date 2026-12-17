/*
 * gpu-proof: render-node based proof that Mesa/panfrost drives the Mali-G52.
 *
 *  1. open /dev/dri/renderD128 (or argv[1]), GBM device, EGL on GBM platform,
 *     surfaceless GLES context, render into an FBO (no window system needed).
 *  2. print GL_VENDOR/RENDERER/VERSION; fail loudly if it is llvmpipe/softpipe.
 *  3. pixel test: clear blue, draw a solid red triangle, glReadPixels center
 *     and corner and compare.
 *  4. benchmark: 100 frames of a Mandelbrot fragment shader + RGB triangle at
 *     the framebuffer size, print fps.
 *  5. copy the last frame to /dev/fb0 (simpledrm fbdev) so a human sees it.
 *
 * Exit code 0 = GPU path verified (renderer is not software, pixels correct).
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <fcntl.h>
#include <unistd.h>
#include <time.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <linux/fb.h>
#include <gbm.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>

#define P(...) do { printf(__VA_ARGS__); fflush(stdout); } while (0)

static double now(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

static GLuint shader(GLenum type, const char *src)
{
	GLuint s = glCreateShader(type);
	GLint ok = 0;
	glShaderSource(s, 1, &src, NULL);
	glCompileShader(s);
	glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
	if (!ok) {
		char log[1024] = "";
		glGetShaderInfoLog(s, sizeof log, NULL, log);
		P("shader compile failed: %s\n", log);
		exit(10);
	}
	return s;
}

static GLuint program(const char *vs, const char *fs)
{
	GLuint p = glCreateProgram();
	GLint ok = 0;
	glAttachShader(p, shader(GL_VERTEX_SHADER, vs));
	glAttachShader(p, shader(GL_FRAGMENT_SHADER, fs));
	glBindAttribLocation(p, 0, "pos");
	glBindAttribLocation(p, 1, "col");
	glLinkProgram(p);
	glGetProgramiv(p, GL_LINK_STATUS, &ok);
	if (!ok) {
		char log[1024] = "";
		glGetProgramInfoLog(p, sizeof log, NULL, log);
		P("link failed: %s\n", log);
		exit(11);
	}
	return p;
}

static const char *vs_tri =
	"attribute vec2 pos; attribute vec3 col; varying vec3 v;\n"
	"void main(){ v = col; gl_Position = vec4(pos, 0.0, 1.0); }\n";
static const char *fs_tri =
	"precision mediump float; varying vec3 v;\n"
	"void main(){ gl_FragColor = vec4(v, 1.0); }\n";
static const char *vs_full =
	"attribute vec2 pos; varying vec2 uv;\n"
	"void main(){ uv = pos; gl_Position = vec4(pos, 0.0, 1.0); }\n";
static const char *fs_mandel =
	"precision highp float; varying vec2 uv; uniform float t; uniform vec2 aspect;\n"
	"void main(){\n"
	"  vec2 c = vec2(-0.745, 0.11) + uv * aspect * (1.6 / (1.0 + t));\n"
	"  vec2 z = vec2(0.0); float n = 0.0;\n"
	"  for (int i = 0; i < 96; i++) {\n"
	"    z = vec2(z.x*z.x - z.y*z.y, 2.0*z.x*z.y) + c;\n"
	"    if (dot(z,z) > 16.0) break; n += 1.0; }\n"
	"  float k = n / 96.0;\n"
	"  gl_FragColor = vec4(0.5+0.5*cos(6.28*(k+vec3(0.0,0.33,0.67))) * step(k, 0.999), 1.0);\n"
	"}\n";

static int near(const uint8_t *px, int r, int g, int b)
{
	return abs(px[0] - r) < 8 && abs(px[1] - g) < 8 && abs(px[2] - b) < 8;
}

int main(int argc, char **argv)
{
	const char *node = argc > 1 ? argv[1] : "/dev/dri/renderD128";
	const char *fbdev = getenv("GPU_PROOF_FB") ? getenv("GPU_PROOF_FB") : "/dev/fb0";
	int W = 1200, H = 1920, fails = 0;
	int fbfd = -1;
	struct fb_var_screeninfo var;
	struct fb_fix_screeninfo fix;

	fbfd = open(fbdev, O_RDWR);
	if (fbfd >= 0 && !ioctl(fbfd, FBIOGET_VSCREENINFO, &var) &&
	    !ioctl(fbfd, FBIOGET_FSCREENINFO, &fix)) {
		W = var.xres;
		H = var.yres;
		P("fb: %s %dx%d bpp=%d stride=%d\n", fbdev, W, H, var.bits_per_pixel, fix.line_length);
	} else {
		P("fb: %s unavailable, rendering %dx%d offscreen only\n", fbdev, W, H);
		if (fbfd >= 0) close(fbfd);
		fbfd = -1;
	}

	struct gbm_device *gbm = NULL;
	EGLDisplay dpy;
	if (getenv("GPU_PROOF_SURFACELESS")) {	/* host/qemu self-test only (llvmpipe) */
		dpy = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, EGL_DEFAULT_DISPLAY, NULL);
	} else {
		int fd = open(node, O_RDWR | O_CLOEXEC);
		if (fd < 0) { P("FAIL open %s\n", node); return 2; }
		gbm = gbm_create_device(fd);
		if (!gbm) { P("FAIL gbm_create_device\n"); return 3; }
		P("gbm backend: %s\n", gbm_device_get_backend_name(gbm));
		dpy = eglGetPlatformDisplay(EGL_PLATFORM_GBM_KHR, gbm, NULL);
	}
	EGLint maj, min;
	if (dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, &maj, &min)) {
		P("FAIL eglInitialize 0x%x\n", eglGetError());
		return 4;
	}
	P("EGL %d.%d vendor=%s version=%s\n", maj, min,
	  eglQueryString(dpy, EGL_VENDOR), eglQueryString(dpy, EGL_VERSION));
	eglBindAPI(EGL_OPENGL_ES_API);
	static const EGLint cfg_attr[] = { EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
		EGL_SURFACE_TYPE, 0, EGL_NONE };
	EGLConfig cfg = NULL;
	EGLint ncfg = 0;
	eglChooseConfig(dpy, cfg_attr, &cfg, 1, &ncfg);
	static const EGLint ctx_attr[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
	EGLContext ctx = eglCreateContext(dpy, ncfg ? cfg : NULL, EGL_NO_CONTEXT, ctx_attr);
	if (ctx == EGL_NO_CONTEXT || !eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx)) {
		P("FAIL context/makecurrent 0x%x\n", eglGetError());
		return 5;
	}
	const char *rend = (const char *)glGetString(GL_RENDERER);
	P("GL_VENDOR=%s\n", glGetString(GL_VENDOR));
	P("GL_RENDERER=%s\n", rend);
	P("GL_VERSION=%s\n", glGetString(GL_VERSION));
	P("GLSL=%s\n", glGetString(GL_SHADING_LANGUAGE_VERSION));
	if (!rend || strstr(rend, "llvmpipe") || strstr(rend, "softpipe") || !strstr(rend, "Mali")) {
		P("FAIL renderer is not the Mali GPU\n");
		fails++;
	}

	/* offscreen target */
	GLuint fbo, tex;
	glGenTextures(1, &tex);
	glBindTexture(GL_TEXTURE_2D, tex);
	glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, W, H, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
	glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
	glGenFramebuffers(1, &fbo);
	glBindFramebuffer(GL_FRAMEBUFFER, fbo);
	glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
	GLenum st = glCheckFramebufferStatus(GL_FRAMEBUFFER);
	if (st != GL_FRAMEBUFFER_COMPLETE) { P("FAIL fbo status 0x%x\n", st); return 6; }
	glViewport(0, 0, W, H);

	GLuint ptri = program(vs_tri, fs_tri);
	GLuint pman = program(vs_full, fs_mandel);
	GLint ut = glGetUniformLocation(pman, "t"), ua = glGetUniformLocation(pman, "aspect");

	/* 1) pixel correctness test */
	static const GLfloat red_tri[] = { -0.8f, -0.8f, 1, 0, 0,  0.8f, -0.8f, 1, 0, 0,  0.0f, 0.8f, 1, 0, 0 };
	glClearColor(0, 0, 1, 1);
	glClear(GL_COLOR_BUFFER_BIT);
	glUseProgram(ptri);
	glEnableVertexAttribArray(0);
	glEnableVertexAttribArray(1);
	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 20, red_tri);
	glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 20, red_tri + 2);
	glDrawArrays(GL_TRIANGLES, 0, 3);
	uint8_t c[4] = {0}, k[4] = {0};
	glReadPixels(W / 2, H / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, c);
	glReadPixels(2, H - 3, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, k);
	int ok1 = near(c, 255, 0, 0), ok2 = near(k, 0, 0, 255);
	P("pixel center=%d,%d,%d (want 255,0,0) %s; corner=%d,%d,%d (want 0,0,255) %s\n",
	  c[0], c[1], c[2], ok1 ? "OK" : "BAD", k[0], k[1], k[2], ok2 ? "OK" : "BAD");
	if (!ok1 || !ok2) fails++;

	/* 2) benchmark: mandelbrot zoom + RGB triangle, 100 frames */
	static const GLfloat quad[] = { -1, -1, 1, -1, -1, 1, 1, 1 };
	static const GLfloat rgb_tri[] = { -0.6f, -0.35f, 1, 0, 0,  0.6f, -0.35f, 0, 1, 0,  0.0f, 0.35f, 0, 0, 1 };
	double t0 = now();
	int frames = 100;
	for (int i = 0; i < frames; i++) {
		glUseProgram(pman);
		glUniform1f(ut, i * 0.05f);
		glUniform2f(ua, 1.0f, (float)H / W);
		glDisableVertexAttribArray(1);
		glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, quad);
		glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
		glUseProgram(ptri);
		glEnableVertexAttribArray(1);
		glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 20, rgb_tri);
		glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, 20, rgb_tri + 2);
		glDrawArrays(GL_TRIANGLES, 0, 3);
		glFinish();
	}
	double dt = now() - t0;
	P("bench: %d frames %dx%d (96-iter mandelbrot + triangle) in %.3f s = %.1f fps (%.1f Mpix/s)\n",
	  frames, W, H, dt, frames / dt, frames * (double)W * H / dt / 1e6);
	GLenum err = glGetError();
	if (err) { P("FAIL glGetError 0x%x\n", err); fails++; }

	/* 3) show it: copy last frame to the framebuffer */
	uint8_t *img = malloc((size_t)W * H * 4);
	double r0 = now();
	glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, img);
	P("readback %dx%d: %.1f ms\n", W, H, (now() - r0) * 1e3);
	glReadPixels(W / 2, H / 2, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, c);
	P("final center pixel=%d,%d,%d\n", c[0], c[1], c[2]);
	if (fbfd >= 0 && var.bits_per_pixel == 32) {
		size_t len = (size_t)fix.line_length * var.yres_virtual;
		uint8_t *fb = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fbfd, 0);
		if (fb != MAP_FAILED) {
			int ro = var.red.offset / 8, go = var.green.offset / 8, bo = var.blue.offset / 8;
			for (int y = 0; y < H; y++) {
				const uint8_t *s = img + (size_t)(H - 1 - y) * W * 4; /* GL is bottom-up */
				uint8_t *d = fb + (size_t)(y + var.yoffset) * fix.line_length;
				for (int x = 0; x < W; x++, s += 4, d += 4) {
					d[ro] = s[0]; d[go] = s[1]; d[bo] = s[2];
					d[6 - ro - go - bo] = 0xff;
				}
			}
			msync(fb, len, MS_SYNC);
			munmap(fb, len);
			P("copied GPU frame to %s\n", fbdev);
		} else {
			P("mmap %s failed\n", fbdev);
		}
	}
	P("RESULT: %s (renderer=%s)\n", fails ? "FAIL" : "PASS - GPU rendering verified", rend);
	eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	eglTerminate(dpy);
	if (gbm) gbm_device_destroy(gbm);
	return fails ? 1 : 0;
}
