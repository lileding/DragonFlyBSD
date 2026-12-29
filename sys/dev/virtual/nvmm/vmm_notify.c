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
#include <machine/msi_machdep.h>

#include <sys/refcount.h>
#include <sys/spinlock2.h>

#include "vmm_internal.h"
#include "vmm_notify.h"
#include "x86/vmm_emul.h"

struct vmm_notify {
	struct nvmm_owner *owner;
	struct lwkt_token token;
	struct kqinfo read_kq;
	uint64_t count;

	/* The owner lock pins this route through each MSI delivery. */
	LIST_ENTRY(vmm_notify) irq_link;
	struct nvmm_machine *machine;
	uint64_t address;
	uint32_t data;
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
	os_rwl_rlock(&notify->owner->lock);
	lwkt_gettoken(&notify->token);
	value = notify->count;
	notify->count = 0;
	lwkt_reltoken(&notify->token);
	os_rwl_unlock(&notify->owner->lock);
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
	os_rwl_rlock(&notify->owner->lock);
	if (notify->machine != NULL)
		error = vmm_machine_send_msi(notify->machine, notify->address,
		    notify->data);
	else
		error = vmm_notify_add(notify, value);
	os_rwl_unlock(&notify->owner->lock);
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

struct vmm_binding {
	LIST_ENTRY(vmm_binding) link;
	struct vmm_notify *notify;
	struct nvmm_machine *machine;
	struct nvmm_ctl_ioevent match;
};

/* The owner writer drains dispatchers, including sleeps in KNOTE. */
static void
vmm_notify_remove(struct vmm_binding *binding)
{
	LIST_REMOVE(binding, link);
	kfree(binding, M_NVMM);
}

static bool
vmm_notify_reserved(const struct nvmm_ctl_ioevent *req)
{
	bool pio = (req->flags & NVMM_IOEVENT_PIO) != 0;
	uint64_t size = req->width ? req->width : (pio ? 4 : 8);

	return vmm_irqchip_reserved(pio, req->address, req->address + size);
}

/* Check the reverse ordering too: a doorbell registered before IRQchip. */
bool
vmm_notify_conflicts(struct nvmm_machine *mach)
{
	struct vmm_binding *binding;

	LIST_FOREACH(binding, &mach->owner->bindings, link) {
		if (binding->machine == mach && vmm_notify_reserved(&binding->match))
			return true;
	}
	return false;
}

static void
vmm_irq_unbind(struct vmm_notify *notify)
{
	LIST_REMOVE(notify, irq_link);
	notify->machine = NULL;
}

static int
vmm_irq_bind(struct nvmm_machine *mach, struct vmm_notify *notify,
    const struct nvmm_ctl_irq *irq)
{
	struct vmm_binding *binding;
	int error;

	if (mach->irqchip == NULL)
		return ENOTSUP;
	if (notify->machine != NULL && notify->machine != mach)
		return EBUSY;
	/* xAPIC destination bits, logical mode and fixed edge delivery. */
	if ((irq->address & ~(__BITS(19,12) | __BIT(2))) != MSI_X86_ADDR_BASE ||
	    (irq->data & ~(MSI_X86_DATA_INTVEC | APIC_LEVEL_ASSERT)) != 0 ||
	    (irq->data & MSI_X86_DATA_INTVEC) < 32)
		return EINVAL;
	if (notify->machine == NULL) {
		LIST_FOREACH(binding, &notify->owner->bindings, link) {
			if (binding->notify == notify)
				return EBUSY;
		}
		/* The owner writer excludes counter readers and producers. */
		if (notify->count != 0) {
			error = vmm_machine_send_msi(mach, irq->address, irq->data);
			if (error)
				return error;
			lwkt_gettoken(&notify->token);
			notify->count = 0;
			lwkt_reltoken(&notify->token);
		}
		notify->machine = mach;
		LIST_INSERT_HEAD(&notify->owner->irqfds, notify, irq_link);
	}
	notify->address = irq->address;
	notify->data = irq->data;
	return 0;
}

void
vmm_notify_clear(struct nvmm_machine *mach)
{
	struct nvmm_owner *owner = mach->owner;
	struct vmm_binding *binding, *next;
	struct vmm_notify *notify, *tmp;

	if (owner == &nvmm_root_owner)
		return;
	os_rwl_wlock(&owner->lock);
	LIST_FOREACH_MUTABLE(notify, &owner->irqfds, irq_link, tmp) {
		if (notify->machine == mach)
			vmm_irq_unbind(notify);
	}
	LIST_FOREACH_MUTABLE(binding, &owner->bindings, link, next) {
		if (binding->machine == mach)
			vmm_notify_remove(binding);
	}
	os_rwl_unlock(&owner->lock);
}

static int
vmm_notify_bind(struct nvmm_machine *mach, struct vmm_notify *notify,
    const struct nvmm_ctl_ioevent *req)
{
	struct vmm_binding *binding;
	const struct nvmm_ctl_ioevent *match;
	bool pio = (req->flags & NVMM_IOEVENT_PIO) != 0;
	bool data = (req->flags & NVMM_IOEVENT_DATAMATCH) != 0;
	uint32_t width = req->width;

	if (notify->machine != NULL)
		return EBUSY;
	if (req->flags & ~(NVMM_IOEVENT_PIO | NVMM_IOEVENT_DATAMATCH))
		return EINVAL;
	if (width != 0 && width != 1 && width != 2 && width != 4 && width != 8)
		return EINVAL;
	if (data && (!width || (width < 8 && req->value >> (8 * width))))
		return EINVAL;
	if (pio && (req->address > UINT16_MAX || width > 4 ||
	    req->address + width > 0x10000))
		return EINVAL;
	if (!pio && (req->address >= mach->gpa_end ||
	    width > mach->gpa_end - req->address))
		return EINVAL;
	if (mach->irqchip != NULL && vmm_notify_reserved(req))
		return EBUSY;

	LIST_FOREACH(binding, &notify->owner->bindings, link) {
		match = &binding->match;
		if (binding->machine != mach || match->address != req->address ||
		    ((match->flags ^ req->flags) & NVMM_IOEVENT_PIO))
			continue;
		if (width && match->width && width != match->width)
			continue;
		if (data && (match->flags & NVMM_IOEVENT_DATAMATCH) &&
		    req->value != match->value)
			continue;
		return EEXIST;
	}

	binding = os_mem_alloc(sizeof(*binding));
	binding->notify = notify;
	binding->machine = mach;
	binding->match = *req;
	LIST_INSERT_HEAD(&notify->owner->bindings, binding, link);
	return 0;
}

static int
vmm_notify_unbind(struct nvmm_machine *mach, struct vmm_notify *notify,
    const struct nvmm_ctl_ioevent *req)
{
	struct vmm_binding *binding;
	const struct nvmm_ctl_ioevent *match;

	LIST_FOREACH(binding, &notify->owner->bindings, link) {
		match = &binding->match;
		if (binding->notify == notify && binding->machine == mach &&
		    match->address == req->address && match->flags == req->flags &&
		    match->width == req->width &&
		    (!(req->flags & NVMM_IOEVENT_DATAMATCH) || match->value == req->value)) {
			vmm_notify_remove(binding);
			return 0;
		}
	}
	return ENOENT;
}

/*
 * Both backends provide the register state for I/O and memory exits.
 * Decode only after an address hit. Leave the raw exit and RIP intact
 * unless a binding consumed the entire instruction.
 */
bool
vmm_notify_ioevent(struct nvmm_machine *mach, struct nvmm_cpu *vcpu,
    const struct nvmm_vcpu_exit *exit)
{
	struct nvmm_owner *owner = mach->owner;
	struct vmm_binding *binding;
	const struct nvmm_ctl_ioevent *match;
	bool pio = exit->reason == NVMM_VCPU_EXIT_IO;
	uint64_t address, value, nextpc;
	uint32_t width = 0;
	bool handled = false;

	/* The control fd holds one reference; every notify fd holds another. */
	if (owner == &nvmm_root_owner || atomic_load_int(&owner->refs) == 1)
		return false;
	if (pio) {
		width = exit->u.io.operand_size;
		if (exit->u.io.str || exit->u.io.rep ||
		    (width != 1 && width != 2 && width != 4))
			return false;
		address = exit->u.io.port;
		value = vcpu->comm->state.gprs[NVMM_X64_GPR_RAX] &
		    ((1ULL << (width * NBBY)) - 1);
		nextpc = exit->u.io.npc;
	} else {
		address = exit->u.mem.gpa;
	}

	os_rwl_rlock(&owner->lock);
	LIST_FOREACH(binding, &owner->bindings, link) {
		match = &binding->match;
		if (binding->machine != mach || match->address != address ||
		    ((match->flags & NVMM_IOEVENT_PIO) != 0) != pio)
			continue;
		if (!width && !vmm_decode_store(mach, &vcpu->comm->state,
		    exit, &width, &value, &nextpc))
			break;
		if (match->width && match->width != width)
			continue;
		if ((match->flags & NVMM_IOEVENT_DATAMATCH) && match->value != value)
			continue;

		/* A saturated counter already has a wakeup pending. */
		vmm_notify_add(binding->notify, 1);
		vcpu->comm->state.gprs[NVMM_X64_GPR_RIP] = nextpc;
		vmm_vcpu_push_state(vcpu, NVMM_X64_STATE_GPRS);
		handled = true;
		break;
	}
	os_rwl_unlock(&owner->lock);
	return handled;
}

int
vmm_notify_ctl(struct nvmm_machine *mach, int op,
    const union vmm_notify_request *req)
{
	struct vmm_notify *notify;
	struct file *fp;
	int error = EBADF;

	if (op == NVMM_CTL_IRQ_LINE)
		return vmm_machine_pc_irq(mach, req->line.irq, req->line.level);
	if (op == NVMM_CTL_SIGNAL_MSI) {
		if ((req->msi.address >> 20) != 0xfee)
			return EINVAL;
		return vmm_machine_send_msi(mach, req->msi.address,
		    req->msi.data);
	}

	fp = holdfp(curthread, req->io.fd, -1);
	if (fp == NULL)
		return EBADF;
	if (fp->f_ops != &vmm_notify_fileops)
		goto out;
	error = devfs_get_cdevpriv(fp, (void **)&notify);
	if (error)
		goto out;
	if (notify->owner != mach->owner) {
		error = EPERM;
		goto out;
	}
	os_rwl_wlock(&notify->owner->lock);
	switch (op) {
	case NVMM_CTL_IRQ_BIND:
		error = vmm_irq_bind(mach, notify, &req->irq);
		break;
	case NVMM_CTL_IRQ_UNBIND:
		if (notify->machine == mach)
			vmm_irq_unbind(notify);
		else
			error = ENOENT;
		break;
	case NVMM_CTL_IOEVENT_BIND:
		error = vmm_notify_bind(mach, notify, &req->io);
		break;
	case NVMM_CTL_IOEVENT_UNBIND:
		error = vmm_notify_unbind(mach, notify, &req->io);
		break;
	default:
		error = EINVAL;
	}
	os_rwl_unlock(&notify->owner->lock);
out:
	fdrop(fp);
	return error;
}

static void
vmm_notify_destroy(void *arg)
{
	struct vmm_notify *notify = arg;
	struct nvmm_owner *owner = notify->owner;
	struct vmm_binding *binding, *next;

	os_rwl_wlock(&owner->lock);
	if (notify->machine != NULL)
		vmm_irq_unbind(notify);
	LIST_FOREACH_MUTABLE(binding, &owner->bindings, link, next) {
		if (binding->notify == notify)
			vmm_notify_remove(binding);
	}
	os_rwl_unlock(&owner->lock);

	lwkt_token_uninit(&notify->token);
	kfree(notify, M_NVMM);
	vmm_owner_drop(owner);
}
