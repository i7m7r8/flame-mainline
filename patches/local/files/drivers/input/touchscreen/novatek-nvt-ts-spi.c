// SPDX-License-Identifier: GPL-2.0-or-later
/*
 * Novatek NT36528A SPI touchscreen driver.
 *
 * Drives the touch controller fitted to the Xiaomi Redmi 14C 5G / POCO M7 5G
 * (flame) on QUPV3 SE1 SPI: irq gpio34, reset gpio98, 9.6 MHz, 720x1640,
 * 10 touch points. The board DTS wires the node as
 * "novatek,NVT-ts-spi", "focaltech,fts"; this driver binds the Novatek
 * compatible. If the fitted panel carries the FocalTech IC instead, probe
 * fails the trim-ID check below with -ENODEV and the node stays unbound
 * (the FocalTech SPI driver is a separate port).
 *
 * Protocol, reverse-engineered from the downstream nt36528a_spi driver
 * (flame4blame/android_kernel_xiaomi_sm4450, GPL-2.0) and the vendor dtbo
 * overlay fragment@89. This file is newly written, structured after the
 * upstream I2C driver drivers/input/touchscreen/novatek-nvt-ts.c, and
 * carries no downstream code:
 *  - SPI: the first byte is the register/event address; a write sets
 *    bit 7, a read clears it. A read transfers one extra dummy byte and
 *    the data starts at the third received byte.
 *  - Registers are paged: a 0xFF write selects the 23-bit address page
 *    (bytes 1..2 = addr>>15, addr>>7), then the low 7 bits address the
 *    byte. See nvt_ts_set_page() / nvt_ts_write_addr().
 *  - The touch report is the same 6-byte-per-finger format as the
 *    upstream I2C driver: byte 0 = slot<<3 | state (1 new, 2 update,
 *    3 release), x = (b1<<4)|(b3>>4), y = (b2<<4)|(b3&0xf), w = b4,
 *    p = b5 (+ b63/b64 high bytes for fingers 0/1). 65 data bytes per
 *    report; the last byte is a two's-complement checksum of bytes 1..64.
 *    A packet whose first byte decodes to slot 30 is a palm/proximity
 *    event, not finger data; the finger loop skips it (slot > 10).
 *  - Identification: after a bootloader reset the chip answers a trim
 *    ID at 0x3F004. NT36528A is {0x0A, .., 0x28, 0x65, 0x03} with the
 *    event buffer at 0x22D00; plain NT36528 answers the same low three
 *    bytes and shares the event buffer. FWINFO lives at event-map 0x78:
 *    fw_ver at +1 with its complement at +2, x/y channel counts at
 *    +3/+4, PID at +35/+36 (little-endian).
 *  - IRQ: the vendor dtbo's `interrupts = <13 2>` cell is a leftover
 *    from the I2C template (gpio13 is the SPI chip-select in this
 *    variant); both vendor drivers ignore the DT cell and take the IRQ
 *    from the *-irq-gpio property (gpio34). This driver takes
 *    client->irq from the DT `interrupts` cell instead, so the DTS sets
 *    it to <34 IRQ_TYPE_EDGE_RISING>: the vendor nt36xxx driver
 *    hardcodes IRQ_TYPE_EDGE_RISING, and the falling edge in the
 *    overlay cell belongs to the FocalTech template (the FocalTech
 *    driver uses IRQF_TRIGGER_FALLING).
 *
 * Deliberately NOT ported from the downstream driver:
 *  - Firmware update at boot. The correct file is panel-dependent
 *    (novatek_ts_fw_xinli.bin for the c3f_43_02_0a panel,
 *    novatek_ts_fw_txd.bin for c3f_37_02_0b) and stock picks it from
 *    the bootloader-detected panel name, which mainline cannot know at
 *    probe time; flashing the wrong vendor's file could break the
 *    touch IC's firmware. The IC ships with working firmware in its
 *    own flash and stock only rewrites it when the bundled file is
 *    newer, so a driver that reads FWINFO and drives the running
 *    firmware is complete for touch. The files are already carried in
 *    firmware/touch/ for a future update path once the panel variant
 *    is known from the live device.
 *  - Pen, wakeup gestures, ESD watchdog, MP self-test, procfs, and the
 *    Xiaomi/LCT touch framework hooks. The DT enables none of them.
 *  - Regulators: the vendor node carries no supplies and the downstream
 *    driver requests none; the IC is powered with the panel.
 */

