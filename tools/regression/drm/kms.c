#include <sys/types.h>
#include <sys/ioctl.h>
#include <stdio.h>
#include <stdint.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/event.h>
#include <poll.h>
#include <sys/mman.h>
#include <string.h>
#include <drm.h>
#include <drm_fourcc.h>
static uint32_t
prop(int f, uint32_t obj, uint32_t type, const char *name)
{
	uint32_t ids[64];
	uint64_t vals[64];
	struct drm_mode_obj_get_properties a = {.obj_id = obj,
	    .obj_type = type,
	    .props_ptr = (uintptr_t)ids,
	    .prop_values_ptr = (uintptr_t)vals,
	    .count_props = 64};
	if (ioctl(f, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &a) || a.count_props > 64)
		return 0;
	for (int j = 0; j < a.count_props; j++) {
		struct drm_mode_get_property g = {.prop_id = ids[j]};
		if (!ioctl(f, DRM_IOCTL_MODE_GETPROPERTY, &g) && !strcmp(name, g.name))
			return ids[j];
	}
	return 0;
}
struct ev {
	uint32_t type, len;
	uint64_t user;
	uint32_t sec, usec, seq, id;
};
struct seq {
	uint32_t id, flags;
	uint64_t seq, user;
};
struct waitv {
	uint32_t type, seq;
	uint64_t user, pad;
};
struct res {
	uint64_t ids[4];
	uint32_t n[4], dims[4];
};
struct cap {
	uint64_t id, value;
};
struct req {
	uint32_t flags, count;
	uint64_t objs, counts, props, values, reserved, user;
};
#define CK(x)                                                                          \
	do {                                                                           \
		if (!(x)) {                                                            \
			printf("KMS USER FAIL line %d %s errno=%d fd=%d\n", __LINE__,  \
			    #x, errno, fd);                                            \
			return 1;                                                      \
		}                                                                      \
	} while (0)
int
main(void)
{
	int helper = open("/dev/kmstest", O_RDWR), fd = -2;
	int f = open("/dev/dri/card0", O_RDWR | O_NONBLOCK);
	struct cap cap = {3, 1};
	struct ev e;
	struct kevent kn;
	struct timespec ts = {2, 0};
	int kq = kqueue();
	setbuf(stdout, NULL);
	CK(f >= 0 && helper >= 0 && kq >= 0);
	for (int i = 0; i < 2; i++) {
		CK(ioctl(helper, _IOR('Z', 6, int), &fd) == 0);
		struct pollfd fence = {fd, POLLIN, 0};
		CK(poll(&fence, 1, 0) == 0);
		EV_SET(&kn, fd, EVFILT_READ, EV_ADD | EV_ONESHOT, 0, 0, NULL);
		CK(kevent(kq, &kn, 1, NULL, 0, NULL) == 0);
		if (i == 0)
			CK(close(fd) == 0);
		CK(ioctl(helper, _IO('Z', 7)) == 0);
		if (i == 1) {
			CK(kevent(kq, NULL, 0, &kn, 1, &ts) == 1 && kn.ident == fd &&
			    kn.filter == EVFILT_READ && kn.data == 1);
			CK(poll(&fence, 1, 0) == 1 && fence.revents == POLLIN);
			CK(close(fd) == 0);
		}
	}
	printf("FENCEFD PASS pending, close before signal, kevent and poll\n");
	CK(ioctl(f, _IOW('d', 0x0d, struct cap), &cap) == 0);
	uint64_t nv[2] = {0};
	CK(ioctl(f, _IOWR('d', 0x40, uint64_t), nv) == -1 && errno == EINVAL);
	nv[0] = 0x1234;
	CK(ioctl(f, _IOW('d', 0x40, uint64_t), nv) == 0);
	CK(ioctl(f, _IOR('d', 0x40, uint64_t[2]), nv) == -1 && errno == EINVAL);
	CK(ioctl(f, _IOWR('d', 0x40, uint64_t[2]), nv) == 0);
	uint32_t *np = mmap(NULL, 8192, PROT_READ | PROT_WRITE, MAP_SHARED, f, nv[1]);
	CK(np != MAP_FAILED);
	struct drm_gem_close nvclose = {.handle = nv[0]};
	CK(ioctl(f, DRM_IOCTL_GEM_CLOSE, &nvclose) == 0);
	np[0] = 0x12345678;
	np[2047] = 0xabcdef01;
	CK(np[0] == 0x12345678 && np[2047] == 0xabcdef01);
	CK(munmap(np, 8192) == 0);
	printf("NVBO PASS sized ioctl, GART, pin, mmap and close before fault\n");
	CK(read(f, &e, sizeof(e)) == -1 && errno == EAGAIN);
	EV_SET(&kn, f, EVFILT_READ, EV_ADD, 0, 0, NULL);
	CK(kevent(kq, &kn, 1, NULL, 0, NULL) == 0);
	printf("NODE PASS open, atomic cap, nonblocking read, kevent registration\n");
	uint32_t v[7], cnt[] = {2, 1};

	struct res res = {0};
	uint32_t ids[4] = {0};
	CK(ioctl(f, _IOWR('d', 0xa0, struct res), &res) == 0);
	CK(res.n[1] == 1 && res.n[2] == 1 && res.n[3] == 1);
	for (int i = 1; i < 4; i++)
		res.ids[i] = (uintptr_t)&ids[i];
	CK(ioctl(f, _IOWR('d', 0xa0, struct res), &res) == 0 && ids[1] != 0 && ids[2] &&
	    ids[3]);
	printf("NODE PASS GETRESOURCES crtc=%u connector=%u encoder=%u\n", ids[1],
	    ids[2], ids[3]);
	v[1] = ids[1];
	struct drm_mode_get_plane_res planes = {
	    .plane_id_ptr = (uintptr_t)v, .count_planes = 1};
	CK(ioctl(f, DRM_IOCTL_MODE_GETPLANERESOURCES, &planes) == 0 &&
	    planes.count_planes == 1 && v[0]);
	v[2] = prop(f, v[0], DRM_MODE_OBJECT_PLANE, "FB_ID");
	v[3] = prop(f, v[1], DRM_MODE_OBJECT_CRTC, "OUT_FENCE_PTR");
	v[4] = prop(f, v[0], DRM_MODE_OBJECT_PLANE, "SRC_W");
	CK(v[2] && v[3] && v[4]);
	struct drm_get_cap dc = {.capability = DRM_CAP_DUMB_BUFFER};
	CK(ioctl(f, DRM_IOCTL_GET_CAP, &dc) == 0 && dc.value == 1);
	printf("DUMB PASS plane/property discovery and capability\n");
	uint32_t *pix[2];
	struct drm_mode_create_dumb db[2] = {0};
	for (int i = 0; i < 2; i++) {
		db[i].width = 640;
		db[i].height = 480;
		db[i].bpp = 32;
		CK(ioctl(f, DRM_IOCTL_MODE_CREATE_DUMB, &db[i]) == 0 &&
		    db[i].pitch == 2560 && db[i].size == 1228800);
		struct drm_mode_map_dumb map = {.handle = db[i].handle};
		CK(ioctl(f, DRM_IOCTL_MODE_MAP_DUMB, &map) == 0);
		pix[i] = mmap(NULL, db[i].size, PROT_READ | PROT_WRITE, MAP_SHARED, f,
		    map.offset);
		CK(pix[i] != MAP_FAILED && !pix[i][0] && !pix[i][640 * 480 - 1]);
		struct drm_mode_fb_cmd2 add = {.width = 640,
		    .height = 480,
		    .pixel_format = DRM_FORMAT_XRGB8888,
		    .handles = {db[i].handle},
		    .pitches = {db[i].pitch}};
		CK(ioctl(f, DRM_IOCTL_MODE_ADDFB2, &add) == 0 && add.fb_id);
		v[5 + i] = add.fb_id;
		struct drm_mode_fb_cmd2 get = {.fb_id = add.fb_id};
		CK(ioctl(f, DRM_IOCTL_MODE_GETFB2, &get) == 0 && get.handles[0] &&
		    get.handles[0] != db[i].handle && get.pitches[0] == 2560 &&
		    get.pixel_format == add.pixel_format);
		struct drm_mode_map_dumb alias = {.handle = get.handles[0]};
		CK(ioctl(f, DRM_IOCTL_MODE_MAP_DUMB, &alias) == 0);
		uint32_t *second = mmap(NULL, db[i].size, PROT_READ | PROT_WRITE,
		    MAP_SHARED, f, alias.offset);
		CK(second != MAP_FAILED);
		second[640 * 480 - 1] = 0x11223344;
		CK(pix[i][640 * 480 - 1] == 0x11223344);
		CK(munmap(second, db[i].size) == 0);
		struct drm_gem_close gc = {.handle = get.handles[0]};
		CK(ioctl(f, DRM_IOCTL_GEM_CLOSE, &gc) == 0);
		struct drm_mode_destroy_dumb del = {.handle = db[i].handle};
		CK(ioctl(f, DRM_IOCTL_MODE_DESTROY_DUMB, &del) == 0);
	}
	printf("DUMB PASS 2x CREATE, MAP, mmap, ADDFB2, GETFB2, GEM_CLOSE, DESTROY "
	       "before draw\n");
	int ctl = open("/dev/devctl", O_RDONLY | O_NONBLOCK);
	CK(ctl >= 0);
	char msg[512];
	ssize_t bytes;
	while (read(ctl, msg, sizeof(msg)) > 0) {
	}
	int state[] = {1, 0, 0, 1, 1};
	for (int h = 0; h < 5; h++) {
		int val = state[h];
		CK(ioctl(helper, _IOW('Z', 5, int), &val) == 0);
		int seen = 0;
		while ((bytes = read(ctl, msg, sizeof(msg) - 1)) > 0) {
			msg[bytes] = 0;
			if (strstr(msg, "system=DRM subsystem=KMS type=HOTPLUG")) {
				seen++;
				printf("HPD %s", msg);
			}
		}
		CK(seen == (h == 1 || h == 3));
		struct drm_mode_get_connector test = {.connector_id = ids[2]};
		CK(ioctl(f, DRM_IOCTL_MODE_GETCONNECTOR, &test) == 0);
		printf("HPD state=%d connection=%u modes=%u\n", val, test.connection,
		    test.count_modes);
		CK(test.connection == (val ? 1 : 2) &&
		    (val ? test.count_modes > 0 : !test.count_modes));
		uint32_t pr[64], blobid = 0;
		uint64_t pv[64];
		struct drm_mode_obj_get_properties o = {.obj_id = ids[2],
		    .obj_type = DRM_MODE_OBJECT_CONNECTOR,
		    .props_ptr = (uintptr_t)pr,
		    .prop_values_ptr = (uintptr_t)pv,
		    .count_props = 64};
		CK(ioctl(f, DRM_IOCTL_MODE_OBJ_GETPROPERTIES, &o) == 0 &&
		    o.count_props <= 64);
		uint32_t id = prop(f, ids[2], DRM_MODE_OBJECT_CONNECTOR, "EDID");
		CK(id);
		for (int j = 0; j < o.count_props; j++)
			if (pr[j] == id)
				blobid = pv[j];
		CK(!!blobid == val);
		if (val) {
			uint8_t ed[256];
			struct drm_mode_get_blob g = {.blob_id = blobid,
			    .length = sizeof(ed),
			    .data = (uintptr_t)ed};
			CK(ioctl(f, DRM_IOCTL_MODE_GETPROPBLOB, &g) == 0 &&
			    g.length == 256 && ed[126] == 1 && ed[128] == 2 &&
			    ed[133] == 1);
			for (int j = 0; j < 2; j++) {
				uint8_t sum = 0;
				for (int k = 0; k < 128; k++)
					sum += ed[j * 128 + k];
				CK(!sum);
			}
		}
	}
	close(ctl);
	printf("HPD PASS devctl change-only events, disconnect, reconnect, EDID "
	       "property and modes\n");
	struct drm_mode_get_connector co = {.connector_id = ids[2]};
	CK(ioctl(f, DRM_IOCTL_MODE_GETCONNECTOR, &co) == 0 && co.count_modes > 0 &&
	    co.count_modes <= 64);
	struct drm_mode_modeinfo mode = {0}, modes[64];
	co.modes_ptr = (uintptr_t)modes;
	co.count_encoders = co.count_props = 0;
	CK(ioctl(f, DRM_IOCTL_MODE_GETCONNECTOR, &co) == 0 && co.count_modes <= 64);
	for (int j = 0; j < co.count_modes; j++)
		if (modes[j].hdisplay == 640 && modes[j].vdisplay == 480) {
			mode = modes[j];
			break;
		}
	CK(mode.clock && mode.hdisplay == 640 && mode.vdisplay == 480);
	struct drm_mode_create_blob blob = {
	    .data = (uintptr_t)&mode, .length = sizeof(mode)};
	CK(ioctl(f, DRM_IOCTL_MODE_CREATEPROPBLOB, &blob) == 0);
	uint32_t objects[] = {ids[2], v[1], v[0]}, counts[] = {1, 2, 10};
	uint32_t keys[13] = {prop(f, ids[2], DRM_MODE_OBJECT_CONNECTOR, "CRTC_ID"),
	    prop(f, v[1], DRM_MODE_OBJECT_CRTC, "MODE_ID"),
	    prop(f, v[1], DRM_MODE_OBJECT_CRTC, "ACTIVE")};
	const char *names[] = {"FB_ID", "CRTC_ID", "SRC_X", "SRC_Y", "SRC_W", "SRC_H",
	    "CRTC_X", "CRTC_Y", "CRTC_W", "CRTC_H"};
	for (int i = 0; i < 10; i++)
		keys[3 + i] = prop(f, v[0], DRM_MODE_OBJECT_PLANE, names[i]);
	for (int i = 0; i < 13; i++)
		CK(keys[i]);
	uint64_t values[] = {v[1], blob.blob_id, 1, v[6], v[1], 0, 0, 640 << 16,
	    480 << 16, 0, 0, 640, 480};
	struct drm_mode_atomic set = {
	    .flags = DRM_MODE_ATOMIC_ALLOW_MODESET | DRM_MODE_ATOMIC_TEST_ONLY,
	    .count_objs = 3,
	    .objs_ptr = (uintptr_t)objects,
	    .count_props_ptr = (uintptr_t)counts,
	    .props_ptr = (uintptr_t)keys,
	    .prop_values_ptr = (uintptr_t)values};
	for (unsigned k = 0; k < 640 * 480; k++)
		pix[1][k] = 0x66000000u ^ k;
	CK(ioctl(f, DRM_IOCTL_MODE_ATOMIC, &set) == 0);
	set.flags = DRM_MODE_ATOMIC_ALLOW_MODESET;
	CK(ioctl(f, DRM_IOCTL_MODE_ATOMIC, &set) == 0);
	struct drm_mode_destroy_blob drop = {.blob_id = blob.blob_id};
	CK(ioctl(f, DRM_IOCTL_MODE_DESTROYPROPBLOB, &drop) == 0);
	printf("DUMB PASS userspace GETCONNECTOR, MODE_ID blob, TEST_ONLY, initial "
	       "modeset %s\n",
	    mode.name);
	uint32_t props[] = {v[2], v[4], v[3]};
	uint64_t vals[] = {v[5], 641 << 16, (uintptr_t)&fd};
	struct req r = {0, 2, (uintptr_t)v, (uintptr_t)cnt, (uintptr_t)props,
	    (uintptr_t)vals, 0, 0};
	unsigned long cmd = _IOWR('d', 0xbc, struct req);
	struct seq q = {v[1], 0, 0, 0};
	CK(ioctl(f, _IOWR('d', 0x3b, struct seq), &q) == 0 && q.flags);
	printf("VBL initial seq=%lu\n", (unsigned long)q.seq);
	q.flags = 1;
	q.seq = 2;
	q.user = 0xc0ffee;
	CK(ioctl(f, _IOWR('d', 0x3c, struct seq), &q) == 0);
	CK(kevent(kq, NULL, 0, &kn, 1, &ts) == 1 && kn.data == sizeof(e));
	CK(read(f, &e, sizeof(e)) == sizeof(e) && e.type == 3 && e.user == q.user &&
	    e.len == 32);
	uint64_t delivered;
	__builtin_memcpy(&delivered, &e.seq, 8);
	CK(delivered >= q.seq);
	struct waitv w = {0x4000001, 1, 0xabcdef, 0};
	CK(ioctl(f, _IOWR('d', 0x3a, struct waitv), &w) == 0);
	struct pollfd pollfd = {f, POLLIN, 0};
	CK(poll(&pollfd, 1, 2000) == 1 && (pollfd.revents & POLLIN));
	CK(read(f, &e, sizeof(e)) == sizeof(e) && e.type == 1 && e.id == v[1] &&
	    e.user == 0xabcdef);
	printf("VBL PASS GET/QUEUE_SEQUENCE, WAIT_VBLANK, kqueue, poll, read\n");
	CK(ioctl(f, cmd, &r) == -1 && errno == ENOSPC && fd == -1);
	vals[1] = 640 << 16;
	r.flags = 0x100;
	fd = -2;
	CK(ioctl(f, cmd, &r) == 0 && fd == -1);
	printf("KMS USER PASS rollback and TEST_ONLY\n");
	uint32_t prev = e.seq;
	for (int i = 0; i < 16; i++) {
		for (unsigned k = 0; k < 640 * 480; k++)
			pix[i & 1][k] = 0x55000000u ^ (i << 20) ^ k;
		vals[0] = v[5 + (i & 1)];
		r.flags = 1 | ((i & 1) ? 0x200 : 0);
		r.user = 0xaabb0000 + i;
		fd = -2;
		CK(ioctl(f, cmd, &r) == 0 && fd >= 0);
		CK((fcntl(fd, F_GETFD) & FD_CLOEXEC) != 0);
		struct pollfd ready = {fd, POLLIN, 0};
		CK(poll(&ready, 1, 2000) == 1 && ready.revents == POLLIN);
		CK(ioctl(helper, _IOW('Z', 3, int), &fd) == 0);
		CK(kevent(kq, NULL, 0, &kn, 1, &ts) == 1 && kn.data == sizeof(e));
		CK(read(f, &e, sizeof(e)) == sizeof(e) && e.type == 2 && e.id == v[1] &&
		    e.user == r.user && e.len == 32);
		CK(e.seq > prev && e.usec < 1000000);
		prev = e.seq;
		CK(close(fd) == 0);
	}
	printf("KMS USER PASS 16 atomic flips, OUT_FENCE_PTR, CLOEXEC, signal and "
	       "close\n");
	struct ev batch[128];
	unsigned long queue = _IOWR('d', 0x3c, struct seq);
	for (int i = 0; i < 128; i++) {
		q.flags = 1;
		q.seq = 0;
		q.user = 1000 + i;
		CK(ioctl(f, queue, &q) == 0);
	}
	q.seq = 0;
	CK(ioctl(f, queue, &q) == -1 && errno == ENOMEM);
	struct pollfd full = {f, POLLIN | POLLOUT, 0};
	CK(poll(&full, 1, 0) == 1 &&
	    (full.revents & (POLLIN | POLLOUT)) == (POLLIN | POLLOUT));
	CK(read(f, &e, 12) == 0);
	CK(kevent(kq, NULL, 0, &kn, 1, &ts) == 1 && kn.data == 4096);
	CK(read(f, batch, sizeof(batch)) == 4096);
	for (int i = 0; i < 128; i++)
		CK(batch[i].type == 3 && batch[i].user == 1000 + i);
	CK(read(f, &e, sizeof(e)) == -1 && errno == EAGAIN);
	q.seq = 0;
	CK(ioctl(f, queue, &q) == 0);
	CK(read(f, &e, sizeof(e)) == 32);
	printf("NODE PASS 128 events, queue full, short read, batch order, reuse\n");
	int other = open("/dev/dri/card0", O_RDWR);
	CK(other >= 0);
	CK(ioctl(other, _IOW('d', 0x0d, struct cap), &cap) == 0);
	CK(ioctl(other, cmd, &r) == -1 && errno == EACCES);
	q.seq = 2;
	q.user = 555;
	CK(ioctl(other, queue, &q) == 0);
	alarm(4);
	CK(read(other, &e, sizeof(e)) == 32 && e.user == 555);
	alarm(0);
	q.seq = 2;
	q.user = 556;
	CK(ioctl(other, queue, &q) == 0);
	close(other);
	q.seq = 4;
	q.user = 557;
	CK(ioctl(f, queue, &q) == 0);
	CK(kevent(kq, NULL, 0, &kn, 1, &ts) == 1 && kn.data == 32);
	CK(read(f, &e, sizeof(e)) == 32 && e.user == 557);
	printf("NODE PASS non-master denied, blocking read, close pending, isolated "
	       "delivery\n");
	struct pollfd out = {f, POLLIN | POLLOUT, 0};
	int n = poll(&out, 1, 0);
	printf("NODE poll n=%d revents=%x\n", n, out.revents);
	EV_SET(&kn, f, EVFILT_WRITE, EV_ADD | EV_ONESHOT, 0, 0, NULL);
	CK(kevent(kq, &kn, 1, NULL, 0, NULL) == 0);
	CK(kevent(kq, NULL, 0, &kn, 1, &ts) == 1 && kn.filter == EVFILT_WRITE);
	CK(n == 1 && out.revents == POLLOUT);
	printf("NODE PASS poll POLLOUT and EVFILT_WRITE\n");
	struct drm_mode_create_dumb tmp = {.width = 64, .height = 16, .bpp = 32};
	CK(ioctl(f, DRM_IOCTL_MODE_CREATE_DUMB, &tmp) == 0 && tmp.size == 4096);
	struct drm_mode_fb_cmd2 a = {.width = 60,
	    .height = 16,
	    .pixel_format = DRM_FORMAT_XRGB8888,
	    .handles = {tmp.handle},
	    .pitches = {256},
	    .offsets = {16}};
	CK(ioctl(f, DRM_IOCTL_MODE_ADDFB2, &a) == 0);
	CK(ioctl(f, DRM_IOCTL_MODE_RMFB, &a.fb_id) == 0);
	a.fb_id = 0;
	a.offsets[0] = 20;
	int status = ioctl(f, DRM_IOCTL_MODE_ADDFB2, &a);
	printf("LAYOUT expected EINVAL result=%d errno=%d\n", status, errno);
	CK(status == -1 && errno == EINVAL);
	struct drm_mode_fb_cmd legacy = {.width = 64,
	    .height = 16,
	    .bpp = 32,
	    .depth = 24,
	    .pitch = 256,
	    .handle = tmp.handle};
	CK(ioctl(f, DRM_IOCTL_MODE_ADDFB, &legacy) == 0);
	struct drm_mode_fb_cmd old = {.fb_id = legacy.fb_id};
	CK(ioctl(f, DRM_IOCTL_MODE_GETFB, &old) == 0 && old.handle &&
	    old.handle != tmp.handle && old.width == 64 && old.depth == 24);
	struct drm_gem_close gc = {.handle = old.handle};
	CK(ioctl(f, DRM_IOCTL_GEM_CLOSE, &gc) == 0);
	CK(ioctl(f, DRM_IOCTL_MODE_RMFB, &legacy.fb_id) == 0);
	printf("DUMB PASS legacy ADDFB/GETFB and mapped aliases\n");
	struct drm_mode_destroy_dumb del = {.handle = tmp.handle};
	CK(ioctl(f, DRM_IOCTL_MODE_DESTROY_DUMB, &del) == 0);
	CK(ioctl(f, DRM_IOCTL_MODE_RMFB, &v[5]) == 0);
	struct drm_mode_closefb cls = {.fb_id = v[6]};
	CK(ioctl(f, DRM_IOCTL_MODE_CLOSEFB, &cls) == 0);
	for (int i = 0; i < 2; i++)
		CK(munmap(pix[i], db[i].size) == 0);
	printf("DUMB PASS exact fit, padded pitch, offset, RMFB, CLOSEFB and munmap\n");
	close(kq);
	close(f);
	f = open("/dev/dri/card0", O_RDWR);
	CK(f >= 0);
	CK(ioctl(f, _IOW('d', 0x0d, struct cap), &cap) == 0);
	r.flags = 0x100;
	CK(ioctl(f, cmd, &r) == 0);
	close(f);
	printf("NODE PASS reopen master and atomic check\n");
	CK(ioctl(helper, _IO('Z', 4)) == 0);
	close(helper);
	return 0;
}
