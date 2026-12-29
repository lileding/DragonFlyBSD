/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Nonblocking NVMM notification descriptors.
 */
#include <sys/param.h>
#include <sys/conf.h>
#include <sys/devfs.h>
#include <sys/errno.h>
#include <sys/event.h>
#include <sys/fcntl.h>
#include <sys/file.h>
#include <sys/filedesc.h>
#include <sys/malloc.h>
#include <sys/proc.h>
#include <sys/stat.h>
#include <sys/systm.h>
#include <sys/sysmsg.h>
#include <sys/uio.h>
#include <sys/vnode.h>

#include <machine/atomic.h>

#include <sys/refcount.h>
#include <sys/spinlock2.h>

#include "vmm_internal.h"
#include "vmm_notify.h"

struct vmm_notify {
	struct nvmm_owner *owner;
	struct lwkt_token token;
	struct kqinfo read_kq;
	uint64_t count;
};

static d_priv_dtor_t vmm_notify_destroy;
static int vmm_notify_fo_read(struct file *, struct uio *,
	struct ucred *, int);
static int vmm_notify_fo_write(struct file *, struct uio *,
	struct ucred *, int);
static int vmm_notify_fo_ioctl(struct file *, u_long, caddr_t,
	struct ucred *, struct sysmsg *);
static int vmm_notify_fo_kqfilter(struct file *, struct knote *);
static int vmm_notify_fo_stat(struct file *, struct stat *,
	struct ucred *);
static int vmm_notify_fo_close(struct file *);
static int vmm_notify_fo_seek(struct file *, off_t, int, off_t *);
static void vmm_notify_filter_detach(struct knote *);
static int vmm_notify_filter_read(struct knote *, long);

static struct fileops vmm_notify_fileops = {
	.fo_read = vmm_notify_fo_read,
	.fo_write = vmm_notify_fo_write,
	.fo_ioctl = vmm_notify_fo_ioctl,
	.fo_kqfilter = vmm_notify_fo_kqfilter,
	.fo_stat = vmm_notify_fo_stat,
	.fo_close = vmm_notify_fo_close,
	.fo_shutdown = nofo_shutdown,
	.fo_seek = vmm_notify_fo_seek,
};

static struct filterops vmm_notify_read_filterops = {
	FILTEROP_ISFD | FILTEROP_MPSAFE,
	NULL,
	vmm_notify_filter_detach,
	vmm_notify_filter_read,
};

int
vmm_notify_create(struct nvmm_owner *owner, struct vnode *vp,
    const struct nvmm_ioc_ctl *args)
{
	struct nvmm_ctl_notify result;
	struct filedesc *fdp = curproc->p_fd;
	struct vmm_notify *notify;
	struct file *fp;
	int error;

	if (args->size != sizeof(result) || owner == &nvmm_root_owner)
		return EINVAL;

	notify = kmalloc(sizeof(*notify), M_NVMM, M_WAITOK | M_ZERO);
	lwkt_token_init(&notify->token, "vmmnotify");
	SLIST_INIT(&notify->read_kq.ki_note);
	notify->owner = owner;
	refcount_acquire(&owner->refs);

	error = falloc(curthread->td_lwp, &fp, &result.fd);
	if (error) {
		vmm_notify_destroy(notify);
		return error;
	}
	fp->f_type = DTYPE_VNODE;
	fp->f_flag = FREAD | FWRITE | FNONBLOCK;
	fp->f_ops = &vmm_notify_fileops;
	fp->f_data = vp;
	vref(vp);
	error = devfs_set_cdevpriv(fp, notify, vmm_notify_destroy);
	if (error) {
		vmm_notify_destroy(notify);
	} else {
		/* Publish only after successful copyout, with CLOEXEC set. */
		error = copyout(&result, args->data, sizeof(result));
		if (!error) {
			spin_lock(&fdp->fd_spin);
			fdp->fd_files[result.fd].fileflags |= UF_EXCLOSE;
			spin_unlock(&fdp->fd_spin);
		}
	}
	fsetfd(fdp, error ? NULL : fp, result.fd);
	fdrop(fp);
	return error;
}

static int
vmm_notify_fo_read(struct file *fp, struct uio *uio, struct ucred *cred,
    int flags)
{
	struct vmm_notify *notify;
	uint64_t value;
	int error;

	if (uio->uio_resid < sizeof(value))
		return EINVAL;
	error = devfs_get_cdevpriv(fp, (void **)&notify);
	if (error)
		return error;
	lwkt_gettoken(&notify->token);
	value = notify->count;
	notify->count = 0;
	lwkt_reltoken(&notify->token);
	if (value == 0)
		return EAGAIN;
	return uiomove((caddr_t)&value, sizeof(value), uio);
}