#include <linux/delay.h>
#include <linux/device.h>
#include <linux/gpio/consumer.h>
#include <linux/input.h>
#include <linux/input/mt.h>
#include <linux/input/touchscreen.h>
#include <linux/interrupt.h>
#include <linux/module.h>
#include <linux/spi/spi.h>

#define NVT_SPI_WRITE_MASK(a)	((a) | 0x80)
#define NVT_SPI_READ_MASK(a)	((a) & 0x7f)

#define NVT_TOUCH_MAX_WIDTH	720
#define NVT_TOUCH_MAX_HEIGHT	1640
#define NVT_TOUCH_MAX_FINGERS	10
#define NVT_TOUCH_FORCE_MAX	1000

#define NVT_POINT_DATA_LEN	65
#define NVT_POINT_DATA_CHECKSUM_LEN 65
#define NVT_TOUCH_START		0x00
#define NVT_TOUCH_SIZE		6
#define NVT_TOUCH_INVALID		0xff
#define NVT_TOUCH_SLOT_SHIFT	3
#define NVT_TOUCH_TYPE_MASK		GENMASK(2, 0)
#define NVT_TOUCH_NEW		1
#define NVT_TOUCH_UPDATE		2
#define NVT_TOUCH_RELEASE		3

#define NVT_EVENT_MAP_FWINFO	0x78
#define NVT_FWINFO_LEN		39
#define NVT_ENG_RST_ADDR		0x7fff80

/* Largest single transfer: the 66-byte point-data read plus its dummy. */
#define NVT_XFER_BUF_LEN		128

#define NVT_SPI_RETRIES		5
#define NVT_TRIM_RETRIES		5
#define NVT_FWINFO_RETRIES	3
#define NVT_WDT_RECOVERY_MAX	10

struct nvt_hw_regs {
	u32 chip_ver_trim_addr;
	u32 swrst_sif_addr;
	u32 crc_err_flag_addr;
};

struct nvt_trim_id {
	u8 id[6];
	u8 mask[6];
	u32 event_buf_addr;
	u32 aci_err_clr_addr;
};

/* Trim-ID rows for the chips this driver binds. The first three bytes are
 * the per-unit trim code and are masked out; the low three identify the
 * family. NT36528A is the flame IC; plain NT36528 shares its event
 * buffer and report format.
 */
static const struct nvt_trim_id nvt_trim_ids[] = {
	{ { 0x0a, 0xff, 0xff, 0x28, 0x65, 0x03 },
	  { 1, 0, 0, 1, 1, 1 }, 0x22d00, 0x3f6c5 },
	{ { 0xff, 0xff, 0xff, 0x28, 0x65, 0x03 },
	  { 0, 0, 0, 1, 1, 1 }, 0x22d00, 0x3f705 },
};

/* The trim register moves with the ISP generation; the downstream driver
 * tries all three layouts in this order.
 */
static const struct nvt_hw_regs nvt_hw_regs_table[] = {
	{ 0x1fb104, 0x1fb43e, 0x1fb535 },
	{ 0x03f004, 0x03f0fe, 0x03f135 },
	{ 0x01f64e, 0x01f01a, 0x000000 },
};

struct nvt_ts_data {
	struct spi_device *client;
	struct input_dev *input;
	struct gpio_desc *reset_gpio;
	struct touchscreen_properties prop;
	struct mutex xfer_lock;
	u8 *tx_buf;
	u8 *rx_buf;
	u32 event_buf_addr;
	u32 swrst_sif_addr;
	u32 aci_err_clr_addr;
	u8 fw_ver;
	u16 pid;
	unsigned int wdt_recovery_cnt;
};

