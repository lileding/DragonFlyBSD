#include <sys/types.h>

static __inline uintptr_t
_libc_get_static_tls_base(size_t offset)
{
	return (uintptr_t)__builtin_thread_pointer() + offset;
}
