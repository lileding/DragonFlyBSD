/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * DragonFly jailfs: per-mount views, unified vnode cache, and open state.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/jailns.h>
#include <sys/dirent.h>
#include <sys/event.h>
#include <sys/file.h>
#include <sys/filedesc.h>
#include <sys/kernel.h>
#include <sys/lock.h>
#include <sys/malloc.h>
#include <sys/mount.h>
#include <sys/namecache.h>
#include <sys/nlookup.h>
#include <sys/proc.h>
#include <sys/sbuf.h>
#include <sys/spinlock2.h>
#include <sys/tree.h>
#include <sys/ucred.h>
#include <sys/uio.h>
#include <sys/vnode.h>

#include <machine/atomic.h>

#include "jailfs.h"

#define JAILFS_ROOT_INODE	2
#define JAILFS_SLOT_DIR		0
#define JAILFS_SLOT_ALL		(-1)
#define JAILFS_CTRL_SLOT(idx)	((u_int)((idx) + 1))
#define JAILFS_SLOT_CTRL(slot)	((u_int)((slot) - 1))
#define JAILFS_SLOT_COUNT	(1 + JAILFS_CTRL_COUNT)
#define JAILFS_ENTRY_CTRLS	2
#define JAILFS_ENTRY_CHILDREN	(JAILFS_ENTRY_CTRLS + JAILFS_CTRL_COUNT)
#define JAILFS_READDIR_BATCH	16

struct jailfs_open;

struct jailfs_entry {
	RB_ENTRY(jailfs_entry)	 entry;
	struct jailfs_mount	*mount;
	struct jail_ns		*ns;		/* held */
	uint64_t		 ns_id;
	u_int			 slot;		/* 0: dir, 1..N: ctrl + 1 */
	struct vnode		*vnode;		/* entry_spin */
	LIST_HEAD(, jailfs_open) opens;		/* entry_spin */
};

struct jailfs_held {
	struct vnode		*vnode;
	struct jailfs_mount	*mount;
	bool			 dir;
};

struct jailfs_dirent {
	ino_t			 inode;
	uint8_t			 type;
	uint8_t			 namelen;
	off_t			 next_offset;
	char			 name[NAME_MAX + 1];
};

struct jailfs_open {
	LIST_ENTRY(jailfs_open)	 link;		/* entry_spin */
	struct lock		 lock;
	struct jail_ns		*ns;		/* held */
	u_int			 index;
	uint64_t		 open_gen;	/* static ctrl gen at open */
	struct sbuf		*rsbuf;		/* finished load snapshot */
	char			*wbuf;
	size_t			 wlen;
	size_t			 wcap;
	bool			 dirty;
	struct jail_ns		*wns;		/* held; writer ns intersection */
	struct ucred		*wcred;		/* held */
	pid_t			 wpid;
	uint64_t		 wforkid;
};

static struct lock jailfs_mounts_lock =
    LOCK_INITIALIZER("jailfsmnt", 0, 0);
static TAILQ_HEAD(, jailfs_mount) jailfs_mounts =
    TAILQ_HEAD_INITIALIZER(jailfs_mounts);
static uint64_t jailfs_next_mount_seq = 1;

static int
jailfs_entry_compare(struct jailfs_entry *left, struct jailfs_entry *right)
{
	if (left->ns_id != right->ns_id)
		return ((left->ns_id > right->ns_id) -
		    (left->ns_id < right->ns_id));
	return ((left->slot > right->slot) - (left->slot < right->slot));
}

RB_PROTOTYPE_STATIC(jailfs_entry_tree, jailfs_entry, entry,
    jailfs_entry_compare);
RB_GENERATE_STATIC(jailfs_entry_tree, jailfs_entry, entry,
    jailfs_entry_compare);

void
jailfs_vnode_finalize(struct vnode *vp)
{
	atomic_set_int(&vp->v_refcnt, VREF_FINALIZE);
}

static struct jailfs_entry *
jailfs_entry_find_locked(struct jailfs_mount *kmp, uint64_t ns_id, u_int slot)
{
	struct jailfs_entry key;

	key.ns_id = ns_id;
	key.slot = slot;
	return (RB_FIND(jailfs_entry_tree, &kmp->entries, &key));
}

static ino_t
jailfs_inode(const struct jail_ns *ns, u_int slot)
{
	return (JAILFS_ROOT_INODE + jailns_id(ns) * JAILFS_SLOT_COUNT + slot);
}

static u_int
jailfs_entry_attr_slot(const struct jailfs_entry *entry)
{
	if (entry->slot == JAILFS_SLOT_DIR)
		return (JAILNS_ATTR_DIR);
	return (jailfs_ctrl_attr_slot(JAILFS_SLOT_CTRL(entry->slot)));
}

static int
jailfs_vnode_get(struct jailfs_mount *kmp, struct jail_ns *ns, u_int slot,
    struct vnode **vpp)
{
	struct jailfs_entry *entry, *spare = NULL;
	struct vnode *vp;
	uint64_t ns_id = jailns_id(ns);
	int error;

