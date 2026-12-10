// SPDX-License-Identifier: GPL-2.0
/*
 * Broadcom BCM43xx combo-chip FM radio driver.
 *
 * The tuner lives in the Broadcom combo chip and is controlled through
 * HCI vendor commands (opcode 0xfc15) on the Bluetooth UART. The chip is
 * powered through the bcm43xx Bluetooth driver and the UART is claimed
 * through the Samsung serial driver in polled raw mode.
 *
 * The driver exposes /dev/radio0 so userspace does not need a vendor
 * daemon for the tuner.
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/err.h>
#include <linux/init.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/platform_device.h>
#include <linux/of.h>
#include <linux/uaccess.h>
#include <linux/mutex.h>
#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/slab.h>
#include <linux/jiffies.h>
#include <linux/serial_core.h>
#include <linux/bcm43xx_fm.h>

#include "bcm43xx_fm_ioctl.h"

#define BCMFM_HCI_COMMAND_PKT		0x01
#define BCMFM_HCI_EVENT_PKT		0x04
#define BCMFM_EVT_CMD_COMPLETE		0x0e
#define BCMFM_EVT_VENDOR		0xff

#define BCMFM_HCI_RESET			0x0c03
#define BCMFM_HCI_READ_LOCAL_NAME	0x0c14
#define BCMFM_HCI_VSC_DOWNLOAD_MINIDRV	0xfc2e

#define BCMFM_FM_VSC_OPCODE		0xfc15
#define BCMFM_FM_VSC_PIN_CFG		0xfc61
#define BCMFM_FM_VSE_SUBCODE		0x08

#define BCMFM_REG_RDS_SYS		0x00
#define BCMFM_REG_FM_CTRL		0x01
#define BCMFM_REG_RDS_CTL0		0x02
#define BCMFM_REG_AUD_CTL0		0x05
#define BCMFM_REG_SCH_CTL0		0x07
#define BCMFM_REG_SEARCH_SNR		0x08
#define BCMFM_REG_SCH_TUNE		0x09
#define BCMFM_REG_FM_FREQ		0x0a
#define BCMFM_REG_RSSI			0x0f
#define BCMFM_REG_FM_RDS_MSK		0x10
#define BCMFM_REG_FM_RDS_FLAG		0x12
#define BCMFM_REG_RDS_WLINE		0x14
#define BCMFM_REG_PCM_ROUTE		0x4d
#define BCMFM_REG_RDS_DATA		0x80
#define BCMFM_REG_SNR			0xdf
#define BCMFM_REG_VOLUME_CTRL		0xf8
#define BCMFM_REG_SEARCH_BOUND		0xfb
#define BCMFM_REG_SEARCH_METH		0xfc
#define BCMFM_REG_SCH_STEP		0xfd
#define BCMFM_REG_PRESET_MAX		0xfe

#define BCMFM_REG_RD			0x01
#define BCMFM_REG_WR			0x00

#define BCMFM_FM_SYS_OFF		0x00
#define BCMFM_FM_SYS_ON			0x01
#define BCMFM_FM_SYS_RDS_ON		0x02

#define BCMFM_FM_CTRL_BAND_WEST		0x00
#define BCMFM_FM_CTRL_BAND_EAST		0x01
#define BCMFM_FM_CTRL_STEREO_AUTO	0x02

#define BCMFM_FM_AUD_RF_MUTE		0x0001
#define BCMFM_FM_AUD_MANUAL_MUTE	0x0002
#define BCMFM_FM_AUD_ZMUTE_L_OFF	0x0004
#define BCMFM_FM_AUD_ZMUTE_R_OFF	0x0008
#define BCMFM_FM_AUD_DAC_ON		0x0010
#define BCMFM_FM_AUD_I2S_ON		0x0020
#define BCMFM_FM_AUD_DEEMPH_75		0x0040
#define BCMFM_FM_AUD_BANDWIDTH		0x0080

#define BCMFM_FM_TUNE_MODE_PRESET	0x01
#define BCMFM_FM_TUNE_MODE_SEEK		0x02
#define BCMFM_FM_TUNE_MODE_STOP		0x00
#define BCMFM_FM_SCAN_UP		0x80

#define BCMFM_FM_MASK_TUNE_CMPL		0x0001
#define BCMFM_FM_MASK_TUNE_FAIL		0x0002
#define BCMFM_FM_MASK_RDS_DATA		0x0004

#define BCMFM_FM_STEP_50KHZ		50
#define BCMFM_FM_STEP_100KHZ		100
#define BCMFM_FM_STEP_200KHZ		200

#define BCMFM_FM_SCAN_METHOD_NORMAL	0x00
#define BCMFM_FM_SCAN_DIRECT_MASK	0xf0
#define BCMFM_FM_DEFAULT_RSSI_THRESH	105

#define BCMFM_RDS_CTRL_FIFO_FLUSH	0x02
#define BCMFM_RDS_WLINE_TUPLES		64
#define BCMFM_FM_SEARCH_SNR		10
#define BCMFM_FM_DEFAULT_VOLUME		255

#define BCMFM_FM_ENABLE_DELAY_MS	300
#define BCMFM_FM_TUNE_TIMEOUT_MS	4000
#define BCMFM_FM_SEEK_TIMEOUT_MS	20000

#define BCMFM_EVENT_QUEUE_MAX		8
#define BCMFM_FM_PIN_PAYLOAD_LEN	5

#define BCMFM_BAND_WEST			1
#define BCMFM_BAND_EAST			3
#define BCMFM_DEFAULT_FREQ_KHZ		100000

struct bcmfm_event {
	u8 data[300];
	int len;
};

struct bcmfm {
	struct miscdevice misc;
	struct device *dev;
	struct mutex lock;
	struct uart_port *port;
	bool powered;
	bool muted;
	bool rds;
	int band;
	int open_count;
	unsigned int freq_khz;
	char chip_name[64];
	const char *firmware_name;
	unsigned int uart_line;
	struct bcmfm_event queue[BCMFM_EVENT_QUEUE_MAX];
	int queue_head;
	int queue_count;
};

static struct bcmfm *bcmfm;

static const u8 bcmfm_default_pins[BCMFM_FM_PIN_PAYLOAD_LEN] = {
	0x07, 0x19, 0x18, 0x19, 0x19,
};

static void bcmfm_queue_push(struct bcmfm *fm, const u8 *evt, int len)
{
	int idx;

	if (fm->queue_count == BCMFM_EVENT_QUEUE_MAX) {
		fm->queue_head = (fm->queue_head + 1) % BCMFM_EVENT_QUEUE_MAX;
		fm->queue_count--;
	}
	idx = (fm->queue_head + fm->queue_count) % BCMFM_EVENT_QUEUE_MAX;
	if (len > (int)sizeof(fm->queue[idx].data))
		len = sizeof(fm->queue[idx].data);
	memcpy(fm->queue[idx].data, evt, len);
	fm->queue[idx].len = len;
	fm->queue_count++;
}

static int bcmfm_queue_pop(struct bcmfm *fm, u8 *out, int outsz)
{
	struct bcmfm_event *e;
	int len;

	if (fm->queue_count == 0)
		return -ENODATA;
	e = &fm->queue[fm->queue_head];
	len = min_t(int, e->len, outsz);
	memcpy(out, e->data, len);
	fm->queue_head = (fm->queue_head + 1) % BCMFM_EVENT_QUEUE_MAX;
	fm->queue_count--;
	return len;
}

static int bcmfm_uart_write(struct bcmfm *fm, const u8 *buf, int len,
			    int timeout_ms)
{
	int n;

	if (!fm->port)
		return -ENODEV;
	n = s3c24xx_serial_fm_write(fm->port, buf, len, timeout_ms);
	return n == len ? 0 : -EIO;
}

static int bcmfm_uart_read_exact(struct bcmfm *fm, u8 *buf, int len,
				 int timeout_ms)
{
	unsigned long deadline = jiffies + msecs_to_jiffies(timeout_ms);
	int got = 0;

	if (!fm->port)
		return -ENODEV;

	while (got < len) {
		int remaining;
		int n;

		if (time_after_eq(jiffies, deadline))
			return -ETIMEDOUT;
		remaining = (int)jiffies_to_msecs(deadline - jiffies);
		if (remaining <= 0)
			return -ETIMEDOUT;
		n = s3c24xx_serial_fm_read(fm->port, buf + got, len - got,
					   remaining);
		if (n < 0)
			return n;
		if (n == 0)
			return -ETIMEDOUT;
		got += n;
	}

	return 0;
}

static int bcmfm_hci_recv(struct bcmfm *fm, u8 *evt, int evtsz, int timeout_ms)
{
	u8 type;
	u8 hdr[2];
	int ret;

	do {
		ret = bcmfm_uart_read_exact(fm, &type, 1, timeout_ms);
		if (ret < 0)
			return ret;
	} while (type != BCMFM_HCI_EVENT_PKT);

	ret = bcmfm_uart_read_exact(fm, hdr, 2, 500);
	if (ret < 0)
		return ret;
	if (hdr[1] > evtsz - 2)
		return -EMSGSIZE;
	evt[0] = hdr[0];
	evt[1] = hdr[1];
	if (hdr[1]) {
		ret = bcmfm_uart_read_exact(fm, evt + 2, hdr[1], 500);
		if (ret < 0)
			return ret;
	}
	return hdr[1] + 2;
}

static int bcmfm_hci_send(struct bcmfm *fm, u16 opcode, const u8 *param,
			  u8 plen)
{
	u8 buf[260];
	int len = 4 + plen;

	buf[0] = BCMFM_HCI_COMMAND_PKT;
	buf[1] = opcode & 0xff;
	buf[2] = opcode >> 8;
	buf[3] = plen;
	if (plen)
		memcpy(buf + 4, param, plen);

	return bcmfm_uart_write(fm, buf, len, 3000);
}

static int bcmfm_hci_command(struct bcmfm *fm, u16 opcode, const u8 *param,
			     u8 plen, u8 *resp, int respsz, int timeout_ms)
{
	u8 evt[300];
	int n, tries;

	if (bcmfm_hci_send(fm, opcode, param, plen) < 0)
		return -EIO;

	for (tries = 0; tries < 16; tries++) {
		n = bcmfm_hci_recv(fm, evt, sizeof(evt), timeout_ms);
		if (n < 0)
			return n;
		if (evt[0] == BCMFM_EVT_CMD_COMPLETE && n >= 5) {
			u16 op = (u16)evt[3] | ((u16)evt[4] << 8);

			if (op != opcode)
				continue;
			if (resp) {
				int cp = n - 5;

				if (cp > respsz)
					cp = respsz;
				memcpy(resp, evt + 5, cp);
				return cp;
			}
			return n - 5;
		}
		if (evt[0] == BCMFM_EVT_VENDOR)
			bcmfm_queue_push(fm, evt, n);
	}

	return -ETIMEDOUT;
}

static int bcmfm_fm_cmd(struct bcmfm *fm, const u8 *param, u8 len,
			u8 *resp, int respsz)
{
	return bcmfm_hci_command(fm, BCMFM_FM_VSC_OPCODE, param, len,
				 resp, respsz, 3000);
}

static int bcmfm_fm_reg_write(struct bcmfm *fm, u8 reg, const u8 *val,
			      u8 len)
{
	u8 cmd[64];
	u8 resp[64];
	int rc;

	if (len > sizeof(cmd) - 2)
		return -EINVAL;
	cmd[0] = reg;
	cmd[1] = BCMFM_REG_WR;
	if (len)
		memcpy(cmd + 2, val, len);
	rc = bcmfm_fm_cmd(fm, cmd, 2 + len, resp, sizeof(resp));
	if (rc < 3 || resp[0] != 0 || resp[1] != reg ||
	    resp[2] != BCMFM_REG_WR)
		return -EIO;
	return 0;
}

static int bcmfm_fm_reg_write8(struct bcmfm *fm, u8 reg, u8 val)
{
	return bcmfm_fm_reg_write(fm, reg, &val, 1);
}

static int bcmfm_fm_reg_write16(struct bcmfm *fm, u8 reg, u16 val)
{
	u8 p[2];

	p[0] = val & 0xff;
	p[1] = val >> 8;
	return bcmfm_fm_reg_write(fm, reg, p, 2);
}

static int bcmfm_fm_reg_read(struct bcmfm *fm, u8 reg, u8 len, u8 *out,
			     int outsz)
{
	u8 cmd[3];
	u8 resp[128];
	int rc, n;

	cmd[0] = reg;
	cmd[1] = BCMFM_REG_RD;
	cmd[2] = len;
	rc = bcmfm_fm_cmd(fm, cmd, 3, resp, sizeof(resp));
	if (rc < 3 || resp[0] != 0 || resp[1] != reg ||
	    resp[2] != BCMFM_REG_RD)
		return -EIO;
	n = rc - 3;
	if (n > outsz)
		n = outsz;
	if (n > 0)
		memcpy(out, resp + 3, n);
	return n;
}

static int bcmfm_fm_enable(struct bcmfm *fm, int rds)
{
	u8 val = BCMFM_FM_SYS_ON;

	if (rds)
		val |= BCMFM_FM_SYS_RDS_ON;
	if (bcmfm_fm_reg_write8(fm, BCMFM_REG_RDS_SYS, val) < 0)
		return -EIO;
	msleep(BCMFM_FM_ENABLE_DELAY_MS);
	return 0;
}

static int bcmfm_fm_disable(struct bcmfm *fm)
{
	bcmfm_fm_reg_write16(fm, BCMFM_REG_AUD_CTL0,
			     BCMFM_FM_AUD_MANUAL_MUTE);
	return bcmfm_fm_reg_write8(fm, BCMFM_REG_RDS_SYS, BCMFM_FM_SYS_OFF);
}

static int bcmfm_fm_set_band(struct bcmfm *fm, int band)
{
	u8 boundary[4] = { 0, 0, 0, 0 };
	u8 ctrl;
	u16 high = 0, low = 0;

	switch (band) {
	case BCMFM_BAND_WEST:
		ctrl = BCMFM_FM_CTRL_STEREO_AUTO | BCMFM_FM_CTRL_BAND_WEST;
		break;
	case BCMFM_BAND_EAST:
		ctrl = BCMFM_FM_CTRL_STEREO_AUTO | BCMFM_FM_CTRL_BAND_EAST;
		high = 108000 - 64000;
		low = 76000 - 64000;
		boundary[0] = high & 0xff;
		boundary[1] = high >> 8;
		boundary[2] = low & 0xff;
		boundary[3] = low >> 8;
		break;
	default:
		return -EINVAL;
	}

	if (bcmfm_fm_reg_write(fm, BCMFM_REG_SEARCH_BOUND, boundary,
			       (u8)sizeof(boundary)) < 0)
		return -EIO;
	if (bcmfm_fm_reg_write8(fm, BCMFM_REG_FM_CTRL, ctrl) < 0)
		return -EIO;
	if (bcmfm_fm_reg_write16(fm, BCMFM_REG_SCH_STEP,
				 BCMFM_FM_STEP_100KHZ) < 0)
		return -EIO;
	return bcmfm_fm_reg_write16(fm, BCMFM_REG_SEARCH_SNR,
				    BCMFM_FM_SEARCH_SNR);
}

static int bcmfm_fm_set_audio(struct bcmfm *fm, int i2s, int dac, int muted)
{
	u16 ctl = BCMFM_FM_AUD_RF_MUTE | BCMFM_FM_AUD_ZMUTE_L_OFF |
		  BCMFM_FM_AUD_ZMUTE_R_OFF;

	if (i2s)
		ctl |= BCMFM_FM_AUD_I2S_ON;
	if (dac)
		ctl |= BCMFM_FM_AUD_DAC_ON;
	if (muted)
		ctl |= BCMFM_FM_AUD_MANUAL_MUTE;
	return bcmfm_fm_reg_write16(fm, BCMFM_REG_AUD_CTL0, ctl);
}

static int bcmfm_fm_set_mute(struct bcmfm *fm, int mute)
{
	u8 cur[2];
	u16 ctl;

	if (bcmfm_fm_reg_read(fm, BCMFM_REG_AUD_CTL0, 2, cur, sizeof(cur)) < 2)
		return -EIO;
	ctl = (u16)cur[0] | ((u16)cur[1] << 8);
	if (mute)
		ctl |= BCMFM_FM_AUD_MANUAL_MUTE;
	else
		ctl &= ~BCMFM_FM_AUD_MANUAL_MUTE;
	return bcmfm_fm_reg_write16(fm, BCMFM_REG_AUD_CTL0, ctl);
}

static int bcmfm_fm_set_volume(struct bcmfm *fm, u8 vol)
{
	return bcmfm_fm_reg_write16(fm, BCMFM_REG_VOLUME_CTRL, vol);
}

static int bcmfm_fm_clear_flags(struct bcmfm *fm)
{
	u8 flags[2];

	if (bcmfm_fm_reg_read(fm, BCMFM_REG_FM_RDS_FLAG, 2, flags,
			      sizeof(flags)) < 2)
		return -EIO;
	return 0;
}

static int bcmfm_fm_wait_tune(struct bcmfm *fm, int timeout_ms, u16 *flags)
{
	u8 evt[300];
	int n;

	for (;;) {
		n = bcmfm_queue_pop(fm, evt, sizeof(evt));
		if (n < 0)
			n = bcmfm_hci_recv(fm, evt, sizeof(evt), timeout_ms);
		if (n < 0)
			return n;
		if (n > 2 && evt[0] == BCMFM_EVT_VENDOR &&
		    evt[2] == BCMFM_FM_VSE_SUBCODE)
			break;
	}

	return bcmfm_fm_reg_read(fm, BCMFM_REG_FM_RDS_FLAG, 2, (u8 *)flags,
				 sizeof(*flags)) < 2 ? -EIO : 0;
}

static int bcmfm_fm_tune(struct bcmfm *fm, unsigned int khz)
{
	u16 flags = 0;

	if (bcmfm_fm_reg_write16(fm, BCMFM_REG_FM_FREQ, khz - 64000) < 0)
		return -EIO;
	if (bcmfm_fm_clear_flags(fm) < 0)
		return -EIO;
	if (bcmfm_fm_reg_write16(fm, BCMFM_REG_FM_RDS_MSK,
				 BCMFM_FM_MASK_TUNE_CMPL |
				 BCMFM_FM_MASK_TUNE_FAIL) < 0)
		return -EIO;
	if (bcmfm_fm_reg_write8(fm, BCMFM_REG_SCH_TUNE,
				BCMFM_FM_TUNE_MODE_PRESET) < 0)
		return -EIO;
	if (bcmfm_fm_wait_tune(fm, BCMFM_FM_TUNE_TIMEOUT_MS, &flags) < 0)
		return -EIO;
	if (flags & BCMFM_FM_MASK_TUNE_FAIL)
		return -EIO;
	if (fm->rds &&
	    bcmfm_fm_reg_write8(fm, BCMFM_REG_RDS_CTL0,
				BCMFM_RDS_CTRL_FIFO_FLUSH) < 0)
		return -EIO;
	return 0;
}

static int bcmfm_fm_seek(struct bcmfm *fm, unsigned int start_khz, int up,
			 unsigned int *found_khz)
{
	u16 flags = 0;
	u16 reg = 0;
	u8 sch_ctl;

	if (bcmfm_fm_reg_write8(fm, BCMFM_REG_SEARCH_METH,
				BCMFM_FM_SCAN_METHOD_NORMAL) < 0)
		return -EIO;
	if (bcmfm_fm_reg_write8(fm, BCMFM_REG_PRESET_MAX, 0) < 0)
		return -EIO;
	sch_ctl = BCMFM_FM_DEFAULT_RSSI_THRESH |
		  ((up ? BCMFM_FM_SCAN_UP : 0) & BCMFM_FM_SCAN_DIRECT_MASK);
	if (bcmfm_fm_reg_write8(fm, BCMFM_REG_SCH_CTL0, sch_ctl) < 0)
		return -EIO;
	if (bcmfm_fm_reg_write16(fm, BCMFM_REG_FM_FREQ,
				 start_khz - 64000) < 0)
		return -EIO;
	if (bcmfm_fm_clear_flags(fm) < 0)
		return -EIO;
	if (bcmfm_fm_reg_write16(fm, BCMFM_REG_FM_RDS_MSK,
				 BCMFM_FM_MASK_TUNE_CMPL |
				 BCMFM_FM_MASK_TUNE_FAIL) < 0)
		return -EIO;
	if (bcmfm_fm_reg_write8(fm, BCMFM_REG_SCH_TUNE,
				BCMFM_FM_TUNE_MODE_SEEK) < 0)
		return -EIO;
	if (bcmfm_fm_wait_tune(fm, BCMFM_FM_SEEK_TIMEOUT_MS, &flags) < 0)
		return -EIO;
	if (flags & BCMFM_FM_MASK_TUNE_FAIL)
		return -EIO;
	if (bcmfm_fm_reg_read(fm, BCMFM_REG_FM_FREQ, 2, (u8 *)&reg,
			      sizeof(reg)) < 2)
		return -EIO;
	*found_khz = (unsigned int)reg + 64000;
	if (fm->rds &&
	    bcmfm_fm_reg_write8(fm, BCMFM_REG_RDS_CTL0,
				BCMFM_RDS_CTRL_FIFO_FLUSH) < 0)
		return -EIO;
	return 0;
}

static int bcmfm_fm_get_rssi(struct bcmfm *fm, int *rssi)
{
	u8 val;

	if (bcmfm_fm_reg_read(fm, BCMFM_REG_RSSI, 1, &val,
			      sizeof(val)) < 1)
		return -EIO;
	*rssi = -(int)((0x80 - val) & 0x7f);
	return 0;
}

static int bcmfm_fm_get_snr(struct bcmfm *fm, int *snr)
{
	u8 val;

	if (bcmfm_fm_reg_read(fm, BCMFM_REG_SNR, 1, &val, sizeof(val)) < 1)
		return -EIO;
	*snr = val;
	return 0;
}

static int bcmfm_fm_enable_rds(struct bcmfm *fm, int on)
{
	u8 cur;
	u8 val;

	if (bcmfm_fm_reg_read(fm, BCMFM_REG_RDS_SYS, 1, &cur, sizeof(cur)) < 1)
		return -EIO;
	val = cur;
	if (on)
		val |= BCMFM_FM_SYS_RDS_ON;
	else
		val &= ~BCMFM_FM_SYS_RDS_ON;
	if (bcmfm_fm_reg_write8(fm, BCMFM_REG_RDS_SYS, val) < 0)
		return -EIO;
	if (bcmfm_fm_reg_write8(fm, BCMFM_REG_RDS_CTL0,
				BCMFM_RDS_CTRL_FIFO_FLUSH) < 0)
		return -EIO;
	if (on && bcmfm_fm_reg_write8(fm, BCMFM_REG_RDS_WLINE,
				      BCMFM_RDS_WLINE_TUPLES) < 0)
		return -EIO;
	return 0;
}

static int bcmfm_fm_read_rds(struct bcmfm *fm, u8 *buf, int bufsz)
{
	if (bufsz > 255)
		bufsz = 255;
	return bcmfm_fm_reg_read(fm, BCMFM_REG_RDS_DATA, bufsz, buf, bufsz);
}

static int bcmfm_fm_set_pins(struct bcmfm *fm, const u8 *pins)
{
	u8 resp[64];
	int rc;

	rc = bcmfm_hci_command(fm, BCMFM_FM_VSC_PIN_CFG, pins,
			       BCMFM_FM_PIN_PAYLOAD_LEN, resp, sizeof(resp),
			       3000);
	if (rc < 1 || resp[0] != 0)
		return -EIO;
	return 0;
}

static int bcmfm_download_firmware(struct bcmfm *fm,
				   const struct firmware *fw)
{
	const u8 *p = fw->data;
	int left = fw->size;
	u8 resp[64];
	int count = 0;

	if (bcmfm_hci_command(fm, BCMFM_HCI_VSC_DOWNLOAD_MINIDRV, NULL, 0,
			      resp, sizeof(resp), 2000) < 0)
		return -EIO;
	msleep(50);

	while (left >= 3) {
		u16 op = (u16)p[0] | ((u16)p[1] << 8);
		u8 len = p[2];

		p += 3;
		left -= 3;
		if (len > left)
			return -EINVAL;
		if (bcmfm_hci_command(fm, op, p, len, resp, sizeof(resp),
				      2000) < 0)
			return -EIO;
		p += len;
		left -= len;
		count++;
	}

	if (!count)
		return -EINVAL;

	msleep(200);
	if (bcmfm_hci_command(fm, BCMFM_HCI_RESET, NULL, 0, resp,
			      sizeof(resp), 2000) < 0)
		return -EIO;
	msleep(100);
	return 0;
}

static int bcmfm_power_up_locked(struct bcmfm *fm)
{
	const struct firmware *fw = NULL;
	struct uart_port *port;
	u8 resp[260];
	int ret;

	if (fm->powered)
		return 0;

	port = s3c24xx_serial_fm_claim(fm->uart_line);
	if (IS_ERR(port))
		return PTR_ERR(port);
	fm->port = port;

	ret = bcm43xx_fm_power_cycle();
	if (ret < 0)
		goto err_release;

	ret = bcmfm_hci_command(fm, BCMFM_HCI_RESET, NULL, 0, resp,
				sizeof(resp), 2000);
	if (ret < 0)
		goto err_power;
	msleep(50);

	ret = request_firmware(&fw, fm->firmware_name, fm->dev);
	if (ret < 0)
		goto err_power;
	ret = bcmfm_download_firmware(fm, fw);
	release_firmware(fw);
	fw = NULL;
	if (ret < 0)
		goto err_power;

	ret = bcmfm_hci_command(fm, BCMFM_HCI_RESET, NULL, 0, resp,
				sizeof(resp), 2000);
	if (ret < 0)
		goto err_power;
	msleep(100);

	fm->chip_name[0] = '\0';
	ret = bcmfm_hci_command(fm, BCMFM_HCI_READ_LOCAL_NAME, NULL, 0, resp,
				sizeof(resp), 2000);
	if (ret > 1) {
		int n = ret - 1;

		if (n > (int)sizeof(fm->chip_name) - 1)
			n = sizeof(fm->chip_name) - 1;
		memcpy(fm->chip_name, resp + 1, n);
		fm->chip_name[n] = '\0';
	}

	ret = bcmfm_fm_enable(fm, 0);
	if (ret < 0)
		goto err_power;
	ret = bcmfm_fm_reg_write8(fm, BCMFM_REG_RDS_CTL0,
				  BCMFM_RDS_CTRL_FIFO_FLUSH);
	if (ret < 0)
		goto err_power;
	ret = bcmfm_fm_set_band(fm, fm->band);
	if (ret < 0)
		goto err_power;
	ret = bcmfm_fm_set_audio(fm, 1, 0, 0);
	if (ret < 0)
		goto err_power;
	ret = bcmfm_fm_set_volume(fm, BCMFM_FM_DEFAULT_VOLUME);
	if (ret < 0)
		goto err_power;
	ret = bcmfm_fm_set_pins(fm, bcmfm_default_pins);
	if (ret < 0)
		goto err_power;

	fm->powered = true;
	fm->muted = false;
	return 0;

err_power:
	if (fw)
		release_firmware(fw);
	bcm43xx_fm_power_off();
err_release:
	s3c24xx_serial_fm_release(fm->port);
	fm->port = NULL;
	return ret;
}

static void bcmfm_power_down_locked(struct bcmfm *fm)
{
	if (!fm->powered)
		return;

	bcmfm_fm_set_mute(fm, 1);
	bcmfm_fm_disable(fm);
	s3c24xx_serial_fm_release(fm->port);
	fm->port = NULL;
	bcm43xx_fm_power_off();
	fm->powered = false;
	fm->muted = false;
	fm->rds = false;
}

static int bcmfm_freq_valid(int band, unsigned int khz)
{
	if (band == BCMFM_BAND_EAST)
		return khz >= 76000 && khz <= 108000;
	return khz >= 87500 && khz <= 108000;
}

static int bcmfm_set_freq_locked(struct bcmfm *fm, unsigned int khz)
{
	int ret;

	if (!fm->powered)
		return -ENODEV;
	if (!bcmfm_freq_valid(fm->band, khz))
		return -EINVAL;

	ret = bcmfm_fm_tune(fm, khz);
	if (ret < 0)
		return ret;
	fm->freq_khz = khz;
	return 0;
}

static int bcmfm_seek_locked(struct bcmfm *fm, struct bcmfm_seek *seek)
{
	unsigned int start;
	unsigned int found = 0;
	int ret;

	if (!fm->powered)
		return -ENODEV;

	start = seek->freq_khz ? seek->freq_khz : fm->freq_khz;
	if (!bcmfm_freq_valid(fm->band, start))
		return -EINVAL;

	ret = bcmfm_fm_seek(fm, start, seek->up != 0, &found);
	if (ret < 0)
		return ret;
	if (!bcmfm_freq_valid(fm->band, found))
		return -EIO;

	seek->freq_khz = found;
	fm->freq_khz = found;
	return 0;
}

static int bcmfm_open(struct inode *inode, struct file *file)
{
	struct bcmfm *fm = bcmfm;

	if (!fm)
		return -ENODEV;

	mutex_lock(&fm->lock);
	fm->open_count++;
	mutex_unlock(&fm->lock);

	return nonseekable_open(inode, file);
}

static int bcmfm_release(struct inode *inode, struct file *file)
{
	struct bcmfm *fm = bcmfm;

	if (!fm)
		return 0;

	mutex_lock(&fm->lock);
	if (--fm->open_count == 0)
		bcmfm_power_down_locked(fm);
	mutex_unlock(&fm->lock);

	return 0;
}

static long bcmfm_ioctl(struct file *file, unsigned int cmd,
			unsigned long arg)
{
	struct bcmfm *fm = bcmfm;
	void __user *argp = (void __user *)arg;
	int ret = 0;

	if (!fm)
		return -ENODEV;
	if (_IOC_TYPE(cmd) != BCMFM_IOC_MAGIC ||
	    _IOC_NR(cmd) > BCMFM_IOC_MAXNR)
		return -ENOTTY;

	mutex_lock(&fm->lock);

	switch (cmd) {
	case BCMFM_IOC_POWER_UP:
		ret = bcmfm_power_up_locked(fm);
		break;
	case BCMFM_IOC_POWER_DOWN:
		bcmfm_power_down_locked(fm);
		break;
	case BCMFM_IOC_SET_BAND: {
		int band;

		if (copy_from_user(&band, argp, sizeof(band))) {
			ret = -EFAULT;
			break;
		}
		if (band != BCMFM_BAND_WEST && band != BCMFM_BAND_EAST) {
			ret = -EINVAL;
			break;
		}
		if (fm->powered) {
			ret = bcmfm_fm_set_band(fm, band);
			if (ret < 0)
				break;
		}
		fm->band = band;
		break;
	}
	case BCMFM_IOC_SET_FREQ: {
		u32 khz;

		if (copy_from_user(&khz, argp, sizeof(khz))) {
			ret = -EFAULT;
			break;
		}
		ret = bcmfm_set_freq_locked(fm, khz);
		break;
	}
	case BCMFM_IOC_GET_FREQ: {
		u32 khz = fm->freq_khz;

		if (copy_to_user(argp, &khz, sizeof(khz)))
			ret = -EFAULT;
		break;
	}
	case BCMFM_IOC_SEEK: {
		struct bcmfm_seek seek;

		if (copy_from_user(&seek, argp, sizeof(seek))) {
			ret = -EFAULT;
			break;
		}
		ret = bcmfm_seek_locked(fm, &seek);
		if (ret < 0)
			break;
		if (copy_to_user(argp, &seek, sizeof(seek)))
			ret = -EFAULT;
		break;
	}
	case BCMFM_IOC_GET_RSSI: {
		int rssi = 0;

		if (!fm->powered) {
			ret = -ENODEV;
			break;
		}
		ret = bcmfm_fm_get_rssi(fm, &rssi);
		if (ret < 0)
			break;
		if (copy_to_user(argp, &rssi, sizeof(rssi)))
			ret = -EFAULT;
		break;
	}
	case BCMFM_IOC_GET_SNR: {
		int snr = 0;

		if (!fm->powered) {
			ret = -ENODEV;
			break;
		}
		ret = bcmfm_fm_get_snr(fm, &snr);
		if (ret < 0)
			break;
		if (copy_to_user(argp, &snr, sizeof(snr)))
			ret = -EFAULT;
		break;
	}
	case BCMFM_IOC_SET_MUTE: {
		int mute;

		if (copy_from_user(&mute, argp, sizeof(mute))) {
			ret = -EFAULT;
			break;
		}
		if (fm->powered) {
			ret = bcmfm_fm_set_mute(fm, mute != 0);
			if (ret < 0)
				break;
		}
		fm->muted = mute != 0;
		break;
	}
	case BCMFM_IOC_SET_VOLUME: {
		u8 vol;

		if (copy_from_user(&vol, argp, sizeof(vol))) {
			ret = -EFAULT;
			break;
		}
		if (fm->powered)
			ret = bcmfm_fm_set_volume(fm, vol);
		break;
	}
	case BCMFM_IOC_RDS_ENABLE: {
		int on;

		if (copy_from_user(&on, argp, sizeof(on))) {
			ret = -EFAULT;
			break;
		}
		if (fm->powered) {
			ret = bcmfm_fm_enable_rds(fm, on != 0);
			if (ret < 0)
				break;
		}
		fm->rds = on != 0;
		break;
	}
	case BCMFM_IOC_RDS_READ: {
		struct bcmfm_rds_data rds;

		memset(&rds, 0, sizeof(rds));
		if (fm->powered && fm->rds) {
			int n = bcmfm_fm_read_rds(fm, rds.data,
						  sizeof(rds.data));

			if (n > 0)
				rds.status = 1;
		}
		if (copy_to_user(argp, &rds, sizeof(rds)))
			ret = -EFAULT;
		break;
	}
	case BCMFM_IOC_GET_CHIP_NAME: {
		struct bcmfm_chip_name name;

		memset(&name, 0, sizeof(name));
		strncpy(name.name, fm->chip_name, sizeof(name.name) - 1);
		if (copy_to_user(argp, &name, sizeof(name)))
			ret = -EFAULT;
		break;
	}
	default:
		ret = -ENOTTY;
		break;
	}

	mutex_unlock(&fm->lock);
	return ret;
}

static const struct file_operations bcmfm_fops = {
	.owner = THIS_MODULE,
	.open = bcmfm_open,
	.release = bcmfm_release,
	.unlocked_ioctl = bcmfm_ioctl,
	.compat_ioctl = bcmfm_ioctl,
};

static int bcm43xx_fm_probe(struct platform_device *pdev)
{
	struct bcmfm *fm;
	const char *firmware;
	u32 line = 0;
	int ret;

	fm = devm_kzalloc(&pdev->dev, sizeof(*fm), GFP_KERNEL);
	if (!fm)
		return -ENOMEM;

	fm->dev = &pdev->dev;
	mutex_init(&fm->lock);
	fm->band = BCMFM_BAND_WEST;
	fm->freq_khz = BCMFM_DEFAULT_FREQ_KHZ;

	if (of_property_read_u32(pdev->dev.of_node, "samsung,uart-line", &line))
		line = 0;
	fm->uart_line = line;

	if (of_property_read_string(pdev->dev.of_node, "firmware-name",
				    &firmware))
		firmware = "bcm4345C5_V0069.0172.hcd";
	fm->firmware_name = firmware;

	fm->misc.minor = MISC_DYNAMIC_MINOR;
	fm->misc.name = "radio0";
	fm->misc.fops = &bcmfm_fops;
	fm->misc.mode = 0660;

	bcmfm = fm;
	platform_set_drvdata(pdev, fm);

	ret = misc_register(&fm->misc);
	if (ret < 0) {
		dev_err(&pdev->dev, "cannot register FM radio device: %d\n",
			ret);
		bcmfm = NULL;
		return ret;
	}

	dev_info(&pdev->dev, "Broadcom FM radio on UART%u\n", line);
	return 0;
}

static int bcm43xx_fm_remove(struct platform_device *pdev)
{
	struct bcmfm *fm = platform_get_drvdata(pdev);

	if (!fm)
		return 0;

	mutex_lock(&fm->lock);
	bcmfm_power_down_locked(fm);
	mutex_unlock(&fm->lock);

	misc_deregister(&fm->misc);
	bcmfm = NULL;
	return 0;
}

static const struct of_device_id bcm43xx_fm_match[] = {
	{ .compatible = "samsung,bcm43xx-fm" },
	{ },
};
MODULE_DEVICE_TABLE(of, bcm43xx_fm_match);

static struct platform_driver bcm43xx_fm_driver = {
	.probe = bcm43xx_fm_probe,
	.remove = bcm43xx_fm_remove,
	.driver = {
		.name = "bcm43xx-fm",
		.owner = THIS_MODULE,
		.of_match_table = bcm43xx_fm_match,
	},
};
module_platform_driver(bcm43xx_fm_driver);

MODULE_DESCRIPTION("Broadcom BCM43xx combo-chip FM radio driver");
MODULE_LICENSE("GPL");
