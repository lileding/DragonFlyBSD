#ifndef DFLY_BOOTSTRAP_PWCACHE_H
#define DFLY_BOOTSTRAP_PWCACHE_H

#include <sys/types.h>
#include <grp.h>
#include <pwd.h>

/* Darwin declares these lookups with mutable return values. */
#define user_from_uid	dfly_user_from_uid
#define group_from_gid	dfly_group_from_gid
#define _DIAGASSERT	assert

const char *user_from_uid(uid_t, int);
const char *group_from_gid(gid_t, int);
int uid_from_user(const char *, uid_t *);
int gid_from_group(const char *, gid_t *);
int pwcache_userdb(int (*)(int), void (*)(void),
    struct passwd *(*)(const char *), struct passwd *(*)(uid_t));
int pwcache_groupdb(int (*)(int), void (*)(void),
    struct group *(*)(const char *), struct group *(*)(gid_t));

#endif