	for (;;) {
		if (jailns_is_dead(ns)) {
			error = ENOENT;
			break;
		}
		spin_lock(&kmp->entry_spin);
		entry = jailfs_entry_find_locked(kmp, ns_id, slot);
		if (entry != NULL) {
			vp = entry->vnode;
			vhold(vp);
			spin_unlock(&kmp->entry_spin);
			if (vget(vp, LK_SHARED) == 0) {
				if (vp->v_data == entry &&
				    !jailns_is_dead(ns)) {
					vn_unlock(vp);
					vdrop(vp);
					*vpp = vp;
					error = 0;
					break;
				}
				vput(vp);
			}
			vdrop(vp);
			continue;
		}
		spin_unlock(&kmp->entry_spin);
		if (spare == NULL) {
			spare = kmalloc(sizeof(*spare), M_JAILFS,
			    M_WAITOK | M_ZERO);
			spare->mount = kmp;
			spare->ns = ns;
			spare->ns_id = ns_id;
			spare->slot = slot;
			LIST_INIT(&spare->opens);
			continue;
		}
		error = getnewvnode(VT_SYNTH, kmp->mount, &vp, 0, 0);
		if (error != 0)
			break;
		vp->v_type = slot == JAILFS_SLOT_DIR ? VDIR : VREG;
		spin_lock(&kmp->entry_spin);
		if (jailns_is_dead(ns)) {
			spin_unlock(&kmp->entry_spin);
			vp->v_type = VBAD;
			vx_put(vp);
			error = ENOENT;
			break;
		}
		if (jailfs_entry_find_locked(kmp, ns_id, slot) != NULL) {
			spin_unlock(&kmp->entry_spin);
			vp->v_type = VBAD;
			vx_put(vp);
			continue;
		}
		entry = spare;
		spare = NULL;
		jailns_hold(ns);
		entry->vnode = vp;
		RB_INSERT(jailfs_entry_tree, &kmp->entries, entry);
		vp->v_data = entry;
		spin_unlock(&kmp->entry_spin);
		vx_downgrade(vp);
		vn_unlock(vp);
		*vpp = vp;
		error = 0;
		break;
	}
	if (spare != NULL)
		kfree(spare, M_JAILFS);
	return (error);
}

int
jailfs_view_attach(struct jailfs_mount *kmp)
{
	struct vnode *vp;
	int error;

	spin_init(&kmp->entry_spin, "jfsent");
	RB_INIT(&kmp->entries);
	error = jailfs_vnode_get(kmp, kmp->view_root, JAILFS_SLOT_DIR, &vp);
	if (error != 0) {
		spin_uninit(&kmp->entry_spin);
		return (error);
	}
	vsetflags(vp, VROOT);
	kmp->root_vnode = vp;
	lockmgr(&jailfs_mounts_lock, LK_EXCLUSIVE);
	kmp->mount_seq = jailfs_next_mount_seq++;
	TAILQ_INSERT_TAIL(&jailfs_mounts, kmp, entry);
	lockmgr(&jailfs_mounts_lock, LK_RELEASE);
	return (0);
}

struct jailfs_path_cand {
	struct jail_ns	*view_root;
	struct nchandle	 mnton;
	struct nchandle	 mntpt;
	uint64_t	 seq;
	u_int		 depth;
	bool		 is_rdir;
	bool		 match;
};

static void
jailfs_path_cand_drop(struct jailfs_path_cand *cand)
{
	if (cand->mnton.ncp != NULL)
		cache_drop(&cand->mnton);
	if (cand->mntpt.ncp != NULL)
		cache_drop(&cand->mntpt);
	if (cand->view_root != NULL) {
		jailns_drop(cand->view_root);
		cand->view_root = NULL;
	}
}

/* Returns true if a should come after b (max-heap order for heapsort). */
static bool
jailfs_cand_worse(const struct jailfs_path_cand *a,
    const struct jailfs_path_cand *b)
{
	if (a->depth != b->depth)
		return (a->depth < b->depth);
	return (a->seq > b->seq);
}

static void
jailfs_cand_sift(struct jailfs_path_cand *cands, size_t n, size_t root)
{
	for (;;) {
		size_t left = root * 2 + 1;
		size_t best = root;

		if (left < n && jailfs_cand_worse(&cands[left], &cands[best]))
			best = left;
		if (left + 1 < n &&
		    jailfs_cand_worse(&cands[left + 1], &cands[best]))
			best = left + 1;
		if (best == root)
			break;
		{
			struct jailfs_path_cand tmp = cands[root];
			cands[root] = cands[best];
			cands[best] = tmp;
		}
		root = best;
	}
}

static void
jailfs_cand_heapsort(struct jailfs_path_cand *cands, size_t n)
{
	size_t i;

	if (n < 2)
		return;
	for (i = n / 2; i > 0; --i)
		jailfs_cand_sift(cands, n, i - 1);
	for (i = n - 1; i > 0; --i) {
		struct jailfs_path_cand tmp = cands[0];
		cands[0] = cands[i];
		cands[i] = tmp;
		jailfs_cand_sift(cands, i, 0);
	}
}

static bool
jailfs_path_accessible(const char *path, struct ucred *cred,
    struct nchandle *rdir, struct mount *want_mp, struct jail_ns *want_ns)
{
	struct nlookupdata nd;
	struct vnode *vp = NULL;
	struct jailfs_entry *entry;
	struct ucred *lcred = (cred != NULL) ? cred : curthread->td_ucred;
	bool ok = false;

	if (lcred == NULL || rdir == NULL || rdir->ncp == NULL)
		return (false);
	if (nlookup_init_root(&nd, path, UIO_SYSSPACE,
	    NLC_SHAREDLOCK | NLC_NFS_NOSOFTLINKTRAV, lcred, rdir, rdir) != 0)
		return (false);
	if (nlookup(&nd) == 0 &&
	    nd.nl_nch.mount == want_mp &&
	    cache_vref(&nd.nl_nch, nd.nl_cred, &vp) == 0) {
		if (vp->v_type == VDIR && vp->v_mount == want_mp &&
		    vp->v_data != NULL) {
			entry = vp->v_data;
			if (entry->slot == JAILFS_SLOT_DIR &&
			    entry->ns == want_ns)
				ok = true;
		}
		vrele(vp);
	}
	nlookup_done(&nd);
	return (ok);
}

