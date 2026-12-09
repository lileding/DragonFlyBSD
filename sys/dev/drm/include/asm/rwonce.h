/* Public domain. */

#ifndef _ASM_RWONCE_H
#define _ASM_RWONCE_H

#ifdef __DragonFly__
#include <linux/compiler.h>
#else
#include <sys/atomic.h>	/* for READ_ONCE/WRITE_ONCE */
#endif

#endif
