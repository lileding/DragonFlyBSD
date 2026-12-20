/*
 * Copyright (c) 2016-2020 François Tigeot <ftigeot@wolfpond.org>
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice unmodified, this list of conditions, and the following
 *    disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS'' AND ANY EXPRESS OR
 * IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES
 * OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED.
 * IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT
 * NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF
 * THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include <linux/i2c.h>
#include <linux/i2c-algo-bit.h>

#include <linux/slab.h>

static struct lock i2c_lock;
LOCK_SYSINIT(i2c_lock, &i2c_lock, "i2cl", LK_CANRECURSE);

static void i2c_default_lock_bus(struct i2c_adapter *, unsigned int);
static int i2c_default_trylock_bus(struct i2c_adapter *, unsigned int);
static void i2c_default_unlock_bus(struct i2c_adapter *, unsigned int);

static const struct i2c_lock_operations i2c_default_lock_ops = {
	.lock_bus =    i2c_default_lock_bus,
	.trylock_bus = i2c_default_trylock_bus,
	.unlock_bus =  i2c_default_unlock_bus,
};

int
i2c_add_adapter(struct i2c_adapter *adapter)
{
	/* Linux registers a unique bus number here */

	/* Setup default locking functions */
	if (!adapter->lock_ops)
		adapter->lock_ops = &i2c_default_lock_ops;

	return 0;
}

void
i2c_del_adapter(struct i2c_adapter *adapter)
{
	/* Linux deletes a unique bus number here */
}

int
__i2c_transfer(struct i2c_adapter *adapter, struct i2c_msg *msgs, int num)
{
	uint64_t start_ticks;
	int ret, tries = 0;

	const struct i2c_adapter_quirks *q = adapter->quirks;
	if (q) {
		bool combined = (q->flags & I2C_AQ_COMB) && num == 2;

		if ((q->flags & I2C_AQ_COMB) && num > 2)
			return -EOPNOTSUPP;
		if (combined && (q->flags & I2C_AQ_COMB_SAME_ADDR) &&
		    msgs[0].addr != msgs[1].addr)
			return -EOPNOTSUPP;
		for (int i = 0; i < num; i++) {
			u16 maxlen = (msgs[i].flags & I2C_M_RD) ?
			    q->max_read_len : q->max_write_len;

			if (combined)
				maxlen = i ? q->max_comb_2nd_msg_len :
				    q->max_comb_1st_msg_len;
			if ((!msgs[i].len && (q->flags & I2C_AQ_NO_ZERO_LEN)) ||
			    (maxlen && msgs[i].len > maxlen))
				return -EOPNOTSUPP;
		}
	}
	start_ticks = ticks;
	do {
		ret = adapter->algo->master_xfer(adapter, msgs, num);
		if (ticks > start_ticks + adapter->timeout)
			break;
		if (ret != -EAGAIN)
			break;
		tries++;
	} while (tries < adapter->retries);

	return ret;
}

/*
 * i2c_transfer()
 * The original Linux implementation does:
 * 1. return -EOPNOTSUPP if adapter->algo->master_xfer is NULL
 * 2. try to transfer msgs by calling adapter->algo->master_xfer()
 * 3. if it took more ticks than adapter->timeout, fail
 * 4. if the transfer failed, retry up to adapter->retries times
 * 5. return the result of the last call of adapter->algo->master_xfer()
 */
int
i2c_transfer(struct i2c_adapter *adapter, struct i2c_msg *msgs, int num)
{
	int ret;

	if (adapter->algo->master_xfer == NULL)
		return -EOPNOTSUPP;

	adapter->lock_ops->lock_bus(adapter, I2C_LOCK_SEGMENT);
	ret = __i2c_transfer(adapter, msgs, num);
	adapter->lock_ops->unlock_bus(adapter, I2C_LOCK_SEGMENT);

	return ret;
}

/* GPIO DDC uses open-drain lines. A high output releases the line. */
static int
bit_scl_high(struct i2c_algo_bit_data *bit)
{
	unsigned int start = ticks;

	bit->setscl(bit->data, 1);
	if (bit->getscl) {
		while (!bit->getscl(bit->data)) {
			if ((unsigned int)ticks - start >= (unsigned int)bit->timeout)
				return -ETIMEDOUT;
			DELAY(1);
		}
	}
	DELAY(bit->udelay);
	return 0;
}

static int
bit_start(struct i2c_algo_bit_data *bit)
{
	bit->setsda(bit->data, 1);
	DELAY(bit->udelay);
	if (bit_scl_high(bit))
		return -ETIMEDOUT;
	bit->setsda(bit->data, 0);
	DELAY(bit->udelay);
	bit->setscl(bit->data, 0);
	return 0;
}