int
jailfs_resolve_ns_path(struct jail_ns *ns, struct proc *caller,
    struct ucred *cred, char *buf, size_t bufsz)
{
	struct jailfs_path_cand *cands = NULL;
	struct jailfs_mount *kmp;
	struct nchandle rdir;
	char *relbuf = NULL;
	size_t cap = 0, want, count = 0, nmatch = 0, i;
	int error = ENOENT;

	if (ns == NULL || caller == NULL || bufsz == 0)
		return (ENOENT);
	bzero(&rdir, sizeof(rdir));
	lwkt_gettoken_shared(&caller->p_token);
	if (caller->p_fd != NULL) {
		struct filedesc *fdp = caller->p_fd;

		spin_lock_shared(&fdp->fd_spin);
		if (fdp->fd_nrdir.ncp != NULL)
			cache_copy(&fdp->fd_nrdir, &rdir);
		spin_unlock_shared(&fdp->fd_spin);
	}
	lwkt_reltoken(&caller->p_token);
	if (rdir.ncp == NULL)
		return (ENOENT);

	for (;;) {
		lockmgr(&jailfs_mounts_lock, LK_SHARED);
		want = 0;
		TAILQ_FOREACH(kmp, &jailfs_mounts, entry)
			++want;
		if (want == 0) {
			lockmgr(&jailfs_mounts_lock, LK_RELEASE);
			goto out;
		}
		if (want > cap) {
			lockmgr(&jailfs_mounts_lock, LK_RELEASE);
			if (want > (SIZE_MAX / sizeof(*cands)) - 4) {
				error = ENOMEM;
				goto out;
			}
			if (cands != NULL) {
				kfree(cands, M_JAILFS);
				cands = NULL;
			}
			cap = want + 4;
			cands = kmalloc(sizeof(*cands) * cap, M_JAILFS,
			    M_WAITOK | M_NULLOK);
			if (cands == NULL) {
				error = ENOMEM;
				goto out;
			}
			continue;
		}
		count = 0;
		TAILQ_FOREACH(kmp, &jailfs_mounts, entry) {
			struct mount *mp = kmp->mount;

			if ((mp->mnt_kern_flag &
			    (MNTK_UNMOUNT | MNTK_UNMOUNTF)) != 0 ||
			    mp->mnt_ncmountpt.ncp == NULL ||
			    mp->mnt_ncmounton.ncp == NULL)
				continue;
			cands[count].view_root = kmp->view_root;
			jailns_hold(kmp->view_root);
			bzero(&cands[count].mnton, sizeof(cands[count].mnton));
			bzero(&cands[count].mntpt, sizeof(cands[count].mntpt));
			cache_copy(&mp->mnt_ncmountpt, &cands[count].mntpt);
			cands[count].is_rdir =
			    (mp->mnt_ncmountpt.ncp == rdir.ncp &&
			    mp->mnt_ncmountpt.mount == rdir.mount);
			if (!cands[count].is_rdir)
				cache_copy(&mp->mnt_ncmounton,
				    &cands[count].mnton);
			cands[count].seq = kmp->mount_seq;
			cands[count].depth = 0;
			cands[count].match = false;
			++count;
		}
		lockmgr(&jailfs_mounts_lock, LK_RELEASE);
		break;
	}

	if (count == 0)
		goto out;
	jailns_lock_shared();
	if (!jailns_is_dead(ns)) {
		for (i = 0; i < count; ++i) {
			if (!jailns_is_dead(cands[i].view_root) &&
			    jailns_is_within(ns, cands[i].view_root)) {
				cands[i].depth =
				    jailns_depth_locked(cands[i].view_root);
				cands[i].match = true;
			}
		}
	}
	jailns_unlock();

	/* Compact matches and release non-matching mount refs immediately. */
	for (i = 0; i < count; ++i) {
		if (!cands[i].match) {
			jailfs_path_cand_drop(&cands[i]);
			continue;
		}
		if (nmatch != i)
			cands[nmatch] = cands[i];
		++nmatch;
	}
	count = nmatch;
	if (count == 0)
		goto out;

	/* Deepest view_root first; oldest mount (lowest seq) wins ties. */
	jailfs_cand_heapsort(cands, count);

	relbuf = kmalloc(MAXPATHLEN, M_JAILFS, M_WAITOK);
	for (i = 0; i < count; ++i) {
		char *mpath = NULL, *freepath = NULL;
		const char *base;
		size_t blen, rlen, outlen;

		if (cands[i].is_rdir) {
			base = "/";
		} else {
			if (cache_fullpath(caller, &cands[i].mnton, &rdir,
			    &mpath, &freepath, 0) != 0)
				continue;
			base = mpath;
		}
		if (jailns_relpath(ns, cands[i].view_root, relbuf,
		    MAXPATHLEN) != 0) {
			if (freepath != NULL)
				kfree(freepath, M_TEMP);
			continue;
		}
		blen = strlen(base);
		rlen = strlen(relbuf);
		if (blen == 1 && base[0] == '/' && rlen > 0) {
			outlen = rlen;
			if (outlen < bufsz)
				bcopy(relbuf, buf, rlen + 1);
		} else {
			outlen = blen + rlen;
			if (outlen < bufsz) {
				bcopy(base, buf, blen);
				bcopy(relbuf, buf + blen, rlen + 1);
			}
		}
		if (freepath != NULL)
			kfree(freepath, M_TEMP);
		if (outlen >= bufsz)
			continue;
		if (!jailns_vis_path_visible(curthread, buf, outlen,
		    JAILNS_VIS_R))
			continue;
		if (!jailfs_path_accessible(buf, cred, &rdir,
		    cands[i].mntpt.mount, ns))
			continue;
		error = 0;
		break;
	}
out:
	if (relbuf != NULL)
		kfree(relbuf, M_JAILFS);
	for (i = 0; i < count; ++i)
		jailfs_path_cand_drop(&cands[i]);
	if (cands != NULL)
		kfree(cands, M_JAILFS);
	cache_drop(&rdir);
	return (error);
}

