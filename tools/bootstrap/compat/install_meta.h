#ifndef DFLY_INSTALL_META_H
#define DFLY_INSTALL_META_H

#include <sys/xattr.h>
#include <stdint.h>

#define INSTALL_ATTR "org.dragonflybsd.install.v1"

struct install_meta {
	uint32_t uid, gid, mode, flags;
};

#endif
