#ifndef DFLY_INSTALL_META_H
#define DFLY_INSTALL_META_H

#include <sys/stat.h>
#include <sys/xattr.h>
#include <err.h>
#include <errno.h>
#include <stdint.h>
#include <stdlib.h>
#include <unistd.h>

#define INSTALL_METADATA (getenv("DFLY_INSTALL_META") != NULL)
#ifdef __linux__
#define INSTALL_ATTR "user.org.dragonflybsd.install.v1"
#define strtofflags string_to_flags
int string_to_flags(char **, unsigned long *, unsigned long *);
#else
#define INSTALL_ATTR "org.dragonflybsd.install.v1"
#endif

struct install_meta {
	uint32_t uid, gid, mode, flags;
};

/* Keep privileged bits and target IDs off the host filesystem. */
static inline void
record_install(const char *path, int fd, uid_t uid, gid_t gid, mode_t mode,
    unsigned long flags)
{
	struct install_meta meta = {
		uid == (uid_t)-1 ? 0 : uid, gid == (gid_t)-1 ? 0 : gid,
		mode, flags
	};
	int error;

	if (fd != -1 && fchmod(fd, 0600))
		err(1, "%s: chmod", path);
#ifdef __linux__
	if (fd == -1)
		error = lsetxattr(path, INSTALL_ATTR, &meta, sizeof(meta), 0);
	else
		error = fsetxattr(fd, INSTALL_ATTR, &meta, sizeof(meta), 0);
#else
	if (fd == -1)
		error = setxattr(path, INSTALL_ATTR, &meta, sizeof(meta), 0,
		    XATTR_NOFOLLOW);
	else
		error = fsetxattr(fd, INSTALL_ATTR, &meta, sizeof(meta), 0, 0);
#endif
	if (error)
		err(1, "%s: record install metadata", path);
}

static inline uint32_t
read_install(const char *path, struct stat *st)
{
	struct install_meta meta;
	ssize_t size;

	st->st_uid = st->st_gid = 0;
	if (S_ISLNK(st->st_mode))
		return 0;
#ifdef __linux__
	size = lgetxattr(path, INSTALL_ATTR, &meta, sizeof(meta));
	if (size == -1 && errno == ENODATA)
		return 0;
#else
	size = getxattr(path, INSTALL_ATTR, &meta, sizeof(meta), 0, XATTR_NOFOLLOW);
	if (size == -1 && errno == ENOATTR)
		return 0;
#endif
	if (size == -1)
		err(1, "%s: getxattr", path);
	if (size != sizeof(meta))
		errx(1, "%s: invalid install metadata", path);
	st->st_uid = meta.uid;
	st->st_gid = meta.gid;
	st->st_mode = (st->st_mode & S_IFMT) | (meta.mode & ALLPERMS);
	return meta.flags;
}
#endif