void
jailfs_view_detach(struct jailfs_mount *kmp)
{
	lockmgr(&jailfs_mounts_lock, LK_EXCLUSIVE);
	TAILQ_REMOVE(&jailfs_mounts, kmp, entry);
	lockmgr(&jailfs_mounts_lock, LK_RELEASE);
	KKASSERT(RB_EMPTY(&kmp->entries));
	kmp->root_vnode = NULL;
	spin_uninit(&kmp->entry_spin);
}

static void
jailfs_views_names_appeared(void)
{
	struct jailfs_mount *kmp;

	lockmgr(&jailfs_mounts_lock, LK_SHARED);
	TAILQ_FOREACH(kmp, &jailfs_mounts, entry)
		atomic_add_int(&kmp->mount->mnt_namecache_gen, 1);
	lockmgr(&jailfs_mounts_lock, LK_RELEASE);
}

static struct jailfs_held *
jailfs_views_collect_vnodes(struct jail_ns *ns, int slot_filter, u_int *countp)
{
	struct jailfs_mount *kmp;
	struct jailfs_entry *entry;
	struct jailfs_held *held;
	uint64_t ns_id = jailns_id(ns);
	u_int nmounts = 0, count = 0, per_mount, slot, first, last;

	if (slot_filter == JAILFS_SLOT_ALL) {
		first = JAILFS_SLOT_DIR;
		last = JAILFS_CTRL_COUNT;
		per_mount = JAILFS_SLOT_COUNT;
	} else {
		first = (u_int)slot_filter;
		last = (u_int)slot_filter;
		per_mount = 1;
	}

	lockmgr(&jailfs_mounts_lock, LK_SHARED);
	TAILQ_FOREACH(kmp, &jailfs_mounts, entry)
		++nmounts;
	held = kmalloc(sizeof(*held) * (nmounts * per_mount + 1),
	    M_JAILFS, M_WAITOK);
	TAILQ_FOREACH(kmp, &jailfs_mounts, entry) {
		spin_lock(&kmp->entry_spin);
		for (slot = first; slot <= last; ++slot) {
			entry = jailfs_entry_find_locked(kmp, ns_id, slot);
			if (entry == NULL)
				continue;
			vhold(entry->vnode);
			held[count].vnode = entry->vnode;
			held[count].mount = kmp;
			held[count].dir = (slot == JAILFS_SLOT_DIR);
			++count;
		}
		spin_unlock(&kmp->entry_spin);
	}
	lockmgr(&jailfs_mounts_lock, LK_RELEASE);
	*countp = count;
	return (held);
}

static void
jailfs_views_invalidate(struct jail_ns *ns, int slot_filter,
    struct jailfs_mount *origin, int cinv_flags)
{
	struct jailfs_held *held;
	struct vnode *vp;
	u_int count, i;

	held = jailfs_views_collect_vnodes(ns, slot_filter, &count);
	for (i = 0; i < count; ++i) {
		vp = held[i].vnode;
		if (held[i].mount != origin &&
		    (slot_filter != JAILFS_SLOT_ALL || held[i].dir))
			cache_inval_vp(vp, cinv_flags);
		jailfs_vnode_finalize(vp);
		if (VREFCNT(vp) <= 0 && vget(vp, LK_SHARED) == 0)
			vput(vp);
		vdrop(vp);
	}
	kfree(held, M_JAILFS);
}

void
jailfs_ns_evicted(struct jail_ns *ns)
{
	jailfs_views_invalidate(ns, JAILFS_SLOT_ALL, NULL, CINV_DESTROY);
}

void
jailfs_ns_appeared(void)
{
	jailfs_views_names_appeared();
}

static void
jailfs_sync_dynamic_views(struct jail_ns *ns)
{
	bool has_exec, has_id;

	jailns_lock_shared();
	has_exec = !jailns_is_dead(ns) && jailns_exec_present(ns);
	has_id = !jailns_is_dead(ns) && jailns_id_present(ns);
	jailns_unlock();
	if (has_exec || has_id)
		jailfs_views_names_appeared();
	if (!has_exec)
		jailfs_views_invalidate(ns,
		    (int)JAILFS_CTRL_SLOT(JAILFS_CTRL_EXEC), NULL, 0);
	if (!has_id)
		jailfs_views_invalidate(ns,
		    (int)JAILFS_CTRL_SLOT(JAILFS_CTRL_ID), NULL, 0);
}

ino_t
jailfs_entry_inode(const struct jailfs_entry *entry)
{
	return (jailfs_inode(entry->ns, entry->slot));
}

int
jailfs_entry_getattr(struct jailfs_entry *entry, struct jailns_attr *attrp)
{
	return (jailns_getattr(entry->ns, jailfs_entry_attr_slot(entry),
	    attrp));
}

int
jailfs_entry_setattr(struct jailfs_entry *entry, struct vnode *vp, uid_t uid,
    gid_t gid, mode_t mode, struct ucred *cred)
{
	return (jailns_setattr(entry->ns, jailfs_entry_attr_slot(entry), vp,
	    uid, gid, mode, cred));
}

bool
jailfs_entry_is_dead(const struct jailfs_entry *entry)
{
	return (jailns_is_dead(entry->ns));
}

bool
jailfs_entry_is_readonly(const struct jailfs_entry *entry)
{
	if (entry->slot == JAILFS_SLOT_DIR)
		return (false);
	return (jailfs_ctrl_is_static(JAILFS_SLOT_CTRL(entry->slot)) &&
	    jailns_is_sealed(entry->ns));
}