static int nvt_ts_spi_xfer(struct nvt_ts_data *data, u8 *buf, u16 len, bool read)
{
	struct spi_transfer t = { };
	struct spi_message m;
	int ret, retries = 0;

	mutex_lock(&data->xfer_lock);
	memset(data->tx_buf, 0, len + 1);
	memcpy(data->tx_buf, buf, len);
	t.tx_buf = data->tx_buf;
	t.len = read ? len + 1 : len;
	if (read)
		t.rx_buf = data->rx_buf;

	spi_message_init(&m);
	spi_message_add_tail(&t, &m);
	do {
		ret = spi_sync(data->client, &m);
	} while (ret && ++retries < NVT_SPI_RETRIES);
	if (!ret && read)
		memcpy(buf + 1, data->rx_buf + 2, len - 1);
	mutex_unlock(&data->xfer_lock);

	return ret;
}

static int nvt_ts_spi_read(struct nvt_ts_data *data, u8 *buf, u16 len)
{
	buf[0] = NVT_SPI_READ_MASK(buf[0]);
	return nvt_ts_spi_xfer(data, buf, len, true);
}

static int nvt_ts_spi_write(struct nvt_ts_data *data, u8 *buf, u16 len)
{
	buf[0] = NVT_SPI_WRITE_MASK(buf[0]);
	return nvt_ts_spi_xfer(data, buf, len, false);
}

static int nvt_ts_set_page(struct nvt_ts_data *data, u32 addr)
{
	u8 buf[3] = { 0xff, (addr >> 15) & 0xff, (addr >> 7) & 0xff };

	return nvt_ts_spi_write(data, buf, sizeof(buf));
}

static int nvt_ts_write_addr(struct nvt_ts_data *data, u32 addr, u8 val)
{
	u8 buf[2];
	int ret;

	ret = nvt_ts_set_page(data, addr);
	if (ret)
		return ret;

	buf[0] = addr & 0x7f;
	buf[1] = val;
	return nvt_ts_spi_write(data, buf, sizeof(buf));
}

static void nvt_ts_bootloader_reset(struct nvt_ts_data *data)
{
	nvt_ts_write_addr(data, data->swrst_sif_addr, 0x69);
	mdelay(5);
}

static void nvt_ts_eng_reset(struct nvt_ts_data *data)
{
	nvt_ts_write_addr(data, NVT_ENG_RST_ADDR, 0x5a);
	mdelay(1);
}

static void nvt_ts_sw_reset_idle(struct nvt_ts_data *data)
{
	nvt_ts_write_addr(data, data->swrst_sif_addr, 0xaa);
	usleep_range(15000, 16000);
}

static void nvt_ts_clear_aci_error(struct nvt_ts_data *data)
{
	if (!data->aci_err_clr_addr)
		return;

	nvt_ts_write_addr(data, data->aci_err_clr_addr, 0xa5);
	nvt_ts_set_page(data, data->event_buf_addr);
}