static int
vmm_notify_add(struct vmm_notify *notify, uint64_t value)
{
	bool wake = false;
	int error = 0;

	lwkt_gettoken(&notify->token);
	if (value > UINT64_MAX - 1 - notify->count) {
		error = EAGAIN;
	} else {
		wake = notify->count == 0;
		notify->count += value;
	}
	lwkt_reltoken(&notify->token);
	/* The kqueue read filter takes notify->token in the opposite order. */
	if (wake)
		KNOTE(&notify->read_kq.ki_note, 0);
	return error;
}

static int
vmm_notify_fo_write(struct file *fp, struct uio *uio, struct ucred *cred,
	int flags)
{
	struct vmm_notify *notify;
	uint64_t value;
	int error;

	(void)cred;
	(void)flags;
	if (uio->uio_resid != sizeof(value))
		return EINVAL;
	error = uiomove((caddr_t)&value, sizeof(value), uio);
	if (error != 0)
		return error;
	if (value == 0 || value == UINT64_MAX)
		return EINVAL;
	error = devfs_get_cdevpriv(fp, (void **)&notify);
	if (error != 0)
		return error;
	error = vmm_notify_add(notify, value);
	/* kern_pwritev treats EAGAIN after a partial write as success. */
	if (error)
		uio->uio_resid = sizeof(value);
	return error;
}

static int
vmm_notify_fo_ioctl(struct file *fp, u_long command, caddr_t data,
	struct ucred *cred, struct sysmsg *msg)
{

	(void)fp;
	(void)command;
	(void)data;
	(void)cred;
	(void)msg;
	return EOPNOTSUPP;
}

static int
vmm_notify_fo_kqfilter(struct file *fp, struct knote *kn)
{
	struct vmm_notify *notify;
	int error;

	error = devfs_get_cdevpriv(fp, (void **)&notify);
	if (error != 0)
		return error;
	if (kn->kn_filter != EVFILT_READ)
		return EOPNOTSUPP;
	lwkt_gettoken(&notify->token);
	kn->kn_fop = &vmm_notify_read_filterops;
	kn->kn_hook = (caddr_t)notify;
	knote_insert(&notify->read_kq.ki_note, kn);
	lwkt_reltoken(&notify->token);
	return 0;
}

static int
vmm_notify_fo_stat(struct file *fp, struct stat *sb, struct ucred *cred)
{

	(void)fp;
	(void)cred;
	bzero(sb, sizeof(*sb));
	sb->st_nlink = 1;
	sb->st_mode = S_IFCHR | 0600;
	sb->st_uid = UID_ROOT;
	sb->st_gid = GID_WHEEL;
	sb->st_blksize = PAGE_SIZE;
	sb->__old_st_blksize = sb->st_blksize;
	return 0;
}

static int
vmm_notify_fo_close(struct file *fp)
{
	struct vnode *vp;

	vp = fp->f_data;
	fp->f_data = NULL;
	atomic_clear_int(&fp->f_flag, FHASLOCK);
	fp->f_ops = &badfileops;
	if (vp != NULL)
		vrele(vp);
	devfs_clear_cdevpriv(fp);
	return 0;
}

static int
vmm_notify_fo_seek(struct file *fp, off_t offset, int whence, off_t *result)
{

	(void)fp;
	(void)offset;
	(void)whence;
	(void)result;
	return ESPIPE;
}

static void
vmm_notify_filter_detach(struct knote *kn)
{
	struct vmm_notify *notify;

	notify = (struct vmm_notify *)kn->kn_hook;
	lwkt_gettoken(&notify->token);
	knote_remove(&notify->read_kq.ki_note, kn);
	lwkt_reltoken(&notify->token);
}

static int
vmm_notify_filter_read(struct knote *kn, long hint)
{
	struct vmm_notify *notify;
	int ready;

	(void)hint;
	notify = (struct vmm_notify *)kn->kn_hook;
	lwkt_gettoken(&notify->token);
	kn->kn_data = notify->count;
	ready = notify->count != 0;
	lwkt_reltoken(&notify->token);
	return ready;
}

static void
vmm_notify_destroy(void *arg)
{
	struct vmm_notify *notify = arg;
	struct nvmm_owner *owner = notify->owner;

	lwkt_token_uninit(&notify->token);
	kfree(notify, M_NVMM);
	vmm_owner_drop(owner);
}