static void
jailfs_open_free(struct jailfs_open *jo)
{
	if (jo->rsbuf != NULL)
		sbuf_delete(jo->rsbuf);
	if (jo->wbuf != NULL)
		kfree(jo->wbuf, M_JAILFS);
	if (jo->wns != NULL)
		jailns_drop(jo->wns);
	if (jo->wcred != NULL)
		crfree(jo->wcred);
	jailns_drop(jo->ns);
	lockuninit(&jo->lock);
	kfree(jo, M_JAILFS);
}

static void
jailfs_open_track_writer(struct jailfs_open *jo, bool reset, bool wrote_bytes,
    bool had_bytes)
{
	struct jail_ns *cns, *merged;

	if (!reset && jo->dirty && !wrote_bytes)
		return;
	cns = jailns_curproc_ns();
	if (reset || !jo->dirty) {
		if (jo->wns != NULL)
			jailns_drop(jo->wns);
		jo->wns = cns;
	} else {
		merged = jailns_intersect_ns(jo->wns, cns);
		if (merged != NULL)
			jailns_hold(merged);
		if (jo->wns != NULL)
			jailns_drop(jo->wns);
		if (cns != NULL)
			jailns_drop(cns);
		jo->wns = merged;
	}
	if (curproc == NULL) {
		jo->wpid = -1;
		jo->wforkid = 0;
	} else if (reset || !jo->dirty || (wrote_bytes && !had_bytes)) {
		jo->wpid = curproc->p_pid;
		jo->wforkid = curproc->p_forkid;
	} else if (wrote_bytes &&
	    (jo->wpid != curproc->p_pid || jo->wforkid != curproc->p_forkid)) {
		jo->wpid = -1;
		jo->wforkid = 0;
	}
	if (reset || !jo->dirty || wrote_bytes) {
		if (jo->wcred != NULL)
			crfree(jo->wcred);
		jo->wcred = crhold(curthread->td_ucred);
	}
	jo->dirty = true;
}

void
jailfs_entry_reclaim(struct jailfs_entry *entry, struct vnode *vp)
{
	struct jailfs_mount *kmp = entry->mount;
	struct jail_ns *ns = entry->ns;
	LIST_HEAD(, jailfs_open) stale;
	struct jailfs_open *jo;

	LIST_INIT(&stale);
	spin_lock(&kmp->entry_spin);
	KKASSERT(entry->vnode == vp);
	RB_REMOVE(jailfs_entry_tree, &kmp->entries, entry);
	while ((jo = LIST_FIRST(&entry->opens)) != NULL) {
		LIST_REMOVE(jo, link);
		LIST_INSERT_HEAD(&stale, jo, link);
	}
	spin_unlock(&kmp->entry_spin);
	while ((jo = LIST_FIRST(&stale)) != NULL) {
		LIST_REMOVE(jo, link);
		jailfs_open_free(jo);
	}
	kfree(entry, M_JAILFS);
	jailns_drop(ns);
}

/* Caller holds jailns_lock_shared() or exclusive. */
static bool
jailfs_file_visible_locked(struct jail_ns *ns, u_int index)
{
	if (jailns_is_dead(ns))
		return (false);
	return (jailfs_ctrl_present(index, ns));
}

int
jailfs_entry_resolve(struct jailfs_entry *dir, struct nchandle *nch)
{
	struct jail_ns *ns = dir->ns;
	struct jail_ns *child, *target;
	struct vnode *vp;
	const char *name = nch->ncp->nc_name;
	size_t namelen = nch->ncp->nc_nlen;
	uint64_t gen;
	u_int slot;
	int index, error;
	bool valid;

	for (;;) {
		child = NULL;
		slot = JAILFS_SLOT_DIR;
		jailns_lock_shared();
		if (jailns_is_dead(ns)) {
			cache_setvp(nch, NULL);
			jailns_unlock();
			return (ENOENT);
		}
		gen = jailns_dirgen(ns);
		index = jailfs_ctrl_find(name, namelen);
		if (index >= 0 && jailfs_file_visible_locked(ns, (u_int)index)) {
			slot = JAILFS_CTRL_SLOT(index);
			target = ns;
			jailns_hold(target);
		} else if ((child = jailns_child_find(ns, name, namelen)) !=
		    NULL) {
			target = child;
			jailns_hold(target);
		} else {
			cache_setvp(nch, NULL);
			jailns_unlock();
			return (ENOENT);
		}
		jailns_unlock();

		error = jailfs_vnode_get(dir->mount, target, slot, &vp);
		if (error == ENOENT) {
			jailns_drop(target);
			continue;
		}
		if (error != 0) {
			jailns_drop(target);
			return (error);
		}

		jailns_lock_shared();
		if (jailns_is_dead(ns) || jailns_is_dead(target)) {
			valid = false;
		} else if (slot == JAILFS_SLOT_DIR) {
			valid = (jailns_dirgen(ns) == gen ||
			    jailns_child_find(ns, name, namelen) == target);
		} else {
			valid = jailfs_file_visible_locked(ns,
			    JAILFS_SLOT_CTRL(slot));
		}
		if (valid)
			cache_setvp(nch, vp);
		jailns_unlock();

		vrele(vp);
		jailns_drop(target);
		if (valid)
			return (0);
	}
}

int
jailfs_entry_lookup_parent(struct jailfs_entry *entry, struct vnode **vpp)
{
	struct jail_ns *parent;
	int error;

	if (entry->ns == entry->mount->view_root)
		return (EOPNOTSUPP);
	jailns_lock_shared();
	if (jailns_is_dead(entry->ns)) {
		parent = NULL;
	} else {
		parent = jailns_parent(entry->ns);
		jailns_hold(parent);
	}
	jailns_unlock();
	if (parent == NULL)
		return (ENOENT);
	error = jailfs_vnode_get(entry->mount, parent, JAILFS_SLOT_DIR, vpp);
	jailns_drop(parent);
	return (error);
}

