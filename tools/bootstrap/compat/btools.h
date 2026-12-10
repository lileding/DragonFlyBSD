#ifndef DFLY_BOOTSTRAP_BTOOLS_H
#define DFLY_BOOTSTRAP_BTOOLS_H

#ifndef __ASSEMBLER__
#include <sys/cdefs.h>
#include <sys/fcntl.h>

#ifndef __printflike
#define __printflike(fmt, args) __attribute__((__format__(__printf__, fmt, args)))
#endif

#ifndef __aligned
#define __aligned(n)	__attribute__((__aligned__(n)))
#endif

#ifndef __packed
#define __packed	__attribute__((__packed__))
#endif
#ifndef __always_inline
#define __always_inline	__inline __attribute__((__always_inline__))
#endif

#ifndef NELEM
#define NELEM(array)	(sizeof(array) / sizeof((array)[0]))
#endif

#ifndef roundup2
#define roundup2(x, y)	(((x) + ((y) - 1)) & ~((y) - 1))
#endif

#ifndef _PATH_CP
#define _PATH_CP	"/bin/cp"
#endif
#define sys_nsig	NSIG
#define eaccess(path, mode)	faccessat(AT_FDCWD, (path), (mode), AT_EACCESS)

#endif

#endif