static int nvt_ts_check_trim(struct nvt_ts_data *data)
{
	u8 buf[7] = { 0 };
	unsigned int t, list, i, retry;
	int ret;

	for (t = 0; t < ARRAY_SIZE(nvt_hw_regs_table); t++) {
		data->swrst_sif_addr = nvt_hw_regs_table[t].swrst_sif_addr;

		for (retry = 0; retry < NVT_TRIM_RETRIES; retry++) {
			u32 trim_addr = nvt_hw_regs_table[t].chip_ver_trim_addr;

			nvt_ts_bootloader_reset(data);
			nvt_ts_set_page(data, trim_addr);

			/* Dummy write selects the read index, then read the ID. */
			buf[0] = trim_addr & 0x7f;
			ret = nvt_ts_spi_write(data, buf, sizeof(buf));
			if (ret)
				continue;
			buf[0] = trim_addr & 0x7f;
			ret = nvt_ts_spi_read(data, buf, sizeof(buf));
			if (ret)
				continue;

			for (list = 0; list < ARRAY_SIZE(nvt_trim_ids); list++) {
				for (i = 0; i < 6; i++) {
					if (!nvt_trim_ids[list].mask[i])
						continue;
					if (buf[i + 1] != nvt_trim_ids[list].id[i])
						break;
				}
				if (i == 6) {
					data->event_buf_addr =
						nvt_trim_ids[list].event_buf_addr;
					data->aci_err_clr_addr =
						nvt_trim_ids[list].aci_err_clr_addr;
					return 0;
				}
			}

			usleep_range(10000, 11000);
		}
	}

	/* A successful SPI read that matches no known trim ID is still a
	 * failure to identify the chip; never report success here.
	 */
	dev_err(&data->client->dev, "trim ID not recognised, not an NT36528\n");
	return -ENODEV;
}

static int nvt_ts_get_fw_info(struct nvt_ts_data *data)
{
	u8 buf[NVT_FWINFO_LEN] = { 0 };
	int retry, ret;

	for (retry = 0; retry < NVT_FWINFO_RETRIES; retry++) {
		ret = nvt_ts_set_page(data, data->event_buf_addr |
				      NVT_EVENT_MAP_FWINFO);
		if (ret)
			continue;

		buf[0] = NVT_EVENT_MAP_FWINFO;
		ret = nvt_ts_spi_read(data, buf, sizeof(buf));
		if (ret)
			continue;

		if (buf[1] + buf[2] == 0xff)
			break;

		dev_err(&data->client->dev,
			"FW info broken, fw_ver=0x%02x ~fw_ver=0x%02x\n",
			buf[1], buf[2]);
	}

	if (retry == NVT_FWINFO_RETRIES)
		return -EIO;

	data->fw_ver = buf[1];
	data->pid = buf[35] | (buf[36] << 8);
	dev_info(&data->client->dev,
		 "firmware version 0x%02x, PID 0x%04x, %u x %u channels\n",
		 data->fw_ver, data->pid, buf[3], buf[4]);
	return 0;
}

static int nvt_ts_point_data_checksum(u8 *buf)
{
	u8 checksum = 0;
	int i;

	for (i = 0; i < NVT_POINT_DATA_CHECKSUM_LEN - 1; i++)
		checksum += buf[i + 1];
	checksum = ~checksum + 1;

	if (checksum != buf[NVT_POINT_DATA_CHECKSUM_LEN]) {
		pr_debug("nvt-ts-spi: point checksum mismatch (got 0x%02x, want 0x%02x)\n",
			 buf[NVT_POINT_DATA_CHECKSUM_LEN], checksum);
		return -EINVAL;
	}
	return 0;
}

