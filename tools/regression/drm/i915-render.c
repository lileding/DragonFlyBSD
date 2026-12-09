/* Offscreen GLES smoke test. No display server or DRM master required. */
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <gbm.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { \
	fprintf(stderr, "FAIL %s (EGL %#x, GL %#x)\n", #expr, eglGetError(), glGetError()); \
	exit(1); } } while (0)

static GLuint
shader(GLenum type, const char *source)
{
	GLuint s = glCreateShader(type);
	GLint ok;

	glShaderSource(s, 1, &source, NULL);
	glCompileShader(s);
	glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
	CHECK(ok);
	return s;
}

int
main(int argc, char **argv)
{
	const EGLint attrs[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
	const EGLint cfg[] = { EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
	    EGL_SURFACE_TYPE, 0, EGL_NONE };
	const GLfloat vertices[] = { -1, -1, 1, -1, 0, 1 };
	struct gbm_device *gbm = NULL;
	EGLDisplay d;
	EGLConfig config;
	EGLContext ctx;
	EGLint n;
	GLint ok;
	GLuint fb, rb, program, vs, fs;
	GLubyte center[4], corner[4];
	const char *renderer;
	int fd = -1, software = argc == 2 && !strcmp(argv[1], "--software-test");

	setbuf(stdout, NULL);
	CHECK(argc == 2);
	if (software) {
		d = eglGetPlatformDisplay(EGL_PLATFORM_SURFACELESS_MESA, NULL, NULL);
	} else {
		fd = open(argv[1], O_RDWR);
		if (fd < 0) {
			perror(argv[1]);
			return 1;
		}
		gbm = gbm_create_device(fd);
		CHECK(gbm);
		d = eglGetPlatformDisplay(EGL_PLATFORM_GBM_KHR, gbm, NULL);
	}
	CHECK(d != EGL_NO_DISPLAY && eglInitialize(d, NULL, NULL));
	CHECK(eglChooseConfig(d, cfg, &config, 1, &n) && n == 1);
	ctx = eglCreateContext(d, config, EGL_NO_CONTEXT, attrs);
	CHECK(ctx != EGL_NO_CONTEXT);
	CHECK(eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx));
	renderer = (const char *)glGetString(GL_RENDERER);
	CHECK(renderer);
	printf("GL_RENDERER=%s\n", renderer);
	if (!software)
		CHECK(strstr(renderer, "Intel") && !strstr(renderer, "llvmpipe"));

	glGenFramebuffers(1, &fb);
	glBindFramebuffer(GL_FRAMEBUFFER, fb);
	glGenRenderbuffers(1, &rb);
	glBindRenderbuffer(GL_RENDERBUFFER, rb);
	glRenderbufferStorage(GL_RENDERBUFFER, GL_RGBA4, 64, 64);
	glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_RENDERBUFFER, rb);
	CHECK(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE);
	vs = shader(GL_VERTEX_SHADER, "attribute vec2 p; void main(){gl_Position=vec4(p,0.,1.);}");
	fs = shader(GL_FRAGMENT_SHADER, "void main(){gl_FragColor=vec4(1.,0.,0.,1.);}");
	program = glCreateProgram();
	glAttachShader(program, vs);
	glAttachShader(program, fs);
	glBindAttribLocation(program, 0, "p");
	glLinkProgram(program);
	glGetProgramiv(program, GL_LINK_STATUS, &ok);
	CHECK(ok);
	glUseProgram(program);
	glViewport(0, 0, 64, 64);
	glClearColor(0, 0, 1, 1);
	glClear(GL_COLOR_BUFFER_BIT);
	glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, vertices);
	glEnableVertexAttribArray(0);
	glDrawArrays(GL_TRIANGLES, 0, 3);
	glReadPixels(32, 32, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, center);
	glReadPixels(1, 62, 1, 1, GL_RGBA, GL_UNSIGNED_BYTE, corner);
	CHECK(glGetError() == GL_NO_ERROR);
	CHECK(center[0] == 255 && center[1] == 0 && center[2] == 0);
	CHECK(corner[0] == 0 && corner[1] == 0 && corner[2] == 255);
	eglMakeCurrent(d, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	eglDestroyContext(d, ctx);
	eglTerminate(d);
	if (gbm) {
		gbm_device_destroy(gbm);
		close(fd);
	}
	puts(software ? "Software self-test passed" : "Intel GLES PASS triangle and background readback");
	return 0;
}
