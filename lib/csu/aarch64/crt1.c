#include <sys/cdefs.h>
#include <machine/tls.h>
#include <elf.h>
#include <stdlib.h>

#include "libc_private.h"
#include "initfini.c"
#include "crtbrand.c"

#ifdef GCRT
extern void _mcleanup(void);
extern void monstartup(void *, void *);
extern int eprol, etext;
#endif

/* Preserve the incoming stack pointer before the C prologue. */
__asm__(".text\n"
    ".globl _start\n"
    ".type _start,%function\n"
    "_start:\n"
    "mov x29, xzr\n"
    "mov x30, xzr\n"
    "mov x0, sp\n"
    "b __start\n"
    ".size _start, .-_start");

void __start(long *, void (*)(void)) __dead2 __dso_hidden;

void
__start(long *stack, void (*cleanup)(void))
{
	int argc = *stack;
	char **argv = (char **)(stack + 1);
	char **env = argv + argc + 1;

	handle_argv(argc, argv, env);
	_init_tls();
	_rtld_call_init();
	if (&_DYNAMIC != NULL)
		atexit(cleanup);
#ifdef GCRT
	atexit(_mcleanup);
	monstartup(&eprol, &etext);
#endif
	handle_static_init(argc, argv, env);
#ifdef GCRT
	__asm__("eprol:");
#endif
	exit(main(argc, argv, env));
}