int
jailfs_entry_readdir(struct jailfs_entry *entry, struct uio *uio, int *eofp)
{
	struct jail_ns *ns = entry->ns;
	struct jail_ns *child;
	struct jailfs_dirent *batch;
	const char *name;
	ino_t inode;
	uint8_t type;
	off_t offset, rank;
	u_int count, i, index;
	bool hit_eof;
	int error;

	*eofp = 0;
	offset = uio->uio_offset;
	if (offset < 0)
		return (EINVAL);

	batch = kmalloc(sizeof(*batch) * JAILFS_READDIR_BATCH, M_JAILFS,
	    M_WAITOK);
	error = 0;
	hit_eof = false;
	while (error == 0 && !hit_eof) {
		count = 0;
		child = NULL;
		jailns_lock_shared();
		if (jailns_is_dead(ns)) {
			error = ENOENT;
		} else {
			while (count < JAILFS_READDIR_BATCH) {
				if (offset == 0) {
					inode = jailfs_inode(ns,
					    JAILFS_SLOT_DIR);
					type = DT_DIR;
					name = ".";
				} else if (offset == 1) {
					inode = jailfs_inode(
					    ns == entry->mount->view_root ?
					    ns : jailns_parent(ns),
					    JAILFS_SLOT_DIR);
					type = DT_DIR;
					name = "..";
				} else if (offset < JAILFS_ENTRY_CHILDREN) {
					index = (u_int)(offset -
					    JAILFS_ENTRY_CTRLS);
					inode = jailfs_inode(ns,
					    JAILFS_CTRL_SLOT(index));
					type = DT_REG;
					name = jailfs_file_visible_locked(ns,
					    index) ? jailfs_ctrl_name(index) :
					    NULL;
				} else {
					if (child == NULL) {
						child = jailns_child_first(ns);
						for (rank = offset -
						    JAILFS_ENTRY_CHILDREN;
						    child != NULL && rank > 0;
						    --rank)
							child =
							    jailns_child_next(
							    ns, child);
					} else {
						child = jailns_child_next(ns,
						    child);
					}
					if (child == NULL) {
						hit_eof = true;
						break;
					}
					inode = jailfs_inode(child,
					    JAILFS_SLOT_DIR);
					type = DT_DIR;
					name = jailns_name(child);
				}
				++offset;
				if (name == NULL)
					continue;
				batch[count].inode = inode;
				batch[count].type = type;
				batch[count].namelen = (uint8_t)strlen(name);
				batch[count].next_offset = offset;
				bcopy(name, batch[count].name,
				    batch[count].namelen + 1);
				++count;
			}
		}
		jailns_unlock();

		if (error != 0)
			break;
		for (i = 0; i < count; ++i) {
			if (vop_write_dirent(&error, uio, batch[i].inode,
			    batch[i].type, batch[i].namelen, batch[i].name)) {
				hit_eof = false;
				break;
			}
			uio->uio_offset = batch[i].next_offset;
		}
		if (i < count)
			break;
		if (hit_eof) {
			uio->uio_offset = offset;
			*eofp = 1;
		}
	}
	kfree(batch, M_JAILFS);
	return (error);
}

int
jailfs_entry_mkdir(struct jailfs_entry *dir, const char *name, size_t namelen,
    struct vnode *dvp, mode_t mode, struct ucred *cred, struct vnode **vpp)
{
	struct jailns_attr pattr;
	struct jail_ns *child, *removed;
	uid_t uid;
	int index;
	bool exists;
	int error;

	index = jailfs_ctrl_find(name, namelen);
	if (index >= 0) {
		jailns_lock_shared();
		exists = jailfs_file_visible_locked(dir->ns, (u_int)index);
		jailns_unlock();
		if (exists)
			return (EEXIST);
	}
	jailns_getattr(dir->ns, JAILNS_ATTR_DIR, &pattr);
	uid = vop_helper_create_uid(dvp->v_mount, pattr.mode, pattr.uid,
	    cred, &mode);
	error = jailns_create(dir->ns, name, namelen, uid, pattr.gid, mode,
	    &child);
	if (error != 0)
		return (error);
	jailfs_views_names_appeared();
	error = jailfs_vnode_get(dir->mount, child, JAILFS_SLOT_DIR, vpp);
	if (error != 0 &&
	    jailns_destroy(dir->ns, name, namelen, child, &removed) == 0) {
		jailfs_views_invalidate(removed, JAILFS_SLOT_ALL, NULL,
		    CINV_DESTROY);
		jailns_drop(removed);
	}
	jailns_drop(child);
	return (error);
}

int
jailfs_entry_rmdir(struct jailfs_entry *dir, struct nchandle *nch)
{
	struct jailfs_entry *child_entry;
	struct jail_ns *expected, *child;
	struct vnode *cvp;
	const char *name = nch->ncp->nc_name;
	size_t namelen = nch->ncp->nc_nlen;
	int index, error;
	bool visible;

	index = jailfs_ctrl_find(name, namelen);
	if (index >= 0) {
		jailns_lock_shared();
		visible = jailfs_file_visible_locked(dir->ns, (u_int)index);
		jailns_unlock();
		if (visible)
			return (ENOTDIR);
	}
	expected = NULL;
	cvp = nch->ncp->nc_vp;
	if (cvp != NULL && cvp->v_type == VDIR && cvp->v_data != NULL) {
		child_entry = (struct jailfs_entry *)cvp->v_data;
		expected = child_entry->ns;
	}
	error = jailns_destroy(dir->ns, name, namelen, expected, &child);
	if (error != 0)
		return (error);
	cache_unlink(nch);
	jailfs_views_invalidate(child, JAILFS_SLOT_ALL, dir->mount,
	    CINV_DESTROY);
	jailns_drop(child);
	return (0);
}