static irqreturn_t nvt_ts_irq(int irq, void *dev_id)
{
	struct nvt_ts_data *data = dev_id;
	u8 point_data[NVT_POINT_DATA_LEN + 1] = { 0 };
	bool press_id[NVT_TOUCH_MAX_FINGERS] = { };
	int i, finger_cnt = 0, error;
	unsigned int slot, x, y, w, p;
	bool active;
	u8 *touch;

	/* Firmware still booting: the whole packet reads 0x77. */
	point_data[0] = NVT_TOUCH_START;
	error = nvt_ts_spi_read(data, point_data, sizeof(point_data));
	if (error)
		return IRQ_HANDLED;

	for (i = 1; i < 7; i++) {
		if (point_data[i] != 0x77)
			break;
	}
	if (i == 7)
		return IRQ_HANDLED;

	/* Watchdog reset pattern: ten consecutive 0xFD/0xFE packets mean
	 * the firmware is stuck in reset; idle-reset it and clear the
	 * ACI error flag, as the downstream driver does.
	 */
	for (i = 1; i < 7; i++) {
		if (point_data[i] != 0xfd && point_data[i] != 0xfe) {
			data->wdt_recovery_cnt = 0;
			break;
		}
	}
	if (i == 7) {
		if (++data->wdt_recovery_cnt > NVT_WDT_RECOVERY_MAX) {
			data->wdt_recovery_cnt = 0;
			nvt_ts_sw_reset_idle(data);
			nvt_ts_clear_aci_error(data);
		}
		return IRQ_HANDLED;
	}

	if (nvt_ts_point_data_checksum(point_data))
		return IRQ_HANDLED;

	for (i = 0; i < NVT_TOUCH_MAX_FINGERS; i++) {
		touch = &point_data[1 + i * NVT_TOUCH_SIZE];

		if (touch[0] == NVT_TOUCH_INVALID)
			continue;

		slot = touch[0] >> NVT_TOUCH_SLOT_SHIFT;
		if (slot < 1 || slot > NVT_TOUCH_MAX_FINGERS)
			continue;

		switch (touch[0] & NVT_TOUCH_TYPE_MASK) {
		case NVT_TOUCH_NEW:
		case NVT_TOUCH_UPDATE:
			active = true;
			break;
		case NVT_TOUCH_RELEASE:
			active = false;
			break;
		default:
			continue;
		}

		if (!active)
			continue;

		x = (touch[1] << 4) | (touch[3] >> 4);
		y = (touch[2] << 4) | (touch[3] & 0x0f);
		if (x > NVT_TOUCH_MAX_WIDTH - 1 || y > NVT_TOUCH_MAX_HEIGHT - 1)
			continue;
		w = touch[4];
		if (!w)
			w = 1;
		if (i < 2)
			p = touch[5] + (point_data[63 + i] << 8);
		else
			p = touch[5];
		if (p > NVT_TOUCH_FORCE_MAX)
			p = NVT_TOUCH_FORCE_MAX;
		if (!p)
			p = 1;

		press_id[slot - 1] = true;
		input_mt_slot(data->input, slot - 1);
		input_mt_report_slot_state(data->input, MT_TOOL_FINGER, true);
		touchscreen_report_pos(data->input, &data->prop, x, y, true);
		input_report_abs(data->input, ABS_MT_TOUCH_MAJOR, w);
		input_report_abs(data->input, ABS_MT_PRESSURE, p);
		finger_cnt++;
	}

	for (i = 0; i < NVT_TOUCH_MAX_FINGERS; i++) {
		if (press_id[i])
			continue;
		input_mt_slot(data->input, i);
		input_report_abs(data->input, ABS_MT_TOUCH_MAJOR, 0);
		input_report_abs(data->input, ABS_MT_PRESSURE, 0);
		input_mt_report_slot_state(data->input, MT_TOOL_FINGER, false);
	}

	input_report_key(data->input, BTN_TOUCH, finger_cnt > 0);
	input_mt_sync_frame(data->input);
	input_sync(data->input);

	return IRQ_HANDLED;
}

static int nvt_ts_start(struct input_dev *dev)
{
	struct nvt_ts_data *data = input_get_drvdata(dev);

	gpiod_set_value_cansleep(data->reset_gpio, 0);
	usleep_range(10000, 11000);
	enable_irq(data->client->irq);
	return 0;
}

static void nvt_ts_stop(struct input_dev *dev)
{
	struct nvt_ts_data *data = input_get_drvdata(dev);

	disable_irq(data->client->irq);
	gpiod_set_value_cansleep(data->reset_gpio, 1);
}

static int nvt_ts_suspend(struct device *dev)
{
	struct nvt_ts_data *data = spi_get_drvdata(to_spi_device(dev));

	guard(mutex)(&data->input->mutex);

	if (input_device_enabled(data->input))
		nvt_ts_stop(data->input);

	return 0;
}

static int nvt_ts_resume(struct device *dev)
{
	struct nvt_ts_data *data = spi_get_drvdata(to_spi_device(dev));

	guard(mutex)(&data->input->mutex);

	if (input_device_enabled(data->input))
		nvt_ts_start(data->input);

	return 0;
}

