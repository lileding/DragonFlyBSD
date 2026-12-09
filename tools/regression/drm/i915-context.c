/* Exercise Mesa ANV's render-engine context chain on a Tiger Lake render node. */
#include <sys/types.h>
#include <sys/ioctl.h>
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <i915_drm.h>

#define CALL(cmd, arg) do {						\
	if (ioctl(fd, DRM_IOCTL_I915_GEM_##cmd, &(arg)) < 0) {		\
		int err = errno;					\
		fprintf(stderr, #cmd " errno=%d %s\n", err, strerror(err)); \
		return 1;						\
	}								\
} while (0)

int
main(int argc, char **argv)
{
	I915_DEFINE_CONTEXT_PARAM_ENGINES(map, 1) = {
		.engines = {{ I915_ENGINE_CLASS_RENDER, 0 }},
	};
	struct drm_i915_gem_vm_control vm = {0};
	struct drm_i915_gem_context_create_ext_setparam params[3] = {0};
	struct drm_i915_gem_context_create_ext create = {
		.flags = I915_CONTEXT_CREATE_FLAGS_USE_EXTENSIONS,
		.extensions = (uintptr_t)params,
	};
	struct drm_i915_gem_context_param get = {
		.param = I915_CONTEXT_PARAM_RECOVERABLE,
	};
	struct drm_i915_gem_context_destroy destroy = {0};
	int fd;

	if (argc != 2)
		return 1;
	setbuf(stdout, NULL);
	fd = open(argv[1], O_RDWR);
	if (fd < 0) {
		perror(argv[1]);
		return 1;
	}
	CALL(VM_CREATE, vm);
	printf("VM id=%u\n", vm.vm_id);
	for (int i = 0; i < 3; i++) {
		params[i].base.name = I915_CONTEXT_CREATE_EXT_SETPARAM;
		if (i < 2)
			params[i].base.next_extension = (uintptr_t)&params[i+1];
	}
	params[0].param.param = I915_CONTEXT_PARAM_ENGINES;
	params[0].param.size = sizeof(map);
	params[0].param.value = (uintptr_t)&map;
	params[1].param.param = I915_CONTEXT_PARAM_RECOVERABLE;
	params[2].param.param = I915_CONTEXT_PARAM_VM;
	params[2].param.value = vm.vm_id;
	CALL(CONTEXT_CREATE_EXT, create);
	printf("Render context id=%u\n", create.ctx_id);
	get.ctx_id = create.ctx_id;
	CALL(CONTEXT_GETPARAM, get);
	destroy.ctx_id = create.ctx_id;
	CALL(CONTEXT_DESTROY, destroy);
	CALL(VM_DESTROY, vm);
	close(fd);
	if (!create.ctx_id || get.value != 0)
		return 1;
	puts("Intel context PASS engine, recoverability and VM");
	return 0;
}