int
jailfs_entry_create(struct jailfs_entry *dir, const char *name, size_t namelen,
    struct ucred *cred, struct vnode **vpp)
{
	struct jail_ns *ns = dir->ns;
	int index, error;
	bool exists;

	index = jailfs_ctrl_find(name, namelen);
	if (index < 0)
		return (EOPNOTSUPP);
	jailns_lock_shared();
	if (jailns_is_dead(ns)) {
		jailns_unlock();
		return (ENOENT);
	}
	if (jailns_child_find(ns, name, namelen) != NULL) {
		jailns_unlock();
		return (EISDIR);
	}
	exists = jailfs_ctrl_present((u_int)index, ns);
	jailns_unlock();
	if (!exists) {
		error = jailfs_ctrl_create((u_int)index, ns, cred);
		if (error != 0)
			return (error);
		jailfs_views_names_appeared();
	}
	return (jailfs_vnode_get(dir->mount, ns, JAILFS_CTRL_SLOT(index), vpp));
}

int
jailfs_entry_remove(struct jailfs_entry *dir, struct nchandle *nch,
    struct ucred *cred)
{
	struct jail_ns *ns = dir->ns;
	const char *name = nch->ncp->nc_name;
	size_t namelen = nch->ncp->nc_nlen;
	int index, error;

	index = jailfs_ctrl_find(name, namelen);
	if (index < 0) {
		jailns_lock_shared();
		error = jailns_child_find(ns, name, namelen) != NULL ?
		    EISDIR : ENOENT;
		jailns_unlock();
		return (error);
	}
	error = jailfs_ctrl_remove((u_int)index, ns, cred);
	if (error != 0)
		return (error);
	cache_unlink(nch);
	jailfs_views_invalidate(ns, (int)JAILFS_CTRL_SLOT(index), dir->mount,
	    0);
	jailfs_sync_dynamic_views(ns);
	return (0);
}

int
jailfs_entry_open(struct jailfs_entry *entry, struct file *fp)
{
	struct jailfs_mount *kmp = entry->mount;
	struct jailfs_open *jo;

	if (fp == NULL)
		return (0);
	jo = kmalloc(sizeof(*jo), M_JAILFS, M_WAITOK | M_ZERO);
	lockinit(&jo->lock, "jfsopen", 0, 0);
	jo->ns = entry->ns;
	jailns_hold(jo->ns);
	jo->index = JAILFS_SLOT_CTRL(entry->slot);
	if (jailfs_ctrl_is_static(jo->index))
		jo->open_gen = jailns_ctrl_gen(jo->ns,
		    jailfs_ctrl_attr_slot(jo->index));
	spin_lock(&kmp->entry_spin);
	LIST_INSERT_HEAD(&entry->opens, jo, link);
	spin_unlock(&kmp->entry_spin);
	fp->f_data1 = jo;
	return (0);
}

int
jailfs_entry_close(struct jailfs_entry *entry, struct vnode *vp,
    struct file *fp)
{
	struct jailfs_mount *kmp = entry->mount;
	struct jailfs_store_ctx ctx;
	struct jailfs_open *jo;
	int error = 0;

	if (fp == NULL)
		return (0);
	spin_lock(&kmp->entry_spin);
	jo = (struct jailfs_open *)fp->f_data1;
	fp->f_data1 = NULL;
	if (jo != NULL)
		LIST_REMOVE(jo, link);
	spin_unlock(&kmp->entry_spin);
	if (jo == NULL)
		return (0);
	if (jo->dirty) {
		if ((vp->v_mount->mnt_kern_flag & MNTK_UNMOUNTF) != 0 ||
		    (jailns_is_dead(jo->ns) && jo->index != JAILFS_CTRL_EXEC)) {
			error = ENOENT;
		} else {
			ctx.open_gen = jo->open_gen;
			ctx.cred = jo->wcred != NULL ? jo->wcred : fp->f_cred;
			ctx.caller_pid = jo->wpid;
			ctx.caller_forkid = jo->wforkid;
			ctx.writer_ns = jo->wns;
			error = jailfs_ctrl_store(jo->index, jo->ns,
			    jo->wbuf != NULL ? jo->wbuf : "", jo->wlen, &ctx);
			if (error == 0 && jailfs_ctrl_is_static(jo->index))
				jailfs_sync_dynamic_views(jo->ns);
		}
	}
	jailfs_open_free(jo);
	return (error);
}

int
jailfs_entry_truncate(struct jailfs_entry *entry, struct file *fp)
{
	struct jailfs_open *jo;
	u_int index = JAILFS_SLOT_CTRL(entry->slot);

	if (!jailfs_ctrl_writable(index))
		return (EPERM);
	if (jailfs_entry_is_readonly(entry))
		return (EROFS);
	if (fp == NULL || fp->f_data1 == NULL)
		return (0);
	jo = (struct jailfs_open *)fp->f_data1;
	lockmgr(&jo->lock, LK_EXCLUSIVE);
	jo->wlen = 0;
	jailfs_open_track_writer(jo, true, false, false);
	lockmgr(&jo->lock, LK_RELEASE);
	return (0);
}

static int
jailfs_load_into_sbuf(struct jail_ns *ns, u_int index, struct sbuf **sbp)
{
	struct sbuf *sb;
	bool visible;
	int error;

	jailns_lock_shared();
	visible = jailfs_file_visible_locked(ns, index);
	jailns_unlock();
	if (!visible)
		return (ENOENT);
	sb = sbuf_new_auto();
	error = jailfs_ctrl_load(index, ns, sb);
	if (error == 0 && sbuf_finish(sb) != 0)
		error = ENOMEM;
	if (error != 0) {
		sbuf_delete(sb);
		return (error);
	}
	*sbp = sb;
	return (0);
}

