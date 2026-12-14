/*-
 * Copyright (c) 2026 The DragonFly Project.  All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * ``AS IS'' AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS
 * FOR A PARTICULAR PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL THE
 * COPYRIGHT HOLDERS OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING,
 * BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
 * LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED
 * AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
 * OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT
 * OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

/*
 * Direct DMA for coherent ARM64 systems.  Kernel buffers use physical
 * addresses without an IOMMU or bounce buffers.
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/mbuf.h>
#include <sys/uio.h>
#include <sys/bus_dma.h>
#include <sys/kernel.h>
#include <sys/proc.h>
#include <sys/thread.h>

#include <vm/vm.h>
#include <vm/vm_page.h>
#include <vm/vm_map.h>
#include <vm/pmap.h>

#include <bus/cam/cam.h>
#include <bus/cam/cam_ccb.h>

struct bus_dma_tag {
	bus_size_t	alignment;
	bus_size_t	boundary;
	bus_addr_t	lowaddr;
	bus_addr_t	highaddr;
	bus_size_t	maxsize;
	u_int		nsegments;
	bus_size_t	maxsegsz;
	int		flags;
	int		map_count;
};

struct bus_dmamap {
	bus_dma_tag_t	dmat;
	bus_dma_segment_t segments[];
};

int
bus_dma_tag_create(bus_dma_tag_t parent, bus_size_t alignment,
    bus_size_t boundary, bus_addr_t lowaddr, bus_addr_t highaddr,
    bus_size_t maxsize, int nsegments, bus_size_t maxsegsz,
    int flags, bus_dma_tag_t *dmat)
{
	bus_dma_tag_t newtag;

	*dmat = NULL;
	if (alignment == 0)
		alignment = 1;
	if (!powerof2(alignment) || (boundary && !powerof2(boundary)) ||
	    nsegments < 0 || maxsegsz == 0 || maxsize == 0)
		return (EINVAL);
	if (parent) {
		lowaddr = MIN(lowaddr, parent->lowaddr);
		if (boundary == 0 || (parent->boundary && parent->boundary < boundary))
			boundary = parent->boundary;
	}
	newtag = kmalloc(sizeof(*newtag), M_DEVBUF, M_INTWAIT | M_ZERO);
	newtag->alignment = alignment;
	newtag->boundary = boundary;
	newtag->lowaddr = lowaddr;
	newtag->highaddr = highaddr;
	newtag->maxsize = maxsize;
	newtag->nsegments = nsegments;
	newtag->maxsegsz = maxsegsz;
	newtag->flags = flags;
	newtag->map_count = 0;

	*dmat = newtag;
	return (0);
}

int
bus_dma_tag_destroy(bus_dma_tag_t dmat)
{
	if (dmat == NULL)
		return (0);

	if (dmat->map_count != 0)
		return (EBUSY);

	kfree(dmat, M_DEVBUF);
	return (0);
}

bus_size_t
bus_dma_tag_getmaxsize(bus_dma_tag_t dmat)
{
	if (dmat == NULL)
		return (0);
	return (dmat->maxsize);
}

int
bus_dmamap_create(bus_dma_tag_t dmat, int flags, bus_dmamap_t *mapp)
{
	bus_dmamap_t newmap;

	/* A zero-segment tag only supplies constraints to its children. */
	if (dmat == NULL || dmat->nsegments == 0) {
		*mapp = NULL;
		return (EINVAL);
	}

	newmap = kmalloc(sizeof(*newmap) +
	    dmat->nsegments * sizeof(bus_dma_segment_t), M_DEVBUF,
	    (flags & BUS_DMA_NOWAIT) ? M_NOWAIT : M_INTWAIT);
	if (newmap == NULL) {
		*mapp = NULL;
		return (ENOMEM);
	}
	newmap->dmat = dmat;
	dmat->map_count++;

	*mapp = newmap;
	return (0);
}

int
bus_dmamap_destroy(bus_dma_tag_t dmat, bus_dmamap_t map)
{
	if (map == NULL)
		return (0);

	if (dmat != NULL)
		dmat->map_count--;

	kfree(map, M_DEVBUF);
	return (0);
}

