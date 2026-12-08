#ifndef DFLY_BOOTSTRAP_DARWIN_H
#define DFLY_BOOTSTRAP_DARWIN_H

#ifndef __ASSEMBLER__
#include <sys/cdefs.h>

#ifndef __aligned
#define __aligned(n)	__attribute__((__aligned__(n)))
#endif

/* Darwin's qualifier cast expands to pragmas inside expressions on GCC. */
#undef __DECONST
#define __DECONST(type, var)	((type)(__UINTPTR_TYPE__)(const void *)(var))

#ifndef NELEM
#define NELEM(array)	(sizeof(array) / sizeof((array)[0]))
#endif

#define st_atim		st_atimespec
#define st_mtim		st_mtimespec
#define st_ctim		st_ctimespec
#endif

#endif
