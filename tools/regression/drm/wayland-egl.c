/* Report the renderer of an EGL client on the current Wayland display. */
#include <stdio.h>
#include <wayland-client.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>

int
main(void)
{
	const EGLint config_attrs[] = {
		EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT,
		EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_NONE
	};
	const EGLint context_attrs[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
	struct wl_display *wl;
	EGLDisplay dpy;
	EGLContext ctx = EGL_NO_CONTEXT;
	EGLConfig config;
	EGLint major, minor, count;
	int ret = 1;

	wl = wl_display_connect(NULL);
	if (!wl) {
		fprintf(stderr, "Cannot connect to the Wayland display\n");
		return 1;
	}
	dpy = eglGetPlatformDisplay(EGL_PLATFORM_WAYLAND_KHR, wl, NULL);
	if (dpy == EGL_NO_DISPLAY || !eglInitialize(dpy, &major, &minor))
		goto out;
	if (!eglChooseConfig(dpy, config_attrs, &config, 1, &count) || !count)
		goto out;
	ctx = eglCreateContext(dpy, config, EGL_NO_CONTEXT, context_attrs);
	if (ctx == EGL_NO_CONTEXT ||
	    !eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx))
		goto out;
	printf("Wayland EGL %d.%d, renderer=%s, version=%s\n", major, minor,
	    glGetString(GL_RENDERER), glGetString(GL_VERSION));
	eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
	ret = 0;
out:
	if (ret)
		fprintf(stderr, "Wayland EGL failed (0x%x)\n", eglGetError());
	if (ctx != EGL_NO_CONTEXT)
		eglDestroyContext(dpy, ctx);
	if (dpy != EGL_NO_DISPLAY)
		eglTerminate(dpy);
	wl_display_disconnect(wl);
	return ret;
}
