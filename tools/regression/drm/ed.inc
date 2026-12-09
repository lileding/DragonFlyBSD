#include <linux/i2c.h>
#include <drm/drm_edid.h>
#include <drm/drm_probe_helper.h>
#include <drm/display/drm_dp_helper.h>
static u8 rom[384], dpcd[768] = {0x14, 0x14, 4};
static int present = 1, retry = 1, defer = 1, seg, off8, reads, segments;
static void
ckblock(u8 *x)
{
	u8 sum = 0;
	for (int i = 0; i < 127; i++)
		sum += x[i];
	x[127] = -sum;
}
static void
image(int n)
{
	static const u8 base[] = {0, 255, 255, 255, 255, 255, 255, 0, 0x4c, 0x2d, 1, 0,
	    1, 0, 0, 0, 1, 30, 1, 3, 0x80, 30, 20, 120, 2};
	static const u8 timing[] = {0xd6, 9, 0x80, 0xa0, 0x20, 0xe0, 0x2d, 0x10, 0x10,
	    0x60, 0xa2, 0, 0x2c, 0xc8, 0x10, 0, 0, 0x18};
	memset(rom, 0, sizeof(rom));
	memcpy(rom, base, sizeof(base));
	memset(rom + 38, 1, 16);
	memcpy(rom + 54, timing, sizeof(timing));
	for (int i = 72; i < 126; i += 18)
		rom[i + 3] = 0x10;
	rom[126] = n;
	ckblock(rom);
	rom[128] = 2;
	rom[129] = 3;
	rom[130] = 6;
	rom[132] = 0x41;
	rom[133] = 1;
	ckblock(rom + 128);
	rom[256] = 0x70;
	rom[257] = 2;
	ckblock(rom + 256);
	seg = 0;
	off8 = 0;
}
static int
direct(struct i2c_adapter *a, struct i2c_msg *m, int n)
{
	if (!present)
		return -ENXIO;
	if (retry) {
		retry = 0;
		return -EAGAIN;
	}
	int pos = 0;
	for (int i = 0; i < n; i++) {
		if (m[i].addr == 0x30)
			pos = 256 * m[i].buf[0];
		else if (m[i].addr != 0x50)
			return -ENXIO;
		else if (m[i].flags & I2C_M_RD) {
			if (pos + m[i].len > sizeof(rom))
				return -EIO;
			memcpy(m[i].buf, rom + pos, m[i].len);
		} else
			pos += m[i].buf[0];
	}
	return n;
}
static const struct i2c_algorithm algo = {.master_xfer = direct};
static struct i2c_adapter bus = {.algo = &algo, .retries = 3, .name = "ddctest"};
static ssize_t
xfer(struct drm_dp_aux *aux, struct drm_dp_aux_msg *m)
{
	u8 req = m->request & ~DP_AUX_I2C_MOT;
	m->reply = 0;
	if (req == DP_AUX_NATIVE_READ || req == DP_AUX_NATIVE_WRITE) {
		if (defer) {
			defer = 0;
			m->reply = DP_AUX_NATIVE_REPLY_DEFER;
			return 0;
		}
		if (m->address + m->size > sizeof(dpcd))
			return -EIO;
		if (req == DP_AUX_NATIVE_READ)
			memcpy(m->buffer, dpcd + m->address, m->size);
		else
			memcpy(dpcd + m->address, m->buffer, m->size);
		return m->size;
	}
	if (!present) {
		m->reply = DP_AUX_I2C_REPLY_NACK;
		return 0;
	}
	if (!m->size) {
		if (!(m->request & DP_AUX_I2C_MOT))
			seg = 0;
		return 0;
	}
	if (req == DP_AUX_I2C_WRITE) {
		if (m->address == 0x30) {
			seg = *(u8 *)m->buffer;
			segments++;
		} else if (m->address == 0x50)
			off8 = *(u8 *)m->buffer;
		else
			return -EIO;
	} else if (req == DP_AUX_I2C_READ) {
		if (m->size > 16 || 256 * seg + off8 + m->size > sizeof(rom))
			return -EIO;
		memcpy(m->buffer, rom + 256 * seg + off8, m->size);
		off8 += m->size;
		reads++;
	} else
		return -EIO;
	return m->size;
}
static struct drm_dp_aux aux = {.dev = &hw, .name = "testaux", .transfer = xfer};
#include "gpio.inc"
#include "dp.inc"
static int
testedid(void)
{
	u8 v = 0;
	const struct drm_edid *ed;
	image(2);
	OK(test_gpio());
	bus.timeout = hz;
	OK(i2c_add_adapter(&bus));
	ed = drm_edid_read_ddc(&con, &bus);
	CK(ed && drm_edid_valid(ed) && !memcmp(drm_edid_raw(ed), rom, 384) && !retry);
	drm_edid_free(ed);
	i2c_del_adapter(&bus);
	kprintf("EDID PASS direct DDC and EAGAIN retry\n");
	CK(drm_dp_dpcd_readb(&aux, 0, &v) == 1 && v == 0x14 && !defer);
	CK(drm_dp_dpcd_writeb(&aux, 0x100, 0x0a) == 1 && dpcd[0x100] == 0x0a);
	ed = drm_edid_read(&con);
	CK(ed && drm_edid_valid(ed) && segments && reads >= 24 &&
	    !memcmp(drm_edid_raw(ed), rom, 384));
	drm_edid_free(ed);
	kprintf("EDID PASS DPCD DEFER/read/write and segmented AUX reads=%d\n", reads);
	OK(test_dp());
	rom[257] ^= 1;
	ed = drm_edid_read(&con);
	CK(ed);
	CK(drm_edid_raw(ed)->extensions == 1 &&
	    !memcmp((u8 *)drm_edid_raw(ed) + 128, rom + 128, 128) &&
	    drm_edid_valid(ed));
	drm_edid_free(ed);
	kprintf("EDID PASS invalid extension removed, valid CTA preserved\n");
	image(1);
	rom[130] = 9;
	rom[132] = 0xe2;
	rom[133] = 0x78;
	rom[134] = 2;
	rom[135] = 0x41;
	rom[136] = 1;
	ckblock(rom + 128);
	ed = drm_edid_read(&con);
	CK(ed && drm_edid_valid(ed) && !memcmp(drm_edid_raw(ed), rom, 384));
	drm_edid_free(ed);
	kprintf("EDID PASS HF-EEODB extension growth\n");
	image(1);
	rom[130] = 8;
	rom[134] = 0x41;
	rom[135] = 16;
	ckblock(rom + 128);
	ed = drm_edid_read(&con);
	CK(ed && drm_edid_valid(ed));
	OK(drm_edid_connector_update(&con, ed));
	drm_edid_free(ed);
	CK(con.display_info.vics_len == 2 && con.display_info.vics[0] == 1 &&
	    con.display_info.vics[1] == 16);
	OK(drm_edid_connector_update(&con, NULL));
	CK(!con.display_info.vics_len);
	kprintf("EDID PASS multiple CTA video data blocks and reset\n");
	image(1);
	return 0;
}