int
bus_dmamem_alloc(bus_dma_tag_t dmat, void **vaddr, int flags,
    bus_dmamap_t *mapp)
{
	int mflags, error;

	if (dmat == NULL) {
		*vaddr = NULL;
		*mapp = NULL;
		return (EINVAL);
	}

	mflags = M_INTWAIT;
	if (flags & BUS_DMA_ZERO)
		mflags |= M_ZERO;
	if (flags & BUS_DMA_NOWAIT)
		mflags = (mflags & ~M_INTWAIT) | M_NOWAIT;

	*vaddr = contigmalloc(dmat->maxsize, M_DEVBUF, mflags, 0,
	    dmat->lowaddr, dmat->alignment, dmat->boundary);
	if (*vaddr == NULL) {
		*mapp = NULL;
		return (ENOMEM);
	}

	error = bus_dmamap_create(dmat, flags, mapp);
	if (error) {
		contigfree(*vaddr, dmat->maxsize, M_DEVBUF);
		*vaddr = NULL;
	}
	return (error);
}

void
bus_dmamem_free(bus_dma_tag_t dmat, void *vaddr, bus_dmamap_t map)
{
	if (vaddr != NULL)
		contigfree(vaddr, dmat->maxsize, M_DEVBUF);
	bus_dmamap_destroy(dmat, map);
}

/* Append to the caller's segments, including across mbuf boundaries. */
static int
load_buffer(bus_dma_tag_t dmat, pmap_t pmap, vm_offset_t va, bus_size_t buflen,
    bus_dma_segment_t *segs, int maxsegs, int *nsegs)
{
	bus_dma_segment_t *seg = *nsegs ? &segs[*nsegs - 1] : NULL;

	while (buflen) {
		bus_addr_t pa = pmap_extract(pmap, va, NULL);
		bus_size_t len = MIN(buflen, PAGE_SIZE - (va & PAGE_MASK));

		if (pa == 0)
			return (EFAULT);
		if (dmat->boundary)
			len = MIN(len, dmat->boundary - (pa & (dmat->boundary - 1)));
		if (pa > dmat->lowaddr || len - 1 > dmat->lowaddr - pa)
			return (EFBIG);
		/* Join adjacent pages only within the same DMA boundary. */
		if (seg == NULL || pa != seg->ds_addr + seg->ds_len ||
		    seg->ds_len == dmat->maxsegsz ||
		    (dmat->boundary && (pa & (dmat->boundary - 1)) == 0)) {
			if (*nsegs == maxsegs || (pa & (dmat->alignment - 1)))
				return (EFBIG);
			seg = &segs[(*nsegs)++];
			seg->ds_addr = pa;
			seg->ds_len = 0;
		}
		len = MIN(len, dmat->maxsegsz - seg->ds_len);
		seg->ds_len += len;
		va += len;
		buflen -= len;
	}
	return (0);
}

int
bus_dmamap_load(bus_dma_tag_t dmat, bus_dmamap_t map, void *buf,
    bus_size_t buflen, bus_dmamap_callback_t *callback,
    void *callback_arg, int flags __unused)
{
	int nseg = 0, error;

	if (dmat == NULL || map == NULL || map->dmat != dmat || buflen == 0)
		error = EINVAL;
	else if (buflen > dmat->maxsize)
		error = EFBIG;
	else
		error = load_buffer(dmat, kernel_pmap, (vm_offset_t)buf,
		    buflen, map->segments, dmat->nsegments, &nseg);
	if (callback != NULL)
		callback(callback_arg, error ? NULL : map->segments,
		    error ? 0 : nseg, error);
	return (error);
}

int
bus_dmamap_load_mbuf(bus_dma_tag_t dmat, bus_dmamap_t map,
    struct mbuf *mbuf, bus_dmamap_callback2_t *callback,
    void *callback_arg, int flags)
{
	int error, nsegs = 0;

	if (dmat == NULL || map == NULL)
		error = EINVAL;
	else
		error = bus_dmamap_load_mbuf_segment(dmat, map, mbuf,
		    map->segments, dmat->nsegments, &nsegs, flags);
	if (callback != NULL)
		callback(callback_arg, error ? NULL : map->segments, nsegs,
		    error ? 0 : mbuf->m_pkthdr.len, error);
	return (error);
}

