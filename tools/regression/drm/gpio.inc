#include <linux/i2c-algo-bit.h>

/* A DDC sink driven by GPIO edges, independent of the adapter algorithm. */
struct sink {
	int sda, scl, active, address, bit, byte, reply, offset, segment;
	int starts, stops, nacks, pre, post, stretch, absent;
};

static void
sink_data(void *data, int high)
{
	struct sink *s = data;
	if (s->scl && s->sda != high) {
		if (high) {
			s->stops++;
			s->active = 0;
			s->segment = 0;
		} else {
			s->starts++;
			s->active = 1;
			s->address = -1;
			s->bit = 0;
			s->byte = 0;
		}
	}
	s->sda = high;
}
static void
sink_clock(void *data, int high)
{
	struct sink *s = data;
	int edge = high && !s->scl;
	s->scl = high;
	if (!edge || !s->active)
		return;
	if (s->bit < 8) {
		if (s->address == 0xa1) {
			int pos = 256 * s->segment + s->offset;
			s->reply =
			    pos < sizeof(rom) ? (rom[pos] >> (7 - s->bit)) & 1 : 1;
		} else
			s->byte = (s->byte << 1) | s->sda;
		s->bit++;
		return;
	}
	s->reply = s->absent;
	if (s->address < 0) {
		s->address = s->byte;
		if (s->address != 0xa0 && s->address != 0xa1 && s->address != 0x60)
			s->reply = 1;
	} else if (s->address == 0x60)
		s->segment = s->byte;
	else if (s->address == 0xa0)
		s->offset = s->byte;
	else {
		s->offset++;
		s->nacks += s->sda;
	}
	s->bit = 0;
	s->byte = 0;
}
static int
sink_getdata(void *data)
{
	return ((struct sink *)data)->reply;
}
static int
sink_getclock(void *data)
{
	struct sink *s = data;
	if (s->stretch) {
		if (s->stretch > 0)
			s->stretch--;
		return 0;
	}
	return s->scl;
}
static struct sink sink;
static int
sink_pre(struct i2c_adapter *a)
{
	sink.pre++;
	return 0;
}
static void
sink_post(struct i2c_adapter *a)
{
	sink.post++;
}
static int
test_gpio(void)
{
	struct i2c_algo_bit_data bits = {.setsda = sink_data,
	    .setscl = sink_clock,
	    .getsda = sink_getdata,
	    .getscl = sink_getclock,
	    .pre_xfer = sink_pre,
	    .post_xfer = sink_post,
	    .timeout = 2,
	    .udelay = 1,
	    .data = &sink};
	struct i2c_adapter a = {.algo_data = &bits, .name = "gpio-ddc"};
	struct i2c_msg msg = {.addr = 0x50};
	u8 offset = 8, data[2];
	struct i2c_msg split[] = {
		{.addr = 0x50, .flags = I2C_M_STOP, .len = 1, .buf = &offset},
		{.addr = 0x50, .flags = I2C_M_RD, .len = 1, .buf = data},
		{.addr = 0x50, .flags = I2C_M_RD | I2C_M_NOSTART, .len = 1,
		    .buf = data + 1},
	};
	const struct drm_edid *ed;
	sink.sda = sink.scl = 1;
	sink.stretch = 3;
	OK(i2c_bit_add_bus(&a));
	ed = drm_edid_read_ddc(&con, &a);
	CK(ed && drm_edid_valid(ed) && !memcmp(drm_edid_raw(ed), rom, sizeof(rom)));
	drm_edid_free(ed);
	CK(sink.starts == 9 && sink.stops == 4 && sink.nacks == 4 && !sink.stretch);
	CK(i2c_transfer(&a, split, 3) == 3 && !memcmp(data, rom + offset, 2));
	CK(sink.starts == 11 && sink.stops == 6 && sink.nacks == 5);
	msg.flags = I2C_M_TEN;
	CK(i2c_transfer(&a, &msg, 1) == -EOPNOTSUPP && sink.starts == 11);
	msg.flags = 0;
	sink.absent = 1;
	CK(i2c_transfer(&a, &msg, 1) == -ENXIO);
	sink.absent = 0;
	sink.stretch = -1;
	CK(i2c_transfer(&a, &msg, 1) == -ETIMEDOUT);
	sink.stretch = 0;
	CK(i2c_transfer(&a, &msg, 1) == 1);
	CK(sink.pre == sink.post && sink.scl && sink.sda);
	i2c_del_adapter(&a);
	kprintf("GPIO PASS 384-byte EDID, repeated start, ACK/NACK, stretch, timeout "
	        "and recovery\n");
	return 0;
}
