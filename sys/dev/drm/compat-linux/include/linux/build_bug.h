/* Public domain. */

#ifndef _LINUX_BUILD_BUG_H
#define _LINUX_BUILD_BUG_H

#include <linux/bug.h>

#ifndef static_assert
#define static_assert(cond, ...) _Static_assert(cond, #cond)
#endif

#endif