int
bus_dmamap_load_mbuf_segment(bus_dma_tag_t dmat, bus_dmamap_t map,
    struct mbuf *mbuf, bus_dma_segment_t *segs, int maxsegs,
    int *nsegs, int flags __unused)
{
	struct mbuf *m;
	int error, count = 0, resid;

	if (nsegs == NULL)
		return (EINVAL);
	*nsegs = 0;
	if (dmat == NULL || map == NULL || map->dmat != dmat ||
	    mbuf == NULL || !(mbuf->m_flags & M_PKTHDR) ||
	    segs == NULL || maxsegs < 1)
		return (EINVAL);

	resid = mbuf->m_pkthdr.len;
	if (resid <= 0 || resid > dmat->maxsize)
		return (EINVAL);
	maxsegs = MIN(maxsegs, dmat->nsegments);
	for (m = mbuf; m != NULL; m = m->m_next) {
		if (m->m_len == 0)
			continue;
		if (m->m_len < 0 || m->m_len > resid)
			return (EINVAL);
		error = load_buffer(dmat, kernel_pmap, mtod(m, vm_offset_t),
		    m->m_len, segs, maxsegs, &count);
		if (error)
			return (error);
		resid -= m->m_len;
	}
	if (resid != 0)
		return (EINVAL);
	*nsegs = count;
	return (0);
}

/*
 * Note: bus_dmamap_load_mbuf_defrag() is implemented in kern/subr_busdma.c
 * using bus_dmamap_load_mbuf_segment() from above.
 */

int
bus_dmamap_load_uio(bus_dma_tag_t dmat, bus_dmamap_t map,
    struct uio *uio, bus_dmamap_callback2_t *callback,
    void *callback_arg, int flags __unused)
{
	pmap_t pmap = kernel_pmap;
	bus_size_t resid;
	int i, nsegs = 0, error = 0;

	if (dmat == NULL || map == NULL || map->dmat != dmat ||
	    uio == NULL || uio->uio_iov == NULL) {
		error = EINVAL;
		goto out;
	}
	if (uio->uio_segflg == UIO_USERSPACE) {
		struct thread *td = uio->uio_td;

		if (td == NULL || td->td_proc == NULL) {
			error = EINVAL;
			goto out;
		}
		pmap = vmspace_pmap(td->td_proc->p_vmspace);
	} else if (uio->uio_segflg != UIO_SYSSPACE) {
		error = EINVAL;
		goto out;
	}
	resid = uio->uio_resid;
	if (resid > dmat->maxsize) {
		error = EFBIG;
		goto out;
	}
	for (i = 0; i < uio->uio_iovcnt && resid; i++) {
		struct iovec *iov = &uio->uio_iov[i];
		bus_size_t len = MIN(resid, iov->iov_len);

		error = load_buffer(dmat, pmap, (vm_offset_t)iov->iov_base,
		    len, map->segments, dmat->nsegments, &nsegs);
		if (error)
			goto out;
		resid -= len;
	}
	if (resid)
		error = EINVAL;
out:
	if (callback != NULL)
		callback(callback_arg, error ? NULL : map->segments,
		    error ? 0 : nsegs, error ? 0 : uio->uio_resid, error);
	return (error);
}

int
bus_dmamap_load_ccb(bus_dma_tag_t dmat, bus_dmamap_t map,
    union ccb *ccb, bus_dmamap_callback_t *callback,
    void *callback_arg, int flags)
{
	int error;

	if (dmat == NULL || map == NULL || map->dmat != dmat || ccb == NULL)
		error = EINVAL;
	else if ((ccb->ccb_h.flags & CAM_DIR_MASK) == CAM_DIR_NONE)
		error = 0;
	else if (ccb->ccb_h.func_code != XPT_SCSI_IO &&
	    ccb->ccb_h.func_code != XPT_CONT_TARGET_IO)
		error = EINVAL;
	else if (ccb->ccb_h.flags & (CAM_SCATTER_VALID | CAM_DATA_PHYS))
		error = EOPNOTSUPP;
	else
		return (bus_dmamap_load(dmat, map, ccb->csio.data_ptr,
		    ccb->csio.dxfer_len, callback, callback_arg, flags));

	if (callback != NULL)
		callback(callback_arg, NULL, 0, error);
	return (error);
}

void
_bus_dmamap_sync(bus_dma_tag_t dmat __unused, bus_dmamap_t map __unused,
    bus_dmasync_op_t op __unused)
{
	/* Order coherent DMA buffers against device register accesses. */
	__asm __volatile("dmb osh" ::: "memory");
}

void
_bus_dmamap_unload(bus_dma_tag_t dmat __unused, bus_dmamap_t map __unused)
{
	/* Direct mappings hold no resources. */
}

/*
 * Note: bus_dmamem_coherent() and bus_dmamem_coherent_any() are
 * implemented in kern/subr_busdma.c using the primitives above.
 */