static DEFINE_SIMPLE_DEV_PM_OPS(nvt_ts_pm_ops, nvt_ts_suspend, nvt_ts_resume);

static int nvt_ts_probe(struct spi_device *client)
{
	struct device *dev = &client->dev;
	struct nvt_ts_data *data;
	struct input_dev *input;
	unsigned int trigger;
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
	mutex_init(&data->xfer_lock);

	data->tx_buf = devm_kzalloc(dev, NVT_XFER_BUF_LEN, GFP_KERNEL);
	data->rx_buf = devm_kzalloc(dev, NVT_XFER_BUF_LEN, GFP_KERNEL);
	if (!data->tx_buf || !data->rx_buf)
		return -ENOMEM;

	if (client->controller->flags & SPI_CONTROLLER_HALF_DUPLEX) {
		dev_err(dev, "full duplex not supported by controller\n");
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

	gpiod_set_value_cansleep(data->reset_gpio, 0);
	usleep_range(10000, 11000);

	nvt_ts_eng_reset(data);

	error = nvt_ts_check_trim(data);
	if (error)
		return error;

	error = nvt_ts_get_fw_info(data);
	if (error) {
		dev_err(dev, "no usable firmware in the touch IC\n");
		return error;
	}

	input = devm_input_allocate_device(dev);
	if (!input)
		return -ENOMEM;

	input->name = dev_name(&client->dev);
	input->id.bustype = BUS_SPI;
	input->open = nvt_ts_start;
	input->close = nvt_ts_stop;

	touchscreen_parse_properties(input, true, &data->prop);
	input_set_abs_params(input, ABS_MT_POSITION_X, 0,
			     data->prop.max_x ? data->prop.max_x :
			     NVT_TOUCH_MAX_WIDTH - 1, 0, 0);
	input_set_abs_params(input, ABS_MT_POSITION_Y, 0,
			     data->prop.max_y ? data->prop.max_y :
			     NVT_TOUCH_MAX_HEIGHT - 1, 0, 0);
	input_set_abs_params(input, ABS_MT_PRESSURE, 0, NVT_TOUCH_FORCE_MAX, 0, 0);
	input_set_abs_params(input, ABS_MT_TOUCH_MAJOR, 0, 255, 0, 0);

	error = input_mt_init_slots(input, NVT_TOUCH_MAX_FINGERS,
				    INPUT_MT_DIRECT | INPUT_MT_DROP_UNUSED);
	if (error)
		return error;

	data->input = input;
	input_set_drvdata(input, data);

	/* The DT cell carries the trigger; fall back to the edge the
	 * downstream driver hardcodes if it does not.
	 */
	trigger = irq_get_trigger_type(client->irq);
	if (!trigger)
		trigger = IRQ_TYPE_EDGE_RISING;

	error = devm_request_threaded_irq(dev, client->irq, NULL, nvt_ts_irq,
					  IRQF_ONESHOT | IRQF_NO_AUTOEN |
					  trigger, dev_name(&client->dev), data);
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

static const struct of_device_id nvt_ts_spi_of_match[] = {
	{ .compatible = "novatek,NVT-ts-spi" },
	{ }
};
MODULE_DEVICE_TABLE(of, nvt_ts_spi_of_match);

static struct spi_driver nvt_ts_spi_driver = {
	.driver = {
		.name = "novatek-nvt-ts-spi",
		.pm = pm_sleep_ptr(&nvt_ts_pm_ops),
		.of_match_table = nvt_ts_spi_of_match,
	},
	.probe = nvt_ts_probe,
};
module_spi_driver(nvt_ts_spi_driver);

MODULE_DESCRIPTION("Novatek NT36528A SPI touchscreen driver");
MODULE_AUTHOR("Muse (port of the downstream nt36528a_spi protocol)");
MODULE_LICENSE("GPL");