static int
bit_stop(struct i2c_algo_bit_data *bit)
{
	int ret;

	bit->setsda(bit->data, 0);
	DELAY(bit->udelay);
	ret = bit_scl_high(bit);
	bit->setsda(bit->data, 1);
	DELAY(bit->udelay);
	return ret;
}

static int
bit_clock(struct i2c_algo_bit_data *bit, int out, bool sample)
{
	int value;

	bit->setsda(bit->data, out);
	DELAY(bit->udelay);
	if (bit_scl_high(bit))
		return -ETIMEDOUT;
	value = sample ? !!bit->getsda(bit->data) : 0;
	bit->setscl(bit->data, 0);
	return value;
}

static int
bit_write_byte(struct i2c_algo_bit_data *bit, u8 byte)
{
	int ret;

	for (int i = 7; i >= 0; i--) {
		ret = bit_clock(bit, (byte >> i) & 1, false);
		if (ret < 0)
			return ret;
	}
	ret = bit_clock(bit, 1, true);
	return ret > 0 ? -ENXIO : ret;
}

static int
bit_read_byte(struct i2c_algo_bit_data *bit, u8 *byte, bool last)
{
	u8 value = 0;
	int ret;

	for (int i = 0; i < 8; i++) {
		ret = bit_clock(bit, 1, true);
		if (ret < 0)
			return ret;
		value = (value << 1) | ret;
	}
	*byte = value;
	return bit_clock(bit, last, false);
}

static int
bit_xfer(struct i2c_adapter *adapter, struct i2c_msg msgs[], int num)
{
	struct i2c_algo_bit_data *bit = adapter->algo_data;
	int ret = 0;

	if (!bit || !bit->setsda || !bit->setscl || !bit->getsda)
		return -EOPNOTSUPP;
	for (int i = 0; i < num; i++) {
		if (msgs[i].addr > 0x7f ||
		    (msgs[i].flags & ~(I2C_M_RD | I2C_M_NOSTART | I2C_M_STOP)))
			return -EOPNOTSUPP;
	}

	if (bit->pre_xfer) {
		ret = bit->pre_xfer(adapter);
		if (ret)
			return ret;
	}

	for (int i = 0; i < num; i++) {
		struct i2c_msg *msg = &msgs[i];
		bool read = msg->flags & I2C_M_RD;
		bool stop = i == num - 1 || (msg->flags & I2C_M_STOP);
		bool more = !stop && (msgs[i + 1].flags & I2C_M_NOSTART);

		if (!(msg->flags & I2C_M_NOSTART)) {
			ret = bit_start(bit);
			if (!ret)
				ret = bit_write_byte(bit, (msg->addr << 1) | read);
		}
		for (int j = 0; !ret && j < msg->len; j++) {
			if (read)
				ret = bit_read_byte(bit, &msg->buf[j],
				    j == msg->len - 1 && !more);
			else
				ret = bit_write_byte(bit, msg->buf[j]);
		}
		if (ret || stop) {
			int error = bit_stop(bit);
			if (!ret)
				ret = error;
			if (ret)
				break;
		}
	}
	if (bit->post_xfer)
		bit->post_xfer(adapter);
	return ret ? ret : num;
}

static uint32_t
bit_func(struct i2c_adapter *adap)
{
	return I2C_FUNC_I2C | I2C_FUNC_NOSTART | I2C_FUNC_SMBUS_EMUL;
}

const struct i2c_algorithm i2c_bit_algo = {
	.master_xfer	= bit_xfer,
	.functionality	= bit_func,
};

int
i2c_bit_add_bus(struct i2c_adapter *adapter)
{
	adapter->algo = &i2c_bit_algo;
	adapter->retries = 2;

	return i2c_add_adapter(adapter);
}

struct i2c_client *
i2c_new_device(struct i2c_adapter *adap, struct i2c_board_info const *info)
{
	struct i2c_client *client;

	client = kzalloc(sizeof(*client), GFP_KERNEL);
	if (client == NULL)
		goto done;

	client->adapter = adap;

	strlcpy(client->name, info->type, sizeof(client->name));
	client->addr = info->addr;

done:
	return client;
}

/* Default locking functions */

static void
i2c_default_lock_bus(struct i2c_adapter *adapter, unsigned int flags)
{
	lockmgr(&i2c_lock, LK_EXCLUSIVE);
}

static int
i2c_default_trylock_bus(struct i2c_adapter *adapter, unsigned int flags)
{
	return mutex_trylock(&i2c_lock);
}

static void
i2c_default_unlock_bus(struct i2c_adapter *adapter, unsigned int flags)
{
	lockmgr(&i2c_lock, LK_RELEASE);
}
