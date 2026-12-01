// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * FocalTech FT8057M SPI touchscreen driver.
 *
 * Drives the touch controller fitted to some Xiaomi Redmi 14C 5G / POCO M7 5G
 * (flame) panels on QUPV3 SE1 SPI: irq gpio34, reset gpio98, 9.6 MHz,
 * 720x1640, 10 touch points. The board DTS wires the node as
 * "novatek,NVT-ts-spi", "focaltech,fts"; this driver binds the FocalTech
 * compatible. The Novatek driver (novatek-nvt-ts-spi.c) binds the first
 * compatible and probes first; if the fitted panel carries the FocalTech IC
 * instead, the Novatek probe fails its trim-ID check with -ENODEV and the
 * SPI core then tries this driver. This driver only binds when its own
 * identification succeeds (boot ID 0x80/0x57 or 0x80/0xA7, then a running
 * firmware answering chip ID 0x80/0x57), so the two drivers can never both
 * bind and a Novatek panel can never false-bind here. The Novatek probe's
 * failed SPI traffic cannot disturb this one: probe starts from a hard
 * reset, which restores the chip to a known state.
 *
 * Protocol, reverse-engineered from the downstream ft8057m_spi driver
 * (flame4blame/android_kernel_xiaomi_sm4450, GPL-2.0) and the vendor dtbo
 * overlay fragment@89. This file is newly written, structured after the
 * upstream EDT FocalTech driver drivers/input/touchscreen/edt-ft5x06.c
 * (same 6-byte-per-finger report layout) and the Novatek SPI port in this
 * tree, and carries no downstream code:
 *  - SPI v2 framing: a transfer is [reg, cmd, len_hi, len_lo, 3 dummy
 *    bytes, payload...]. Writes use cmd 0x00; reads use cmd 0xA0
 *    (0x80 | 0x20 CRC-enable). The reply's 4th byte is a status byte and
 *    bits 0xA0 must be clear. Read data starts at the 8th received byte
 *    and is followed by a 2-byte CRC-Kermit (poly 0x8408, init 0xFFFF,
 *    little-endian) over the payload. 3 retries, 150 us CS-high delay
 *    after every transfer.
 *  - Identification: after a reset the chip answers a boot ID to the
 *    0x55 0xAA start sequence followed by a 0x90 read. FT8057M is rom
 *    0x80/0x57, pre-boot 0x80/0xA7. A second reset leaves boot mode and
 *    the driver waits for running firmware: register 0xA3 reads 0x80
 *    (chip ID high) and 0x9F reads 0x57 (chip ID low). Firmware version
 *    is register 0xA6, vendor ID 0xA8.
 *  - The touch report is read from register 0x01, 84 bytes
 *    (10 points x 8 + 4). Byte 1 holds the event type in its high
 *    nibble and the finger count in its low nibble: 0x00 is the
 *    default format (6 bytes per finger from offset 2, 12-bit coords,
 *    pressure byte, area byte), 0x02 is protocol v2 (8 bytes per
 *    finger from offset 4, 16-bit raw coords divided by 16, pressure
 *    fixed 0x3F). In both, byte 0 of a finger is event<<6 | x-high,
 *    byte 2 is id<<4 | y-high, so x = (b0&0xf)<<8 | b1 and
 *    y = (b2&0xf)<<8 | b3. Flag 0 is down, 1 is up, 2 is contact.
 *    Three 0xEF bytes at buf[1..3] mean the firmware faulted: release
 *    all fingers and report nothing (the downstream driver recovers
 *    the firmware here; this port never flashes it). A buffer of all
 *    0xFF means the firmware is still initialising: ignore the IRQ.
 *  - IRQ: the vendor dtbo's `interrupts` cell is <34 EDGE_RISING>,
 *    set for the Novatek path. The downstream FocalTech driver
 *    hardcodes IRQF_TRIGGER_FALLING and ignores the DT cell, and this
 *    driver does the same: the trigger is hardcoded FALLING at IRQ
 *    request time. The IRQ line itself is client->irq (gpio34).
 *
 * Deliberately NOT ported from the downstream driver:
 *  - Firmware update at boot. The correct file is panel-dependent
 *    (focaltech_ts_fw_hkc.bin for the c3f_46_03_0c panel, per the
 *    downstream module init's LCM-name check) and stock picks it from
 *    the bootloader-detected panel name, which mainline cannot know at
 *    probe time; flashing the wrong vendor's file could break the
 *    touch IC's firmware. The IC ships with working firmware in its
 *    own flash and the driver only binds when that firmware answers,
 *    so a driver that reads the running firmware and drives it is
 *    complete for touch. The file is already carried in
 *    firmware/touch/ for a future update path once the panel variant
 *    is known from the live device.
 *  - Pen, wakeup gestures, ESD watchdog, MP self-test, procfs, and the
 *    Xiaomi/LCT touch framework hooks. The DT enables none of them.
 *  - Regulators: the vendor node carries no supplies and the downstream
 *    driver requests none; the IC is powered with the panel.
 *  - The downstream module init refuses to register unless the
 *    bootloader's LCM name is mdss_dsi_panel_c3f_46_03_0c_hd_video.
 *    Mainline has no such LCM tag; the DT compatible is the selection
 *    mechanism instead, and the boot-ID check above is the per-chip
 *    gate.
 */

#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/input.h>
#include <linux/input/mt.h>
#include <linux/input/touchscreen.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/spi/spi.h>

#define FTS_SPI_WRITE_CMD		0x00
#define FTS_SPI_READ_CMD		0xa0
#define FTS_SPI_STATUS_ERR_MASK		0xa0
#define FTS_SPI_DUMMY_BYTES		3
#define FTS_SPI_HEADER_LEN		4
#define FTS_SPI_RETRIES			3
#define FTS_SPI_CS_HIGH_DELAY_US	150

#define FTS_REG_CHIP_ID			0xa3
#define FTS_REG_CHIP_ID2		0x9f
#define FTS_REG_FW_VER			0xa6
#define FTS_REG_VENDOR_ID		0xa8

#define FTS_CMD_START1			0x55
#define FTS_CMD_START2			0xaa
#define FTS_CMD_READ_ID			0x90
#define FTS_BOOT_ID_RETRIES		5
#define FTS_TP_VALID_RETRIES		10

/* FT8057M boot IDs (rom / pre-boot) and running-firmware chip ID. */
#define FTS_BOOT_IDH_ROM		0x80
#define FTS_BOOT_IDL_ROM		0x57
#define FTS_BOOT_IDH_PB			0x80
#define FTS_BOOT_IDL_PB			0xa7
#define FTS_CHIP_IDH			0x80
#define FTS_CHIP_IDL			0x57

#define FTS_TOUCH_ADDR			0x01
#define FTS_TOUCH_MAX_WIDTH		720
#define FTS_TOUCH_MAX_HEIGHT		1640
#define FTS_TOUCH_MAX_POINTS		10
#define FTS_TOUCH_FORCE_MAX		0x3f
#define FTS_TOUCH_DATA_LEN		(FTS_TOUCH_MAX_POINTS * 8 + 4)
#define FTS_TOUCH_ONE_LEN		6
#define FTS_TOUCH_ONE_LEN_V2		8
#define FTS_TOUCH_E_NUM			1
#define FTS_TOUCH_EVENT_DEFAULT		0
#define FTS_TOUCH_EVENT_V2		2
#define FTS_TOUCH_FLAG_DOWN		0
#define FTS_TOUCH_FLAG_UP		1
#define FTS_TOUCH_FLAG_CONTACT		2

/* Largest single transfer: the 84-byte report plus header, dummy and CRC. */
#define FTS_XFER_BUF_LEN		128

struct fts_ts_data {
	struct spi_device *client;
	struct input_dev *input;
	struct gpio_desc *reset_gpio;
	struct touchscreen_properties prop;
	struct mutex bus_lock;
	u8 *tx_buf;
	u8 *rx_buf;
	u8 fw_ver;
	u8 vendor_id;
};

static int fts_spi_transfer(struct fts_ts_data *data, u32 len)
{
	struct spi_transfer t = {
		.tx_buf = data->tx_buf,
		.rx_buf = data->rx_buf,
		.len = len,
	};
	struct spi_message m;

	spi_message_init(&m);
	spi_message_add_tail(&t, &m);
	return spi_sync(data->client, &m);
}

/* CRC-Kermit over the payload: reflected poly 0x8408, init 0xFFFF. The
 * chip appends it little-endian after the payload bytes.
 */
static u16 fts_crc_kermit(const u8 *data, u32 len)
{
	u16 crc = 0xffff;
	u32 i, j;

	for (i = 0; i < len; i++) {
		crc ^= data[i];
		for (j = 0; j < 8; j++) {
			if (crc & 0x01)
				crc = (crc >> 1) ^ 0x8408;
			else
				crc >>= 1;
		}
	}
	return crc;
}

static int fts_write(struct fts_ts_data *data, u8 *buf, u32 len)
{
	u32 datalen = len - 1;
	u32 txlen = FTS_SPI_HEADER_LEN + FTS_SPI_DUMMY_BYTES + datalen;
	int ret, retries = 0;

	mutex_lock(&data->bus_lock);
	memset(data->tx_buf, 0, txlen);
	memset(data->rx_buf, 0, txlen);
	data->tx_buf[0] = buf[0];
	data->tx_buf[1] = FTS_SPI_WRITE_CMD;
	data->tx_buf[2] = (datalen >> 8) & 0xff;
	data->tx_buf[3] = datalen & 0xff;
	if (datalen)
		memcpy(&data->tx_buf[FTS_SPI_HEADER_LEN + FTS_SPI_DUMMY_BYTES],
		       &buf[1], datalen);

	do {
		ret = fts_spi_transfer(data, txlen);
		if (ret)
			continue;
		if (data->rx_buf[3] & FTS_SPI_STATUS_ERR_MASK)
			ret = -EIO;
	} while (ret && ++retries < FTS_SPI_RETRIES);
	udelay(FTS_SPI_CS_HIGH_DELAY_US);
	mutex_unlock(&data->bus_lock);

	return ret;
}

static int fts_read(struct fts_ts_data *data, u8 reg, u8 *buf, u32 len)
{
	u32 txlen = FTS_SPI_HEADER_LEN + FTS_SPI_DUMMY_BYTES + len + 2;
	u32 dp = FTS_SPI_HEADER_LEN + FTS_SPI_DUMMY_BYTES;
	u16 crc_calc, crc_read;
	int ret, retries = 0;

	mutex_lock(&data->bus_lock);
	memset(data->tx_buf, 0, txlen);
	memset(data->rx_buf, 0, txlen);
	data->tx_buf[0] = reg;
	data->tx_buf[1] = FTS_SPI_READ_CMD;
	data->tx_buf[2] = (len >> 8) & 0xff;
	data->tx_buf[3] = len & 0xff;

	do {
		ret = fts_spi_transfer(data, txlen);
		if (ret)
			continue;
		if (data->rx_buf[3] & FTS_SPI_STATUS_ERR_MASK) {
			ret = -EIO;
			continue;
		}
		memcpy(buf, &data->rx_buf[dp], len);
		crc_calc = fts_crc_kermit(&data->rx_buf[dp], len);
		crc_read = data->rx_buf[dp + len] |
			   (data->rx_buf[dp + len + 1] << 8);
		if (crc_calc != crc_read)
			ret = -EIO;
	} while (ret && ++retries < FTS_SPI_RETRIES);
	udelay(FTS_SPI_CS_HIGH_DELAY_US);
	mutex_unlock(&data->bus_lock);

	return ret;
}

static int fts_write_reg(struct fts_ts_data *data, u8 reg, u8 val)
{
	u8 buf[2] = { reg, val };

	return fts_write(data, buf, sizeof(buf));
}

static int fts_read_reg(struct fts_ts_data *data, u8 reg, u8 *val)
{
	return fts_read(data, reg, val, 1);
}

static void fts_reset(struct fts_ts_data *data)
{
	/* The reset line is active-low; logical 1 asserts it. */
	gpiod_set_value_cansleep(data->reset_gpio, 1);
	usleep_range(2000, 3000);
	gpiod_set_value_cansleep(data->reset_gpio, 0);
}

static int fts_read_boot_id(struct fts_ts_data *data, u8 *id)
{
	u8 cmd[2] = { FTS_CMD_START1, FTS_CMD_START2 };
	int ret;

	ret = fts_write(data, cmd, sizeof(cmd));
	if (ret)
		return ret;

	usleep_range(12000, 13000);
	return fts_read(data, FTS_CMD_READ_ID, id, 2);
}

static int fts_identify(struct fts_ts_data *data)
{
	u8 id[2] = { 0 };
	u8 chip_idh = 0, chip_idl = 0;
	int retry, ret;

	/* Boot ID first: it answers even when the running firmware is
	 * broken, which is what makes this a chip identification rather
	 * than a firmware check.
	 */
	for (retry = 0; retry < FTS_BOOT_ID_RETRIES; retry++) {
		fts_reset(data);
		ret = fts_read_boot_id(data, id);
		if (ret)
			continue;
		if ((id[0] == FTS_BOOT_IDH_ROM && id[1] == FTS_BOOT_IDL_ROM) ||
		    (id[0] == FTS_BOOT_IDH_PB && id[1] == FTS_BOOT_IDL_PB))
			break;
		dev_dbg(&data->client->dev,
			"boot ID 0x%02x%02x is not FT8057M\n", id[0], id[1]);
	}
	if (retry == FTS_BOOT_ID_RETRIES) {
		dev_err(&data->client->dev,
			"boot ID not recognised, not a FocalTech FT8057M\n");
		return -ENODEV;
	}

	/* A second reset leaves boot mode; then the running firmware
	 * must answer its chip ID, or this is not a usable FT8057M.
	 */
	fts_reset(data);
	for (retry = 0; retry < FTS_TP_VALID_RETRIES; retry++) {
		ret = fts_read_reg(data, FTS_REG_CHIP_ID, &chip_idh);
		if (!ret && chip_idh == FTS_CHIP_IDH) {
			ret = fts_read_reg(data, FTS_REG_CHIP_ID2, &chip_idl);
			if (!ret && chip_idl == FTS_CHIP_IDL)
				break;
		}
		msleep((retry + 1) * 20);
	}
	if (retry == FTS_TP_VALID_RETRIES) {
		dev_err(&data->client->dev,
			"no running FT8057M firmware (chip ID never read 0x%02x%02x)\n",
			FTS_CHIP_IDH, FTS_CHIP_IDL);
		return -ENODEV;
	}

	ret = fts_read_reg(data, FTS_REG_FW_VER, &data->fw_ver);
	if (ret)
		return ret;
	ret = fts_read_reg(data, FTS_REG_VENDOR_ID, &data->vendor_id);
	if (ret)
		return ret;
	dev_info(&data->client->dev,
		 "FT8057M firmware version 0x%02x, vendor 0x%02x\n",
		 data->fw_ver, data->vendor_id);
	return 0;
}

static void fts_release_all(struct fts_ts_data *data)
{
	int i;

	for (i = 0; i < FTS_TOUCH_MAX_POINTS; i++) {
		input_mt_slot(data->input, i);
		input_mt_report_slot_state(data->input, MT_TOOL_FINGER, false);
	}
	input_report_key(data->input, BTN_TOUCH, false);
	input_mt_sync_frame(data->input);
	input_sync(data->input);
}

static irqreturn_t fts_ts_irq(int irq, void *dev_id)
{
	struct fts_ts_data *data = dev_id;
	u8 buf[FTS_TOUCH_DATA_LEN] = { 0 };
	bool press_id[FTS_TOUCH_MAX_POINTS] = { };
	unsigned int slot_x[FTS_TOUCH_MAX_POINTS] = { };
	unsigned int slot_y[FTS_TOUCH_MAX_POINTS] = { };
	unsigned int slot_p[FTS_TOUCH_MAX_POINTS] = { };
	unsigned int slot_area[FTS_TOUCH_MAX_POINTS] = { };
	unsigned int etype, count, i, base, slot, x, y, p, area;
	unsigned int finger_cnt = 0, event_num = 0;
	bool active, v2;
	u8 *touch;
	int error;

	error = fts_read(data, FTS_TOUCH_ADDR, buf, sizeof(buf));
	if (error)
		return IRQ_HANDLED;

	/* Firmware fault: release everything, report nothing. The
	 * downstream driver recovers the firmware here; this port
	 * deliberately never flashes it.
	 */
	if (buf[1] == 0xef && buf[2] == 0xef && buf[3] == 0xef) {
		fts_release_all(data);
		return IRQ_HANDLED;
	}

	/* Firmware still initialising: the whole packet reads 0xFF. */
	if (buf[1] == 0xff && buf[2] == 0xff &&
	    buf[3] == 0xff && buf[4] == 0xff)
		return IRQ_HANDLED;

	etype = (buf[FTS_TOUCH_E_NUM] >> 4) & 0x0f;
	v2 = (etype == FTS_TOUCH_EVENT_V2);
	if (!v2 && etype != FTS_TOUCH_EVENT_DEFAULT) {
		dev_dbg(&data->client->dev, "unknown touch event %u\n", etype);
		return IRQ_HANDLED;
	}

	count = buf[FTS_TOUCH_E_NUM] & 0x0f;
	if (count > FTS_TOUCH_MAX_POINTS) {
		dev_dbg(&data->client->dev, "invalid point count %u\n", count);
		return IRQ_HANDLED;
	}

	/* A zero-finger packet means all fingers lifted: report the
	 * empty frame instead of trusting stale slot bytes.
	 */
	if (count == 0) {
		fts_release_all(data);
		return IRQ_HANDLED;
	}

	/* Parse the packet into a per-slot table first: a packet that
	 * only carries UP flags is a release, and must still be
	 * reported or the slot stays stuck down.
	 */
	for (i = 0; i < count; i++) {
		if (v2)
			base = FTS_TOUCH_ONE_LEN_V2 * i + 4;
		else
			base = FTS_TOUCH_ONE_LEN * i + 2;
		touch = &buf[base];

		slot = (touch[2] >> 4) & 0x0f;
		if (slot >= FTS_TOUCH_MAX_POINTS)
			continue;

		switch ((touch[0] >> 6) & 0x03) {
		case FTS_TOUCH_FLAG_DOWN:
		case FTS_TOUCH_FLAG_CONTACT:
			active = true;
			break;
		case FTS_TOUCH_FLAG_UP:
			active = false;
			break;
		default:
			continue;
		}

		event_num++;
		if (!active)
			continue;

		if (v2) {
			/* 16-bit raw coords, divided by 16: the low
			 * nibble is the high-resolution fraction the
			 * downstream driver drops (FTS_TOUCH_HIRES_EN 0).
			 */
			x = (((touch[0] & 0x0f) << 12) |
			     (touch[1] << 4) | ((touch[4] >> 4) & 0x0f)) / 16;
			y = (((touch[2] & 0x0f) << 12) |
			     (touch[3] << 4) | (touch[4] & 0x0f)) / 16;
			p = FTS_TOUCH_FORCE_MAX;
			area = touch[5];
		} else {
			x = ((touch[0] & 0x0f) << 8) | touch[1];
			y = ((touch[2] & 0x0f) << 8) | touch[3];
			p = touch[4];
			if (!p)
				p = FTS_TOUCH_FORCE_MAX;
			area = touch[5];
		}
		if (x > FTS_TOUCH_MAX_WIDTH - 1 || y > FTS_TOUCH_MAX_HEIGHT - 1)
			continue;
		if (!area)
			area = 0x09;

		press_id[slot] = true;
		slot_x[slot] = x;
		slot_y[slot] = y;
		slot_p[slot] = p;
		slot_area[slot] = area;
		finger_cnt++;
	}

	if (!event_num) {
		dev_dbg(&data->client->dev, "no usable touch point in packet\n");
		return IRQ_HANDLED;
	}

	for (i = 0; i < FTS_TOUCH_MAX_POINTS; i++) {
		input_mt_slot(data->input, i);
		if (press_id[i]) {
			input_mt_report_slot_state(data->input, MT_TOOL_FINGER,
						   true);
			touchscreen_report_pos(data->input, &data->prop,
					       slot_x[i], slot_y[i], true);
			input_report_abs(data->input, ABS_MT_TOUCH_MAJOR,
					 slot_area[i]);
			input_report_abs(data->input, ABS_MT_PRESSURE, slot_p[i]);
		} else {
			input_report_abs(data->input, ABS_MT_TOUCH_MAJOR, 0);
			input_report_abs(data->input, ABS_MT_PRESSURE, 0);
			input_mt_report_slot_state(data->input, MT_TOOL_FINGER,
						   false);
		}
	}

	input_report_key(data->input, BTN_TOUCH, finger_cnt > 0);
	input_mt_sync_frame(data->input);
	input_sync(data->input);

	return IRQ_HANDLED;
}

static int fts_ts_start(struct input_dev *dev)
{
	struct fts_ts_data *data = input_get_drvdata(dev);

	gpiod_set_value_cansleep(data->reset_gpio, 0);
	usleep_range(10000, 11000);
	enable_irq(data->client->irq);
	return 0;
}

static void fts_ts_stop(struct input_dev *dev)
{
	struct fts_ts_data *data = input_get_drvdata(dev);

	disable_irq(data->client->irq);
	gpiod_set_value_cansleep(data->reset_gpio, 1);
}

static int fts_ts_suspend(struct device *dev)
{
	struct fts_ts_data *data = spi_get_drvdata(to_spi_device(dev));

	guard(mutex)(&data->input->mutex);

	if (input_device_enabled(data->input))
		fts_ts_stop(data->input);

	return 0;
}

static int fts_ts_resume(struct device *dev)
{
	struct fts_ts_data *data = spi_get_drvdata(to_spi_device(dev));

	guard(mutex)(&data->input->mutex);

	if (input_device_enabled(data->input))
		fts_ts_start(data->input);

	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(fts_ts_pm_ops, fts_ts_suspend, fts_ts_resume);

static int fts_ts_probe(struct spi_device *client)
{
	struct device *dev = &client->dev;
	struct fts_ts_data *data;
	struct input_dev *input;
	int error;

	if (!client->irq) {
		dev_err(dev, "no irq specified\n");
		return -EINVAL;
	}

	data = devm_kzalloc(dev, sizeof(*data), GFP_KERNEL);
	if (!data)
		return -ENOMEM;

	data->client = client;
	spi_set_drvdata(client, data);
	mutex_init(&data->bus_lock);

	data->tx_buf = devm_kzalloc(dev, FTS_XFER_BUF_LEN, GFP_KERNEL);
	data->rx_buf = devm_kzalloc(dev, FTS_XFER_BUF_LEN, GFP_KERNEL);
	if (!data->tx_buf || !data->rx_buf)
		return -ENOMEM;

	if (client->master->flags & SPI_MASTER_HALF_DUPLEX) {
		dev_err(dev, "full duplex not supported by master\n");
		return -EIO;
	}
	client->bits_per_word = 8;
	client->mode = SPI_MODE_0;
	error = spi_setup(client);
	if (error) {
		dev_err(dev, "SPI setup failed: %d\n", error);
		return error;
	}

	/* Held in reset until the chip is identified; the downstream
	 * driver leaves the line to the bootloader, but mainline takes
	 * ownership so probe starts from a known state.
	 */
	data->reset_gpio = devm_gpiod_get(dev, "reset", GPIOD_OUT_HIGH);
	if (IS_ERR(data->reset_gpio)) {
		dev_err(dev, "failed to request reset GPIO: %ld\n",
			PTR_ERR(data->reset_gpio));
		return PTR_ERR(data->reset_gpio);
	}

	error = fts_identify(data);
	if (error)
		return error;

	input = devm_input_allocate_device(dev);
	if (!input)
		return -ENOMEM;

	input->name = client->name;
	input->id.bustype = BUS_SPI;
	input->open = fts_ts_start;
	input->close = fts_ts_stop;

	touchscreen_parse_properties(input, true, &data->prop);
	input_set_abs_params(input, ABS_MT_POSITION_X, 0,
			     data->prop.max_x ? data->prop.max_x :
			     FTS_TOUCH_MAX_WIDTH - 1, 0, 0);
	input_set_abs_params(input, ABS_MT_POSITION_Y, 0,
			     data->prop.max_y ? data->prop.max_y :
			     FTS_TOUCH_MAX_HEIGHT - 1, 0, 0);
	input_set_abs_params(input, ABS_MT_PRESSURE, 0, FTS_TOUCH_FORCE_MAX, 0, 0);
	input_set_abs_params(input, ABS_MT_TOUCH_MAJOR, 0, 255, 0, 0);

	error = input_mt_init_slots(input, FTS_TOUCH_MAX_POINTS,
				    INPUT_MT_DIRECT | INPUT_MT_DROP_UNUSED);
	if (error)
		return error;

	data->input = input;
	input_set_drvdata(input, data);

	/* The trigger is hardcoded FALLING, as the downstream driver
	 * does: the DT `interrupts` cell carries EDGE_RISING for the
	 * Novatek path on the same node, so the cell must not be trusted
	 * here.
	 */
	error = devm_request_threaded_irq(dev, client->irq, NULL, fts_ts_irq,
					  IRQF_ONESHOT | IRQF_NO_AUTOEN |
					  IRQF_TRIGGER_FALLING,
					  client->name, data);
	if (error) {
		dev_err(dev, "failed to request irq: %d\n", error);
		return error;
	}

	error = input_register_device(input);
	if (error) {
		dev_err(dev, "failed to register input device: %d\n", error);
		return error;
	}

	return 0;
}

static const struct of_device_id fts_ts_spi_of_match[] = {
	{ .compatible = "focaltech,fts" },
	{ }
};
MODULE_DEVICE_TABLE(of, fts_ts_spi_of_match);

static struct spi_driver fts_ts_spi_driver = {
	.driver = {
		.name = "focaltech-fts-spi",
		.pm = pm_sleep_ptr(&fts_ts_pm_ops),
		.of_match_table = fts_ts_spi_of_match,
	},
	.probe = fts_ts_probe,
};
module_spi_driver(fts_ts_spi_driver);

MODULE_DESCRIPTION("FocalTech FT8057M SPI touchscreen driver");
MODULE_AUTHOR("Muse (port of the downstream ft8057m_spi protocol)");
MODULE_LICENSE("GPL");