int
jailfs_entry_read(struct jailfs_entry *entry, struct uio *uio, struct file *fp)
{
	struct jail_ns *ns = entry->ns;
	struct jailfs_open *jo;
	struct sbuf *sb;
	u_int index = JAILFS_SLOT_CTRL(entry->slot);
	ssize_t length;
	int error;

	if (uio->uio_offset < 0)
		return (EINVAL);
	if (!jailfs_ctrl_readable(index))
		return (EPERM);
	if (fp == NULL || fp->f_data1 == NULL) {
		error = jailfs_load_into_sbuf(ns, index, &sb);
		if (error != 0)
			return (error);
		length = sbuf_len(sb);
		if (uio->uio_offset < length)
			error = uiomove(sbuf_data(sb) + uio->uio_offset,
			    (size_t)(length - uio->uio_offset), uio);
		sbuf_delete(sb);
		return (error);
	}
	jo = (struct jailfs_open *)fp->f_data1;
	lockmgr(&jo->lock, LK_EXCLUSIVE);
	if (jo->rsbuf == NULL || uio->uio_offset == 0) {
		error = jailfs_load_into_sbuf(ns, index, &sb);
		if (error != 0) {
			lockmgr(&jo->lock, LK_RELEASE);
			return (error);
		}
		if (jo->rsbuf != NULL)
			sbuf_delete(jo->rsbuf);
		jo->rsbuf = sb;
	}
	error = 0;
	length = sbuf_len(jo->rsbuf);
	if (uio->uio_offset < length)
		error = uiomove(sbuf_data(jo->rsbuf) + uio->uio_offset,
		    (size_t)(length - uio->uio_offset), uio);
	lockmgr(&jo->lock, LK_RELEASE);
	return (error);
}

int
jailfs_entry_write(struct jailfs_entry *entry, struct uio *uio, int ioflag,
    struct file *fp)
{
	struct jail_ns *ns = entry->ns;
	struct jailfs_open *jo;
	struct sbuf *preload;
	char stackbuf[128];
	char *tmp;
	u_int index = JAILFS_SLOT_CTRL(entry->slot);
	size_t limit, base_len, prev_wlen, offset, len, end;
	int error;

	if (!jailfs_ctrl_writable(index))
		return (EPERM);
	if (jailns_is_dead(ns) && index != JAILFS_CTRL_EXEC)
		return (ENOENT);
	if (jailfs_entry_is_readonly(entry))
		return (EROFS);
	if (fp == NULL || fp->f_data1 == NULL)
		return (EINVAL);

	limit = jailfs_ctrl_store_limit(index);
	if (limit > JAILFS_STORE_LIMIT_MAX)
		limit = JAILFS_STORE_LIMIT_MAX;

	jo = (struct jailfs_open *)fp->f_data1;
	lockmgr(&jo->lock, LK_EXCLUSIVE);
	preload = NULL;
	base_len = jo->wlen;
	if ((ioflag & IO_APPEND) != 0) {
		if (!jo->dirty && jailfs_ctrl_is_static(index) &&
		    jailfs_ctrl_readable(index)) {
			error = jailfs_load_into_sbuf(ns, index, &preload);
			if (error != 0) {
				lockmgr(&jo->lock, LK_RELEASE);
				return (error);
			}
			base_len = (size_t)sbuf_len(preload);
		}
		uio->uio_offset = (off_t)base_len;
	}
	if (uio->uio_offset < 0) {
		if (preload != NULL)
			sbuf_delete(preload);
		lockmgr(&jo->lock, LK_RELEASE);
		return (EINVAL);
	}
	offset = (size_t)uio->uio_offset;
	len = (size_t)uio->uio_resid;
	if (offset > limit || len > limit - offset) {
		if (preload != NULL)
			sbuf_delete(preload);
		lockmgr(&jo->lock, LK_RELEASE);
		return (EINVAL);
	}
	end = offset + len;
	tmp = NULL;
	if (len > 0) {
		tmp = len <= sizeof(stackbuf) ? stackbuf :
		    kmalloc(len, M_JAILFS, M_WAITOK);
		error = uiomove(tmp, len, uio);
		if (error != 0) {
			if (tmp != stackbuf)
				kfree(tmp, M_JAILFS);
			if (preload != NULL)
				sbuf_delete(preload);
			lockmgr(&jo->lock, LK_RELEASE);
			return (error);
		}
	}
	prev_wlen = jo->wlen;
	if (end > jo->wcap) {
		jo->wbuf = kmalloc(limit, M_JAILFS, M_WAITOK | M_ZERO);
		jo->wcap = limit;
	}
	if (preload != NULL) {
		if (base_len > 0)
			bcopy(sbuf_data(preload), jo->wbuf, base_len);
		jo->wlen = base_len;
		sbuf_delete(preload);
	}
	if (offset > jo->wlen)
		bzero(jo->wbuf + jo->wlen, offset - jo->wlen);
	if (len > 0) {
		bcopy(tmp, jo->wbuf + offset, len);
		if (tmp != stackbuf)
			kfree(tmp, M_JAILFS);
	}
	if (end > jo->wlen)
		jo->wlen = end;
	jailfs_open_track_writer(jo, false,
	    len > 0 || end > prev_wlen || preload != NULL, prev_wlen > 0);
	lockmgr(&jo->lock, LK_RELEASE);
	return (0);
}

int
jailfs_entry_kqfilter(struct jailfs_entry *entry, struct knote *kn)
{
	u_int index = JAILFS_SLOT_CTRL(entry->slot);

	if (!jailfs_ctrl_notifies(index) &&
	    kn->kn_filter != EVFILT_READ && kn->kn_filter != EVFILT_WRITE)
		return (EOPNOTSUPP);
	if (jailfs_ctrl_notifies(index))
		return (jailfs_ctrl_kqfilter(index, entry->ns, kn));
	return (jailns_events_kqfilter(entry->ns, kn));
}
