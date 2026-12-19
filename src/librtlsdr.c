/*
 * rtl-sdr, turns your Realtek RTL2832 based DVB dongle into a SDR receiver
 * Copyright (C) 2012-2014 by Steve Markgraf <steve@steve-m.de>
 * Copyright (C) 2012 by Dimitri Stolnikov <horiz0n@gmx.net>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include <errno.h>
#include <signal.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

#ifndef _WIN32
#include <unistd.h>
#define min(a, b) (((a) < (b)) ? (a) : (b))
#endif

#include <libusb.h>

/*
 * All libusb callback functions should be marked with the LIBUSB_CALL macro
 * to ensure that they are compiled with the same calling convention as libusb.
 *
 * If the macro isn't available in older libusb versions, we simply define it.
 */
#ifndef LIBUSB_CALL
#define LIBUSB_CALL
#endif

/* two raised to the power of n */
#define TWO_POW(n)		((double)(1ULL<<(n)))

#include "rtl-sdr.h"
#include "tuner_e4k.h"
#include "tuner_fc0012.h"
#include "tuner_fc0013.h"
#include "tuner_fc2580.h"
#include "tuner_max2112.h"
#include "tuner_r82xx.h"
#include "rtlsdr_version.h"

#ifdef __HAIKU__
#define RTLSDR_NEG_ERR(e) (e)
#else
#define RTLSDR_NEG_ERR(e) (-(e))
#endif

#ifdef _WIN32
#include <windows.h>
#include "rtl_wine_usbfs.h"
#else
#include <pthread.h>
#endif

typedef struct rtlsdr_tuner_iface {
	/* tuner interface */
	int (*init)(void *);
	int (*exit)(void *);
	int (*set_freq)(void *, uint32_t freq /* Hz */, uint32_t *lo_freq_out);
	int (*set_bw)(void *, int bw /* Hz */);
	int (*set_gain)(void *, int gain /* tenth dB */);
	int (*set_if_gain)(void *, int stage, int gain /* tenth dB */);
	int (*set_gain_mode)(void *, int manual);
} rtlsdr_tuner_iface_t;

enum rtlsdr_async_status {
	RTLSDR_INACTIVE = 0,
	RTLSDR_CANCELING,
	RTLSDR_RUNNING
};

#define FIR_LEN 16

/*
 * FIR coefficients.
 *
 * The filter is running at XTal frequency. It is symmetric filter with 32
 * coefficients. Only first 16 coefficients are specified, the other 16
 * use the same values but in reversed order. The first coefficient in
 * the array is the outer one, the last, the last is the inner one.
 * First 8 coefficients are 8 bit signed integers, the next 8 coefficients
 * are 12 bit signed integers. All coefficients have the same weight.
 *
 * Default FIR coefficients used for DAB/FM by the Windows driver,
 * the DVB driver uses different ones
 */
static const int fir_default[FIR_LEN] = {
	-54, -36, -41, -40, -32, -14, 14, 53,	/* 8 bit signed */
	101, 156, 215, 273, 327, 372, 404, 421	/* 12 bit signed */
};

struct rtlsdr_dev {
	libusb_context *ctx;
	struct libusb_device_handle *devh;
	uint32_t xfer_buf_num;
	uint32_t xfer_buf_len;
	struct libusb_transfer **xfer;
	unsigned char **xfer_buf;
	rtlsdr_read_async_cb_t cb;
	void *cb_ctx;
	enum rtlsdr_async_status async_status;
	int async_cancel;
	int use_zerocopy;
	/* rtl demod context */
	uint32_t rate; /* Hz */
	uint32_t rtl_xtal; /* Hz */
	int fir[FIR_LEN];
	int direct_sampling;
	/* tuner context */
	enum rtlsdr_tuner tuner_type;
	rtlsdr_tuner_iface_t *tuner;
	uint32_t tun_xtal; /* Hz */
	uint32_t freq; /* Hz */
	uint32_t bw;
	uint32_t offs_freq; /* Hz */
	uint32_t effective_freq; /* Hz */
	int corr; /* ppm */
	int gain; /* tenth dB */
	int gain_mode; /* 0 = auto, 1 = manual */
	struct e4k_state e4k_s;
	struct r82xx_config r82xx_c;
	struct r82xx_priv r82xx_p;
	int biast_gpio_pin_no;
	uint32_t gpio_state_known; /* bitmask over pins 0 .. 7 */
	uint32_t gpio_state; /* bitmask over pins 0 .. 7: = 0 == write, 1 == read */
	/* status */
	int dev_lost;
	int driver_active;
	unsigned int xfer_errors;
	int rc_active;
	int tuner_initialized;
	int spectrum_inversion;
	int i2c_repeater_active;
	char manufact[256];
	char product[256];
#ifdef _WIN32
	int use_wine_usbfs;
	int wine_fd;
	char serial[256];
	CRITICAL_SECTION ctrl_lock;
#else
	pthread_mutex_t ctrl_lock;
	pthread_cond_t ctrl_lock_cond;
	pthread_t ctrl_lock_owner;
	int ctrl_lock_depth;
#endif
#ifdef __HAIKU__
	int xfer_inflight;
#endif
	int ctrl_lock_init;
};

static void rtlsdr_ctrl_lock_init(rtlsdr_dev_t *dev)
{
	if (!dev || dev->ctrl_lock_init)
		return;
#ifdef _WIN32
	InitializeCriticalSection(&dev->ctrl_lock);
	dev->ctrl_lock_init = 1;
#else
	if (pthread_mutex_init(&dev->ctrl_lock, NULL) == 0) {
		if (pthread_cond_init(&dev->ctrl_lock_cond, NULL) == 0)
			dev->ctrl_lock_init = 1;
		else
			pthread_mutex_destroy(&dev->ctrl_lock);
	}
#endif
}

static void rtlsdr_ctrl_lock_destroy(rtlsdr_dev_t *dev)
{
	if (!dev || !dev->ctrl_lock_init)
		return;
#ifdef _WIN32
	DeleteCriticalSection(&dev->ctrl_lock);
#else
	pthread_cond_destroy(&dev->ctrl_lock_cond);
	pthread_mutex_destroy(&dev->ctrl_lock);
#endif
	dev->ctrl_lock_init = 0;
}

static void rtlsdr_ctrl_lock(rtlsdr_dev_t *dev)
{
#ifndef _WIN32
	pthread_t self;
#endif
	if (!dev || !dev->ctrl_lock_init)
		return;
#ifdef _WIN32
	EnterCriticalSection(&dev->ctrl_lock);
#else
	self = pthread_self();
	pthread_mutex_lock(&dev->ctrl_lock);
	while (dev->ctrl_lock_depth > 0 && !pthread_equal(dev->ctrl_lock_owner, self))
		pthread_cond_wait(&dev->ctrl_lock_cond, &dev->ctrl_lock);
	dev->ctrl_lock_owner = self;
	dev->ctrl_lock_depth++;
	pthread_mutex_unlock(&dev->ctrl_lock);
#endif
}

static void rtlsdr_ctrl_unlock(rtlsdr_dev_t *dev)
{
	if (!dev || !dev->ctrl_lock_init)
		return;
#ifdef _WIN32
	LeaveCriticalSection(&dev->ctrl_lock);
#else
	pthread_mutex_lock(&dev->ctrl_lock);
	if (--dev->ctrl_lock_depth == 0)
		pthread_cond_signal(&dev->ctrl_lock_cond);
	pthread_mutex_unlock(&dev->ctrl_lock);
#endif
}

static int rtlsdr_set_if_freq(rtlsdr_dev_t *dev, uint32_t freq, uint32_t *freq_out);

/* generic tuner interface functions, shall be moved to the tuner implementations */
/* which has been done for the MAX2112 */
int e4000_init(void *dev) {
	rtlsdr_dev_t* devt = (rtlsdr_dev_t*)dev;
	devt->e4k_s.i2c_addr = E4K_I2C_ADDR;
	rtlsdr_get_xtal_freq(devt, NULL, &devt->e4k_s.vco.fosc);
	devt->e4k_s.rtl_dev = dev;
	return e4k_init(&devt->e4k_s);
}

int e4000_exit(void *dev) {
	rtlsdr_dev_t* devt = (rtlsdr_dev_t*)dev;
	return e4k_standby(&devt->e4k_s, 1);
}

int e4000_set_freq(void *dev, uint32_t freq, uint32_t *lo_freq_out) {
	rtlsdr_dev_t* devt = (rtlsdr_dev_t*)dev;
	return e4k_tune_freq(&devt->e4k_s, freq, lo_freq_out);
}

int e4000_set_bw(void *dev, int bw) {
	int r = 0;
	rtlsdr_dev_t* devt = (rtlsdr_dev_t*)dev;

	r |= e4k_if_filter_bw_set(&devt->e4k_s, E4K_IF_FILTER_MIX, bw);
	r |= e4k_if_filter_bw_set(&devt->e4k_s, E4K_IF_FILTER_RC, bw);
	r |= e4k_if_filter_bw_set(&devt->e4k_s, E4K_IF_FILTER_CHAN, bw);

	return r;
}

int e4000_set_gain(void *dev, int gain) {
	rtlsdr_dev_t* devt = (rtlsdr_dev_t*)dev;
	int mixgain = (gain > 340) ? 12 : 4;
#if 0
	int enhgain = (gain - 420);
#endif
	if(e4k_set_lna_gain(&devt->e4k_s, min(300, gain - mixgain * 10)) == RTLSDR_NEG_ERR(EINVAL))
		return -1;
	if(e4k_mixer_gain_set(&devt->e4k_s, mixgain) == RTLSDR_NEG_ERR(EINVAL))
		return -1;
#if 0 /* enhanced mixer gain seems to have no effect */
	if(enhgain >= 0)
		if(e4k_set_enh_gain(&devt->e4k_s, enhgain) == RTLSDR_NEG_ERR(EINVAL))
			return -1;
#endif
	return 0;
}

int e4000_set_if_gain(void *dev, int stage, int gain) {
	rtlsdr_dev_t* devt = (rtlsdr_dev_t*)dev;
	return e4k_if_gain_set(&devt->e4k_s, (uint8_t)stage, (int8_t)(gain / 10));
}

int e4000_set_gain_mode(void *dev, int manual) {
	rtlsdr_dev_t* devt = (rtlsdr_dev_t*)dev;
	return e4k_enable_manual_gain(&devt->e4k_s, manual);
}

int _fc0012_init(void *dev) { return fc0012_init(dev); }
int fc0012_exit(void *dev) { return 0; }
int fc0012_set_freq(void *dev, uint32_t freq, uint32_t *lo_freq_out) {
	/* select V-band/U-band filter */
	if (lo_freq_out) *lo_freq_out = freq;
	rtlsdr_set_gpio_bit(dev, 6, (freq > 300000000) ? 1 : 0);
	return fc0012_set_params(dev, freq, 6000000);
}

int fc0012_set_bw(void *dev, int bw) { return 0; }
int _fc0012_set_gain(void *dev, int gain) { return fc0012_set_gain(dev, gain); }
int fc0012_set_gain_mode(void *dev, int manual) { return 0; }

int _fc0013_init(void *dev) { return fc0013_init(dev); }
int fc0013_exit(void *dev) { return 0; }
int fc0013_set_freq(void *dev, uint32_t freq, uint32_t *lo_freq_out) {
	if (lo_freq_out) *lo_freq_out = freq;
	return fc0013_set_params(dev, freq, 6000000);
}

int fc0013_set_bw(void *dev, int bw) { return 0; }
int _fc0013_set_gain(void *dev, int gain) { return fc0013_set_lna_gain(dev, gain); }

int fc2580_init(void *dev) { return fc2580_Initialize(dev); }
int fc2580_exit(void *dev) { return 0; }
int _fc2580_set_freq(void *dev, uint32_t freq, uint32_t *lo_freq_out) {
	if (lo_freq_out) *lo_freq_out = freq;
	return fc2580_SetRfFreqHz(dev, freq);
}

int fc2580_set_bw(void *dev, int bw) { return fc2580_SetBandwidthMode(dev, 1); }
int fc2580_set_gain(void *dev, int gain) { return 0; }
int fc2580_set_gain_mode(void *dev, int manual) { return 0; }

int r820t_init(void *dev) {
	rtlsdr_dev_t* devt = (rtlsdr_dev_t*)dev;
	devt->r82xx_p.rtl_dev = dev;

	if (devt->tuner_type == RTLSDR_TUNER_R828D) {
		devt->r82xx_c.i2c_addr = R828D_I2C_ADDR;
		devt->r82xx_c.rafael_chip = CHIP_R828D;
	} else {
		devt->r82xx_c.i2c_addr = R820T_I2C_ADDR;
		devt->r82xx_c.rafael_chip = CHIP_R820T;
	}

	rtlsdr_get_xtal_freq(devt, NULL, &devt->r82xx_c.xtal);

	devt->r82xx_c.max_i2c_msg_len = 8;
	devt->r82xx_c.use_predetect = 0;
	devt->r82xx_p.cfg = &devt->r82xx_c;

	return r82xx_init(&devt->r82xx_p);
}

int r820t_exit(void *dev) {
	rtlsdr_dev_t* devt = (rtlsdr_dev_t*)dev;
	return r82xx_standby(&devt->r82xx_p);
}

int r820t_set_freq(void *dev, uint32_t freq, uint32_t *lo_freq_out) {
	rtlsdr_dev_t* devt = (rtlsdr_dev_t*)dev;
	return r82xx_set_freq(&devt->r82xx_p, freq, lo_freq_out);
}

int r820t_set_bw(void *dev, int bw) {
	int r;
	rtlsdr_dev_t* devt = (rtlsdr_dev_t*)dev;
	if (!devt)
		return -1;
	rtlsdr_set_i2c_repeater(devt, 1);
	r = r82xx_set_bw(&devt->r82xx_p, bw > 0 ? (uint32_t)bw : devt->rate);
	rtlsdr_set_i2c_repeater(devt, 0);
	return r;
}

int r820t_set_gain(void *dev, int gain) {
	rtlsdr_dev_t* devt = (rtlsdr_dev_t*)dev;
	return r82xx_set_gain(&devt->r82xx_p, 1, gain);
}
int r820t_set_gain_mode(void *dev, int manual) {
	rtlsdr_dev_t* devt = (rtlsdr_dev_t*)dev;
	return r82xx_set_gain(&devt->r82xx_p, manual, 0);
}

/* definition order must match enum rtlsdr_tuner */
static rtlsdr_tuner_iface_t tuners[] = {
	{
		NULL, NULL, NULL, NULL, NULL, NULL, NULL /* dummy for unknown tuners */
	},
	{
		e4000_init, e4000_exit,
		e4000_set_freq, e4000_set_bw, e4000_set_gain, e4000_set_if_gain,
		e4000_set_gain_mode
	},
	{
		_fc0012_init, fc0012_exit,
		fc0012_set_freq, fc0012_set_bw, _fc0012_set_gain, NULL,
		fc0012_set_gain_mode
	},
	{
		_fc0013_init, fc0013_exit,
		fc0013_set_freq, fc0013_set_bw, _fc0013_set_gain, NULL,
		fc0013_set_gain_mode
	},
	{
		fc2580_init, fc2580_exit,
		_fc2580_set_freq, fc2580_set_bw, fc2580_set_gain, NULL,
		fc2580_set_gain_mode
	},
	{
		max2112_init, max2112_exit,
		max2112_set_freq, max2112_set_bw, max2112_set_gain, max2112_set_if_gain,
		max2112_set_gain_mode
	},
	{
		r820t_init, r820t_exit,
		r820t_set_freq, r820t_set_bw, r820t_set_gain, NULL,
		r820t_set_gain_mode
	},
	{
		r820t_init, r820t_exit,
		r820t_set_freq, r820t_set_bw, r820t_set_gain, NULL,
		r820t_set_gain_mode
	},
};

typedef struct rtlsdr_dongle {
	uint16_t vid;
	uint16_t pid;
	const char *name;
} rtlsdr_dongle_t;

/*
 * Please add your device here and send a patch to osmocom-sdr@lists.osmocom.org
 */
static rtlsdr_dongle_t known_devices[] = {
	{ 0x0bda, 0x2832, "Generic RTL2832U" },
	{ 0x0bda, 0x2838, "Generic RTL2832U OEM" },
	{ 0x0413, 0x6680, "DigitalNow Quad DVB-T PCI-E card" },
	{ 0x0413, 0x6f0f, "Leadtek WinFast DTV Dongle mini D" },
	{ 0x0458, 0x707f, "Genius TVGo DVB-T03 USB dongle (Ver. B)" },
	{ 0x0ccd, 0x00a9, "Terratec Cinergy T Stick Black (rev 1)" },
	{ 0x0ccd, 0x00b3, "Terratec NOXON DAB/DAB+ USB dongle (rev 1)" },
	{ 0x0ccd, 0x00b4, "Terratec Deutschlandradio DAB Stick" },
	{ 0x0ccd, 0x00b5, "Terratec NOXON DAB Stick - Radio Energy" },
	{ 0x0ccd, 0x00b7, "Terratec Media Broadcast DAB Stick" },
	{ 0x0ccd, 0x00b8, "Terratec BR DAB Stick" },
	{ 0x0ccd, 0x00b9, "Terratec WDR DAB Stick" },
	{ 0x0ccd, 0x00c0, "Terratec MuellerVerlag DAB Stick" },
	{ 0x0ccd, 0x00c6, "Terratec Fraunhofer DAB Stick" },
	{ 0x0ccd, 0x00d3, "Terratec Cinergy T Stick RC (Rev.3)" },
	{ 0x0ccd, 0x00d7, "Terratec T Stick PLUS" },
	{ 0x0ccd, 0x00e0, "Terratec NOXON DAB/DAB+ USB dongle (rev 2)" },
	{ 0x1209, 0x2832, "SDR RTL2832U" },
	{ 0x1209, 0x2838, "SDR RTL2832U" },
	{ 0x1554, 0x5020, "PixelView PV-DT235U(RN)" },
	{ 0x15f4, 0x0131, "Astrometa DVB-T/DVB-T2" },
	{ 0x15f4, 0x0133, "HanfTek DAB+FM+DVB-T" },
	{ 0x185b, 0x0620, "Compro Videomate U620F"},
	{ 0x185b, 0x0650, "Compro Videomate U650F"},
	{ 0x185b, 0x0680, "Compro Videomate U680F"},
	{ 0x1b80, 0xd393, "GIGABYTE GT-U7300" },
	{ 0x1b80, 0xd394, "DIKOM USB-DVBT HD" },
	{ 0x1b80, 0xd395, "Peak 102569AGPK" },
	{ 0x1b80, 0xd397, "KWorld KW-UB450-T USB DVB-T Pico TV" },
	{ 0x1b80, 0xd398, "Zaapa ZT-MINDVBZP" },
	{ 0x1b80, 0xd39d, "SVEON STV20 DVB-T USB & FM" },
	{ 0x1b80, 0xd3a4, "Twintech UT-40" },
	{ 0x1b80, 0xd3a8, "ASUS U3100MINI_PLUS_V2" },
	{ 0x1b80, 0xd3af, "SVEON STV27 DVB-T USB & FM" },
	{ 0x1b80, 0xd3b0, "SVEON STV21 DVB-T USB & FM" },
	{ 0x1d19, 0x1101, "Dexatek DK DVB-T Dongle (Logilink VG0002A)" },
	{ 0x1d19, 0x1102, "Dexatek DK DVB-T Dongle (MSI DigiVox mini II V3.0)" },
	{ 0x1d19, 0x1103, "Dexatek Technology Ltd. DK 5217 DVB-T Dongle" },
	{ 0x1d19, 0x1104, "MSI DigiVox Micro HD" },
	{ 0x1f4d, 0xa803, "Sweex DVB-T USB" },
	{ 0x1f4d, 0xb803, "GTek T803" },
	{ 0x1f4d, 0xc803, "Lifeview LV5TDeluxe" },
	{ 0x1f4d, 0xd286, "MyGica TD312" },
	{ 0x1f4d, 0xd803, "PROlectrix DV107669" },
};

static rtlsdr_dongle_t bad_devices[] = {
	{ 0x0000, 0x0000, "Corrupted RTL2832U (Zero ID 0000)" },
	{ 0xffff, 0xffff, "Blank/Erased RTL2832U (FFFF)" },
	{ 0x0bda, 0x2831, "Misconfigured Realtek (PID 2831)" }
};

static int bad_devices_enabled = 0;
static rtlsdr_dongle_t custom_bad_device = { 0, 0, "Custom Bad ID RTL2832U" };

int rtlsdr_allow_bad_devices(int enable, uint16_t custom_vid, uint16_t custom_pid)
{
	bad_devices_enabled = enable ? 1 : 0;
	custom_bad_device.vid = custom_vid;
	custom_bad_device.pid = custom_pid;
	return 0;
}

#ifdef __HAIKU__
/* Haiku libusb shares one FIFO queue for bulk and control transfers */
#define DEFAULT_BUF_NUMBER	4
#else
#define DEFAULT_BUF_NUMBER	15
#endif
#define DEFAULT_BUF_LENGTH	(16 * 32 * 512)

#define DEF_RTL_XTAL_FREQ	28800000
#define MIN_RTL_XTAL_FREQ	(DEF_RTL_XTAL_FREQ - 1000)
#define MAX_RTL_XTAL_FREQ	(DEF_RTL_XTAL_FREQ + 1000)

#define CTRL_IN		(LIBUSB_REQUEST_TYPE_VENDOR | LIBUSB_ENDPOINT_IN)
#define CTRL_OUT	(LIBUSB_REQUEST_TYPE_VENDOR | LIBUSB_ENDPOINT_OUT)
#ifdef __HAIKU__
/* Crutch for avoid control timeouts triggering libusb_cancel_transfer() crash */
#define CTRL_TIMEOUT	3000
#else
#define CTRL_TIMEOUT	300
#endif
#define BULK_TIMEOUT	0

#define EEPROM_ADDR	0xa0

enum usb_reg {
	USB_SYSCTL		= 0x2000,
	USB_CTRL		= 0x2010,
	USB_STAT		= 0x2014,
	USB_EPA_CFG		= 0x2144,
	USB_EPA_CTL		= 0x2148,
	USB_EPA_MAXPKT		= 0x2158,
	USB_EPA_MAXPKT_2	= 0x215a,
	USB_EPA_FIFO_CFG	= 0x2160,
};

enum sys_reg {
	DEMOD_CTL		= 0x3000,
	GPO			= 0x3001,
	GPI			= 0x3002,
	GPOE			= 0x3003,
	GPD			= 0x3004,
	SYSINTE			= 0x3005,
	SYSINTS			= 0x3006,
	GP_CFG0			= 0x3007,
	GP_CFG1			= 0x3008,
	SYSINTE_1		= 0x3009,
	SYSINTS_1		= 0x300a,
	DEMOD_CTL_1		= 0x300b,
	IR_SUSPEND		= 0x300c,
	
	/* IrDA registers */
	SYS_IRRC_PSR		= 0x3020, /* IR protocol selection */
	SYS_IRRC_PER		= 0x3024, /* IR protocol extension */
	SYS_IRRC_SF		= 0x3028, /* IR sampling frequency */
	SYS_IRRC_DPIR		= 0x302C, /* IR data package interval */
	SYS_IRRC_CR		= 0x3030, /* IR control */
	SYS_IRRC_RP		= 0x3034, /* IR read port */
	SYS_IRRC_SR		= 0x3038, /* IR status */
	/* I2C master registers */
	SYS_I2CCR		= 0x3040, /* I2C clock */
	SYS_I2CMCR		= 0x3044, /* I2C master control */
	SYS_I2CMSTR		= 0x3048, /* I2C master SCL timing */
	SYS_I2CMSR		= 0x304C, /* I2C master status */
	SYS_I2CMFR		= 0x3050, /* I2C master FIFO */

	/*
	 * IR registers
	 */
	IR_RX_BUF		= 0xFC00,
	IR_RX_IE		= 0xFD00,
	IR_RX_IF		= 0xFD01,
	IR_RX_CTRL		= 0xFD02,
	IR_RX_CFG		= 0xFD03,
	IR_MAX_DURATION0	= 0xFD04,
	IR_MAX_DURATION1	= 0xFD05,
	IR_IDLE_LEN0		= 0xFD06,
	IR_IDLE_LEN1		= 0xFD07,
	IR_GLITCH_LEN		= 0xFD08,
	IR_RX_BUF_CTRL		= 0xFD09,
	IR_RX_BUF_DATA		= 0xFD0A,
	IR_RX_BC		= 0xFD0B,
	IR_RX_CLK		= 0xFD0C,
	IR_RX_C_COUNT_L		= 0xFD0D,
	IR_RX_C_COUNT_H		= 0xFD0E,
	IR_SUSPEND_CTRL		= 0xFD10,
	IR_ERR_TOL_CTRL		= 0xFD11,
	IR_UNIT_LEN		= 0xFD12,
	IR_ERR_TOL_LEN		= 0xFD13,
	IR_MAX_H_TOL_LEN	= 0xFD14,
	IR_MAX_L_TOL_LEN	= 0xFD15,
	IR_MASK_CTRL		= 0xFD16,
	IR_MASK_DATA		= 0xFD17,
	IR_RES_MASK_ADDR	= 0xFD18,
	IR_RES_MASK_T_LEN	= 0xFD19,
};

enum blocks {
	DEMODB			= 0,
	USBB			= 1,
	SYSB			= 2,
	TUNB			= 3,
	ROMB			= 4,
	IRB			= 5,
	IICB			= 6,
};

static int rtlsdr_ctrl_transfer(rtlsdr_dev_t *dev, uint8_t bmRequestType, uint8_t bRequest,
                               uint16_t wValue, uint16_t wIndex,
                               unsigned char *data, uint16_t wLength, unsigned int timeout)
{
#ifdef _WIN32
	if (dev && dev->use_wine_usbfs)
		return wine_usbfs_control_transfer(dev->wine_fd, bmRequestType, bRequest,
		                                  wValue, wIndex, data, wLength, timeout);
#endif
	if (!dev || !dev->devh)
		return -1;

	return libusb_control_transfer(dev->devh, bmRequestType, bRequest,
	                              wValue, wIndex, data, wLength, timeout);
}

int rtlsdr_read_array(rtlsdr_dev_t *dev, uint8_t block, uint16_t addr, uint8_t *array, uint8_t len)
{
	int r;
	uint16_t index;

	if (!dev)
		return -1;

	index = (block << 8);
	if (block == IRB) index = (SYSB << 8) | 0x01;

	r = rtlsdr_ctrl_transfer(dev, CTRL_IN, 0, addr, index, array, len, CTRL_TIMEOUT);
#if 0
	if (r < 0)
		fprintf(stderr, "%s failed with %d\n", __FUNCTION__, r);
#endif
	return r;
}

int rtlsdr_write_array(rtlsdr_dev_t *dev, uint8_t block, uint16_t addr, uint8_t *array, uint8_t len)
{
	int r;
	uint16_t index;

	if (!dev)
		return -1;

	index = (block << 8) | 0x10;
	if (block == IRB) index = (SYSB << 8) | 0x11;

	r = rtlsdr_ctrl_transfer(dev, CTRL_OUT, 0, addr, index, array, len, CTRL_TIMEOUT);
#if 0
	if (r < 0)
		fprintf(stderr, "%s failed with %d\n", __FUNCTION__, r);
#endif
	return r;
}

int rtlsdr_i2c_write_reg(rtlsdr_dev_t *dev, uint8_t i2c_addr, uint8_t reg, uint8_t val)
{
	uint16_t addr = i2c_addr;
	uint8_t data[2];

	data[0] = reg;
	data[1] = val;
	return rtlsdr_write_array(dev, IICB, addr, (uint8_t *)&data, 2);
}

uint8_t rtlsdr_i2c_read_reg(rtlsdr_dev_t *dev, uint8_t i2c_addr, uint8_t reg)
{
	uint16_t addr = i2c_addr;
	uint8_t data = 0;

	rtlsdr_write_array(dev, IICB, addr, &reg, 1);
	rtlsdr_read_array(dev, IICB, addr, &data, 1);

	return data;
}

int rtlsdr_i2c_write(rtlsdr_dev_t *dev, uint8_t i2c_addr, uint8_t *buffer, int len)
{
	uint16_t addr = i2c_addr;

	if (!dev)
		return -1;

	return rtlsdr_write_array(dev, IICB, addr, buffer, len);
}

int rtlsdr_i2c_read(rtlsdr_dev_t *dev, uint8_t i2c_addr, uint8_t *buffer, int len)
{
	uint16_t addr = i2c_addr;

	if (!dev)
		return -1;

	return rtlsdr_read_array(dev, IICB, addr, buffer, len);
}

uint16_t rtlsdr_read_reg(rtlsdr_dev_t *dev, uint8_t block, uint16_t addr, uint8_t len)
{
	int r;
	unsigned char data[2];
	uint16_t index;
	uint16_t reg;

	if (!dev)
		return 0;

	data[0] = 0;
	data[1] = 0;

	index = (block << 8);
	if (block == IRB) index = (SYSB << 8) | 0x01;

	r = rtlsdr_ctrl_transfer(dev, CTRL_IN, 0, addr, index, data, len, CTRL_TIMEOUT);

	if (r < 0)
		fprintf(stderr, "%s failed with %d\n", __FUNCTION__, r);

	if (len == 1)
		reg = data[0];
	else
		reg = (data[1] << 8) | data[0];

	return reg;
}

int rtlsdr_write_reg(rtlsdr_dev_t *dev, uint8_t block, uint16_t addr, uint16_t val, uint8_t len)
{
	int r;
	unsigned char data[2];
	uint16_t index;

	if (!dev)
		return -1;

	index = (block << 8) | 0x10;
	if (block == IRB) index = (SYSB << 8) | 0x11;

	if (len == 1)
		data[0] = val & 0xff;
	else
		data[0] = val >> 8;

	data[1] = val & 0xff;

	r = rtlsdr_ctrl_transfer(dev, CTRL_OUT, 0, addr, index, data, len, CTRL_TIMEOUT);

	if (r < 0)
		fprintf(stderr, "%s failed with %d\n", __FUNCTION__, r);

	return r;
}

uint16_t rtlsdr_demod_read_reg(rtlsdr_dev_t *dev, uint8_t page, uint16_t addr, uint8_t len)
{
	int r;
	unsigned char data[2];
	uint16_t index = page;
	uint16_t reg;

	if (!dev)
		return 0;

	data[0] = 0;
	data[1] = 0;

	addr = (addr << 8) | 0x20;

	r = rtlsdr_ctrl_transfer(dev, CTRL_IN, 0, addr, index, data, len, CTRL_TIMEOUT);

	if (r < 0)
		fprintf(stderr, "%s failed with %d\n", __FUNCTION__, r);

	if (len == 1)
		reg = data[0];
	else
		reg = (data[0] << 8) | data[1];

	return reg;
}

int rtlsdr_demod_write_array(rtlsdr_dev_t *dev, uint8_t page, uint16_t addr, const uint8_t *array, uint8_t len)
{
	int r;
	uint16_t index = 0x10 | page;

	if (!dev)
		return -1;

	addr = (addr << 8) | 0x20;

	r = rtlsdr_ctrl_transfer(dev, CTRL_OUT, 0, addr, index, (unsigned char *)array, len, CTRL_TIMEOUT);

	if (r < 0)
		fprintf(stderr, "%s failed with %d\n", __FUNCTION__, r);

	rtlsdr_demod_read_reg(dev, 0x0a, 0x01, 1);

	return (r == len) ? 0 : -1;
}

int rtlsdr_demod_write_reg(rtlsdr_dev_t *dev, uint8_t page, uint16_t addr, uint16_t val, uint8_t len)
{
	unsigned char data[2];

	if (len == 1)
		data[0] = val & 0xff;
	else
		data[0] = val >> 8;

	data[1] = val & 0xff;

	return rtlsdr_demod_write_array(dev, page, addr, data, len);
}

/*
	DEMOD_CTL		= 0x3000,
	GPO			= 0x3001,
	GPI			= 0x3002,
	GPOE			= 0x3003,
	GPD			= 0x3004,
	SYSINTE			= 0x3005,
	SYSINTS			= 0x3006,
	GP_CFG0			= 0x3007,
	GP_CFG1			= 0x3008,
	SYSINTE_1		= 0x3009,
	SYSINTS_1		= 0x300a,
	DEMOD_CTL_1		= 0x300b,
	IR_SUSPEND		= 0x300c,
*/

// TODO: fill these in


int rtlsdr_set_gpio_input(rtlsdr_dev_t *dev, uint8_t gpio)
{
	int r, retval;
	uint8_t mask;

	if (!dev)
		return -1;
	if (gpio > 7)
		return RTLSDR_NEG_ERR(EINVAL);

	mask = (uint8_t)(1 << gpio);

	/* state: bitmask over pins 0 .. 7: = 0 == write, 1 == read */
	if ( !(dev->gpio_state_known & mask) || !(dev->gpio_state & mask) )
	{
		r = rtlsdr_read_reg(dev, SYSB, GPD, 1);
		retval = rtlsdr_write_reg(dev, SYSB, GPD, r | mask, 1);
		if (retval < 0)
			return retval;
		r = rtlsdr_read_reg(dev, SYSB, GPOE, 1);
		retval = rtlsdr_write_reg(dev, SYSB, GPOE, r & ~mask, 1);
		if (retval < 0)
			return retval;

		dev->gpio_state_known |= mask;
		dev->gpio_state |= ( (uint32_t)mask );
	}

	return 0;
}

int rtlsdr_get_gpio_bit(rtlsdr_dev_t *dev, uint8_t gpio, int *val)
{
	uint16_t r;

	if (!dev || !val)
		return -1;
	if (gpio > 7)
		return RTLSDR_NEG_ERR(EINVAL);

	r = rtlsdr_read_reg(dev, SYSB, GPI, 1);
	*val = (r & (1 << gpio)) ? 1 : 0;
	return 0; /* no way to determine error with rtlsdr_read_reg() for now! */
}

int rtlsdr_set_gpio_bit(rtlsdr_dev_t *dev, uint8_t gpio, int val)
{
	uint16_t r;
	int retval;
	uint8_t mask;

	if (!dev)
		return -1;
	if (gpio > 7)
		return RTLSDR_NEG_ERR(EINVAL);

	mask = (uint8_t)(1 << gpio);
	r = rtlsdr_read_reg(dev, SYSB, GPO, 1);
	r = val ? (r | mask) : (r & ~mask);
	retval = rtlsdr_write_reg(dev, SYSB, GPO, r, 1);
	return (retval < 0) ? retval : 0;
}

int rtlsdr_set_gpio_output(rtlsdr_dev_t *dev, uint8_t gpio)
{
	int r, retval;
	uint8_t mask;

	if (!dev)
		return -1;
	if (gpio > 7)
		return RTLSDR_NEG_ERR(EINVAL);

	mask = (uint8_t)(1 << gpio);

	/* state: bitmask over pins 0 .. 7: = 0 == write, 1 == read */
	if ( !(dev->gpio_state_known & mask) || (dev->gpio_state & mask) )
	{
		r = rtlsdr_read_reg(dev, SYSB, GPD, 1);
		retval = rtlsdr_write_reg(dev, SYSB, GPD, r & ~mask, 1);
		if (retval < 0)
			return retval;
		r = rtlsdr_read_reg(dev, SYSB, GPOE, 1);
		retval = rtlsdr_write_reg(dev, SYSB, GPOE, r | mask, 1);
		if (retval < 0)
			return retval;

		dev->gpio_state_known |= mask;
		dev->gpio_state &= ~( (uint32_t)mask );
	}

	return 0;
}

int rtlsdr_set_gpio_status(rtlsdr_dev_t *dev, int *status)
{
	if (!dev || !status)
		return -1;

	*status = rtlsdr_read_reg(dev, SYSB, GPD, 1);
	return 0; /* no way to determine error with rtlsdr_read_reg() for now! */
}

int rtlsdr_get_gpio_byte(rtlsdr_dev_t *dev, int *val)
{
	if (!dev || !val)
		return -1;

	*val = rtlsdr_read_reg(dev, SYSB, GPI, 1);
	return 0; /* no way to determine error with rtlsdr_read_reg() for now! */
}

int rtlsdr_set_gpio_byte(rtlsdr_dev_t *dev, int val)
{
	int retval;

	if (!dev)
		return -1;

	retval = rtlsdr_write_reg(dev, SYSB, GPO, val, 1);
	return (retval < 0) ? retval : 0;
}

void rtlsdr_set_i2c_repeater(rtlsdr_dev_t *dev, int on)
{
	if (!dev)
		return;

	if (on != 2 && dev->i2c_repeater_active == (on ? 1 : 0))
		return;

	rtlsdr_demod_write_reg(dev, 1, 0x01, on ? 0x18 : 0x10, 1);
	dev->i2c_repeater_active = on ? 1 : 0;
}

int rtlsdr_set_fir(rtlsdr_dev_t *dev)
{
	uint8_t fir[20];
	int i;

	if (!dev)
		return -1;

	/* format: int8_t[8] */
	for (i = 0; i < 8; ++i) {
		const int val = dev->fir[i];
		if (val < -128 || val > 127) {
			return -1;
		}
		fir[i] = val;
	}
	/* format: int12_t[8] */
	for (i = 0; i < 8; i += 2) {
		const int val0 = dev->fir[8+i];
		const int val1 = dev->fir[8+i+1];
		if (val0 < -2048 || val0 > 2047 || val1 < -2048 || val1 > 2047) {
			return -1;
		}
		fir[8+i*3/2] = val0 >> 4;
		fir[8+i*3/2+1] = ((val0 & 0x0fff) << 4) | ((val1 >> 8) & 0x0f);
		fir[8+i*3/2+2] = val1;
	}

	for (i = 0; i < (int)sizeof(fir); i++) {
		if (rtlsdr_demod_write_reg(dev, 1, 0x1c + i, fir[i], 1))
				return -1;
	}

	return 0;
}

void rtlsdr_init_baseband(rtlsdr_dev_t *dev)
{
	unsigned int i;

	/* initialize USB */
	rtlsdr_write_reg(dev, USBB, USB_SYSCTL, 0x09, 1);
	rtlsdr_write_reg(dev, USBB, USB_EPA_MAXPKT, 0x0002, 2);
	rtlsdr_write_reg(dev, USBB, USB_EPA_CTL, 0x1002, 2);
	rtlsdr_write_reg(dev, USBB, USB_EPA_FIFO_CFG + 3, 0x00, 1);

	/* poweron demod */
	rtlsdr_write_reg(dev, SYSB, DEMOD_CTL_1, 0x22, 1);
	rtlsdr_write_reg(dev, SYSB, DEMOD_CTL, 0xe8, 1);

	/* reset demod (bit 3, soft_rst) */
	rtlsdr_demod_write_reg(dev, 1, 0x01, 0x14, 1);
	rtlsdr_demod_write_reg(dev, 1, 0x01, 0x10, 1);
	dev->i2c_repeater_active = 0;

	/* disable spectrum inversion and adjacent channel rejection */
	rtlsdr_demod_write_reg(dev, 1, 0x15, 0x00, 1);
	dev->spectrum_inversion = 0;
	rtlsdr_demod_write_reg(dev, 1, 0x16, 0x0000, 2);

	/* clear both DDC shift and IF frequency registers  */
	for (i = 0; i < 6; i++)
		rtlsdr_demod_write_reg(dev, 1, 0x16 + i, 0x00, 1);

	rtlsdr_set_fir(dev);

	/* enable SDR mode, disable DAGC (bit 5) */
	rtlsdr_demod_write_reg(dev, 0, 0x19, 0x05, 1);

	/* init FSM state-holding register */
	rtlsdr_demod_write_reg(dev, 1, 0x93, 0xf0, 1);
	rtlsdr_demod_write_reg(dev, 1, 0x94, 0x0f, 1);

	/* disable AGC (en_dagc, bit 0) (this seems to have no effect) */
	rtlsdr_demod_write_reg(dev, 1, 0x11, 0x00, 1);

	/* disable RF and IF AGC loop */
	rtlsdr_demod_write_reg(dev, 1, 0x04, 0x00, 1);

	/* disable PID filter (enable_PID = 0) */
	rtlsdr_demod_write_reg(dev, 0, 0x61, 0x60, 1);

	/* opt_adc_iq = 0, default ADC_I/ADC_Q datapath */
	rtlsdr_demod_write_reg(dev, 0, 0x06, 0x80, 1);

	/* Enable Zero-IF mode (en_bbin bit), DC cancellation (en_dc_est),
	 * IQ estimation/compensation (en_iq_comp, en_iq_est) */
	rtlsdr_demod_write_reg(dev, 1, 0xb1, 0x1b, 1);

	/* disable 4.096 MHz clock output on pin TP_CK0 */
	rtlsdr_demod_write_reg(dev, 0, 0x0d, 0x83, 1);
}

int rtlsdr_deinit_baseband(rtlsdr_dev_t *dev)
{
	int r = 0;

	if (!dev)
		return -1;

	rtlsdr_set_i2c_repeater(dev, 0);

	if (dev->tuner && dev->tuner->exit) {
		rtlsdr_set_i2c_repeater(dev, 1);
		r = dev->tuner->exit(dev); /* deinitialize tuner */
		rtlsdr_set_i2c_repeater(dev, 0);
		dev->tuner_initialized = 0;
	}

	/* poweroff demodulator and ADCs */
	rtlsdr_write_reg(dev, SYSB, DEMOD_CTL, 0x20, 1);
	dev->i2c_repeater_active = -1;

	return r;
}

static int rtlsdr_set_if_freq(rtlsdr_dev_t *dev, uint32_t freq, uint32_t *freq_out)
{
	uint32_t rtl_xtal;
	int32_t if_freq;
	uint8_t tmp;
	int r;

	if (!dev)
		return -1;
	rtlsdr_set_i2c_repeater(dev, 0);

	/* read corrected clock value */
	if (rtlsdr_get_xtal_freq(dev, &rtl_xtal, NULL))
		return -2;

	if_freq = ((rtl_xtal/2 + (uint64_t)freq * TWO_POW(22)) / rtl_xtal) * (-1);
	if (if_freq <= -0x200000) {
		/* fprintf(stderr, "rtl2832_set_if_freq(): %u Hz out of range for downconverter (divisor would be %x)\n", freq, if_freq); */
		return -2;
	}

	tmp = (if_freq >> 16) & 0x3f;
	r = rtlsdr_demod_write_reg(dev, 1, 0x19, tmp, 1);
	tmp = (if_freq >> 8) & 0xff;
	r |= rtlsdr_demod_write_reg(dev, 1, 0x1a, tmp, 1);
	tmp = if_freq & 0xff;
	r |= rtlsdr_demod_write_reg(dev, 1, 0x1b, tmp, 1);

	if (freq_out) *freq_out = ((int64_t)if_freq * rtl_xtal * -1 + TWO_POW(21)) / TWO_POW(22);

	return r;
}

int rtlsdr_set_sample_freq_correction(rtlsdr_dev_t *dev, int ppm)
{
	int r = 0;
	uint8_t tmp;
	int16_t offs = ppm * (-1) * TWO_POW(24) / 1000000;

	if (!dev)
		return -1;

	rtlsdr_set_i2c_repeater(dev, 0);

	tmp = offs & 0xff;
	r |= rtlsdr_demod_write_reg(dev, 1, 0x3f, tmp, 1);
	tmp = (offs >> 8) & 0x3f;
	r |= rtlsdr_demod_write_reg(dev, 1, 0x3e, tmp, 1);

	return r;
}

static int _rtlsdr_set_xtal_freq(rtlsdr_dev_t *dev, uint32_t rtl_freq, uint32_t tuner_freq)
{
	int r = 0;

	if (!dev)
		return -1;

	rtlsdr_set_i2c_repeater(dev, 0);

	if (rtl_freq > 0 &&
		(rtl_freq < MIN_RTL_XTAL_FREQ || rtl_freq > MAX_RTL_XTAL_FREQ))
		return -2;

	if (rtl_freq > 0 && dev->rtl_xtal != rtl_freq) {
		dev->rtl_xtal = rtl_freq;

		/* update xtal-dependent settings */
		if (dev->rate)
			r = rtlsdr_set_sample_rate(dev, dev->rate);
	}

	if (dev->tun_xtal != tuner_freq) {
		if (0 == tuner_freq)
			dev->tun_xtal = dev->rtl_xtal;
		else
			dev->tun_xtal = tuner_freq;

		/* read corrected clock value into e4k and r82xx structure */
		if (rtlsdr_get_xtal_freq(dev, NULL, &dev->e4k_s.vco.fosc) ||
		    rtlsdr_get_xtal_freq(dev, NULL, &dev->r82xx_c.xtal))
			return -3;

		/* update xtal-dependent settings */
		if (dev->freq)
			r = rtlsdr_set_center_freq(dev, dev->freq);
	}

	return r;
}

int rtlsdr_set_xtal_freq(rtlsdr_dev_t *dev, uint32_t rtl_freq, uint32_t tuner_freq)
{
	int r;
	rtlsdr_ctrl_lock(dev);
	r = _rtlsdr_set_xtal_freq(dev, rtl_freq, tuner_freq);
	rtlsdr_ctrl_unlock(dev);
	return r;
}

int rtlsdr_get_xtal_freq(rtlsdr_dev_t *dev, uint32_t *rtl_freq, uint32_t *tuner_freq)
{
	if (!dev)
		return -1;

	#define APPLY_PPM_CORR(val,ppm) (((val) * (1.0 + (ppm) / 1e6)))

	if (rtl_freq)
		*rtl_freq = (uint32_t) APPLY_PPM_CORR(dev->rtl_xtal, dev->corr);

	if (tuner_freq)
		*tuner_freq = (uint32_t) APPLY_PPM_CORR(dev->tun_xtal, dev->corr);

	return 0;
}

int rtlsdr_get_usb_strings(rtlsdr_dev_t *dev, char *manufact, char *product,
			    char *serial)
{
	struct libusb_device_descriptor dd;
	libusb_device *device = NULL;
	const int buf_max = 256;
	int r = 0;

	if (!dev)
		return -1;

#ifdef _WIN32
	if (dev->use_wine_usbfs) {
		if (manufact) {
			strncpy(manufact, dev->manufact, buf_max - 1);
			manufact[buf_max - 1] = '\0';
		}
		if (product) {
			strncpy(product, dev->product, buf_max - 1);
			product[buf_max - 1] = '\0';
		}
		if (serial) {
			strncpy(serial, dev->serial, buf_max - 1);
			serial[buf_max - 1] = '\0';
		}
		return 0;
	}
#endif

	if (!dev->devh)
		return -1;

	device = libusb_get_device(dev->devh);

	r = libusb_get_device_descriptor(device, &dd);
	if (r < 0)
		return -1;

	if (manufact) {
		memset(manufact, 0, buf_max);
		libusb_get_string_descriptor_ascii(dev->devh, dd.iManufacturer,
						   (unsigned char *)manufact,
						   buf_max);
	}

	if (product) {
		memset(product, 0, buf_max);
		libusb_get_string_descriptor_ascii(dev->devh, dd.iProduct,
						   (unsigned char *)product,
						   buf_max);
	}

	if (serial) {
		memset(serial, 0, buf_max);
		libusb_get_string_descriptor_ascii(dev->devh, dd.iSerialNumber,
						   (unsigned char *)serial,
						   buf_max);
	}

	return 0;
}

int rtlsdr_write_eeprom(rtlsdr_dev_t *dev, uint8_t *data, uint8_t offset, uint16_t len)
{
	int r = 0;
	int i;
	uint8_t cmd[2];
	rtlsdr_set_i2c_repeater(dev, 0);

	if (!dev)
		return -1;

	if ((len + offset) > 256)
		return -2;

	for (i = 0; i < len; i++) {
		cmd[0] = i + offset;
		r = rtlsdr_write_array(dev, IICB, EEPROM_ADDR, cmd, 1);
		r = rtlsdr_read_array(dev, IICB, EEPROM_ADDR, &cmd[1], 1);

		/* only write the byte if it differs */
		if (cmd[1] == data[i])
			continue;

		cmd[1] = data[i];
		r = rtlsdr_write_array(dev, IICB, EEPROM_ADDR, cmd, 2);
		if (r != sizeof(cmd))
			return -3;

		/* for some EEPROMs (e.g. ATC 240LC02) we need a delay
		 * between write operations, otherwise they will fail */
#ifdef _WIN32
		Sleep(5);
#else
		usleep(5000);
#endif
	}

	return 0;
}

int rtlsdr_read_eeprom(rtlsdr_dev_t *dev, uint8_t *data, uint8_t offset, uint16_t len)
{
	int r = 0;
	int i;
	rtlsdr_set_i2c_repeater(dev, 0);

	if (!dev)
		return -1;

	if ((len + offset) > 256)
		return -2;

	r = rtlsdr_write_array(dev, IICB, EEPROM_ADDR, &offset, 1);
	if (r < 0)
		return -3;

	for (i = 0; i < len; i++) {
		r = rtlsdr_read_array(dev, IICB, EEPROM_ADDR, data + i, 1);

		if (r < 0)
			return -3;
	}

	return r;
}

static int set_spectrum_inversion(rtlsdr_dev_t *dev, int inverted)
{
	int r = 0;

	if (dev->spectrum_inversion == inverted)
		return r;

	r |= rtlsdr_demod_write_reg(dev, 1, 0x15, inverted, 1);

	/* reset demod (bit 3, soft_rst) */
	r |= rtlsdr_demod_write_reg(dev, 1, 0x01, 0x14, 1);
	r |= rtlsdr_demod_write_reg(dev, 1, 0x01, 0x10, 1);
	dev->i2c_repeater_active = 0;

	dev->spectrum_inversion = inverted;
	return r;
}

static int _rtlsdr_set_center_freq(rtlsdr_dev_t *dev, uint32_t freq)
{
	int r = -1;
	uint32_t tuner_lo = 0;
	uint32_t tuner_if, actual_if = 0;
	int inverted;

	if (!dev || !dev->tuner)
		return -1;

	if (dev->direct_sampling) {
		r = 0;
		tuner_lo = 0;
	} else if (dev->tuner->set_freq) {
		if (freq < dev->offs_freq)
			return RTLSDR_NEG_ERR(EINVAL);
		rtlsdr_set_i2c_repeater(dev, 1);
		r = dev->tuner->set_freq(dev, freq - dev->offs_freq, &tuner_lo);
		rtlsdr_set_i2c_repeater(dev, 0);
		if (r < 0)
			return r;
	} else {
		return -1;
	}

	if (tuner_lo > freq) {
		/* high-side mixing, enable spectrum inversion */
		tuner_if = tuner_lo - freq;
		inverted = 1;
	} else {
		/* low-side mixing, or zero-IF, or direct sampling; disable spectrum inversion */
		tuner_if = freq - tuner_lo;
		inverted = 0;
	}

	r |= set_spectrum_inversion(dev, inverted);
	r |= rtlsdr_set_if_freq(dev, tuner_if, &actual_if);

	dev->freq = freq;

	if (inverted)
		dev->effective_freq = tuner_lo - actual_if;
	else
		dev->effective_freq = tuner_lo + actual_if;

	return r;
}

int rtlsdr_set_center_freq(rtlsdr_dev_t *dev, uint32_t freq)
{
	int r;
	rtlsdr_ctrl_lock(dev);
	r = _rtlsdr_set_center_freq(dev, freq);
	rtlsdr_ctrl_unlock(dev);
	return r;
}

uint32_t rtlsdr_get_center_freq(rtlsdr_dev_t *dev)
{
	if (!dev)
		return 0;

	return dev->effective_freq;
}

static int _rtlsdr_set_freq_correction(rtlsdr_dev_t *dev, int ppm)
{
	int r = 0;

	if (!dev)
		return -1;

	rtlsdr_set_i2c_repeater(dev, 0);

	if (dev->corr == ppm)
		return -2;

	dev->corr = ppm;

	r |= rtlsdr_set_sample_freq_correction(dev, ppm);

	/* read corrected clock value into e4k and r82xx structure */
	if (rtlsdr_get_xtal_freq(dev, NULL, &dev->e4k_s.vco.fosc) ||
	    rtlsdr_get_xtal_freq(dev, NULL, &dev->r82xx_c.xtal))
		return -3;

	if (dev->freq) /* retune to apply new correction value */
		r |= rtlsdr_set_center_freq(dev, dev->freq);

	return r;
}

int rtlsdr_set_freq_correction(rtlsdr_dev_t *dev, int ppm)
{
	int r;
	rtlsdr_ctrl_lock(dev);
	r = _rtlsdr_set_freq_correction(dev, ppm);
	rtlsdr_ctrl_unlock(dev);
	return r;
}

int rtlsdr_get_freq_correction(rtlsdr_dev_t *dev)
{
	if (!dev)
		return 0;

	return dev->corr;
}

enum rtlsdr_tuner rtlsdr_get_tuner_type(rtlsdr_dev_t *dev)
{
	if (!dev)
		return RTLSDR_TUNER_UNKNOWN;

	return dev->tuner_type;
}

int rtlsdr_get_tuner_gains(rtlsdr_dev_t *dev, int *gains)
{
	/* all gain values are expressed in tenths of a dB */
	const int e4k_gains[] = { -10, 15, 40, 65, 90, 115, 140, 165, 190, 215,
				  240, 290, 340, 420 };
	const int fc0012_gains[] = { -99, -40, 71, 179, 192 };
	const int fc0013_gains[] = { -99, -73, -65, -63, -60, -58, -54, 58, 61,
				       63, 65, 67, 68, 70, 71, 179, 181, 182,
				       184, 186, 188, 191, 197 };
	const int fc2580_gains[] = { 0 /* no gain values */ };
	const int max2112_gains[] = { 10, 20, 30, 40, 50, 60, 70, 80, 90, 100,
                                      110, 120, 130, 140, 150 }; /* TODO - these are just the IF gains */
	const int r82xx_gains[] = { 0, 9, 14, 27, 37, 77, 87, 125, 144, 157,
				     166, 197, 207, 229, 254, 280, 297, 328,
				     338, 364, 372, 386, 402, 421, 434, 439,
				     445, 480, 496 };
	const int unknown_gains[] = { 0 /* no gain values */ };

	const int *ptr = NULL;
	int len = 0;

	if (!dev)
		return -1;

	switch (dev->tuner_type) {
	case RTLSDR_TUNER_E4000:
		ptr = e4k_gains; len = sizeof(e4k_gains);
		break;
	case RTLSDR_TUNER_FC0012:
		ptr = fc0012_gains; len = sizeof(fc0012_gains);
		break;
	case RTLSDR_TUNER_FC0013:
		ptr = fc0013_gains; len = sizeof(fc0013_gains);
		break;
	case RTLSDR_TUNER_FC2580:
		ptr = fc2580_gains; len = sizeof(fc2580_gains);
		break;
	case RTLSDR_TUNER_MAX2112:
		ptr = max2112_gains; len = sizeof(max2112_gains);
		break;
	case RTLSDR_TUNER_R820T:
	case RTLSDR_TUNER_R828D:
		ptr = r82xx_gains; len = sizeof(r82xx_gains);
		break;
	default:
		ptr = unknown_gains; len = sizeof(unknown_gains);
		break;
	}

	if (!gains) { /* no buffer provided, just return the count */
		return len / sizeof(int);
	} else {
		if (len)
			memcpy(gains, ptr, len);

		return len / sizeof(int);
	}
}

static int _rtlsdr_set_tuner_bandwidth(rtlsdr_dev_t *dev, uint32_t bw)
{
	int r = 0;

	if (!dev || !dev->tuner)
		return -1;

	dev->bw = bw;

	if (dev->direct_sampling)
		return 0;

	if (dev->tuner->set_bw) {
		rtlsdr_set_i2c_repeater(dev, 1);
		r = dev->tuner->set_bw(dev, bw > 0 ? bw : dev->rate);
		rtlsdr_set_i2c_repeater(dev, 0);
	}
	return r;
}

int rtlsdr_set_tuner_bandwidth(rtlsdr_dev_t *dev, uint32_t bw)
{
	int r;
	rtlsdr_ctrl_lock(dev);
	r = _rtlsdr_set_tuner_bandwidth(dev, bw);
	rtlsdr_ctrl_unlock(dev);
	return r;
}

static int _rtlsdr_set_tuner_gain(rtlsdr_dev_t *dev, int gain)
{
	int r = 0;

	if (!dev || !dev->tuner)
		return -1;

	if (dev->direct_sampling) {
		dev->gain = gain;
		dev->gain_mode = 1;
		return 0;
	}

	if (dev->tuner->set_gain) {
		rtlsdr_set_i2c_repeater(dev, 1);
		r = dev->tuner->set_gain((void *)dev, gain);
		rtlsdr_set_i2c_repeater(dev, 0);
	}

	if (!r) {
		dev->gain = gain;
		dev->gain_mode = 1;
	} else {
		dev->gain = 0;
	}

	return r;
}

int rtlsdr_set_tuner_gain(rtlsdr_dev_t *dev, int gain)
{
	int r;
	rtlsdr_ctrl_lock(dev);
	r = _rtlsdr_set_tuner_gain(dev, gain);
	rtlsdr_ctrl_unlock(dev);
	return r;
}

int rtlsdr_get_tuner_gain(rtlsdr_dev_t *dev)
{
	if (!dev)
		return 0;

	return dev->gain;
}

static int _rtlsdr_set_tuner_if_gain(rtlsdr_dev_t *dev, int stage, int gain)
{
	int r = 0;

	if (!dev || !dev->tuner)
		return -1;

	if (dev->tuner->set_if_gain) {
		rtlsdr_set_i2c_repeater(dev, 1);
		r = dev->tuner->set_if_gain(dev, stage, gain);
		rtlsdr_set_i2c_repeater(dev, 0);
	}

	return r;
}

int rtlsdr_set_tuner_if_gain(rtlsdr_dev_t *dev, int stage, int gain)
{
	int r;
	rtlsdr_ctrl_lock(dev);
	r = _rtlsdr_set_tuner_if_gain(dev, stage, gain);
	rtlsdr_ctrl_unlock(dev);
	return r;
}

static int _rtlsdr_set_tuner_gain_mode(rtlsdr_dev_t *dev, int mode)
{
	int r = 0;

	if (!dev || !dev->tuner)
		return -1;

	if (dev->direct_sampling) {
		dev->gain_mode = mode;
		return 0;
	}

	if (dev->tuner->set_gain_mode) {
		rtlsdr_set_i2c_repeater(dev, 1);
		r = dev->tuner->set_gain_mode((void *)dev, mode);
		rtlsdr_set_i2c_repeater(dev, 0);
	}

	if (!r)
		dev->gain_mode = mode;

	return r;
}

int rtlsdr_set_tuner_gain_mode(rtlsdr_dev_t *dev, int mode)
{
	int r;
	rtlsdr_ctrl_lock(dev);
	r = _rtlsdr_set_tuner_gain_mode(dev, mode);
	rtlsdr_ctrl_unlock(dev);
	return r;
}

static int _rtlsdr_set_sample_rate(rtlsdr_dev_t *dev, uint32_t samp_rate)
{
	int r = 0;
	uint16_t tmp;
	uint32_t rsamp_ratio, real_rsamp_ratio;
	double real_rate;

	if (!dev)
		return -1;
	rtlsdr_set_i2c_repeater(dev, 0);

	/* check if the rate is supported by the resampler */
	if ((samp_rate <= 225000) || (samp_rate > 3200000) ||
	   ((samp_rate > 300000) && (samp_rate <= 900000))) {
		fprintf(stderr, "Invalid sample rate: %u Hz\n", samp_rate);
		return RTLSDR_NEG_ERR(EINVAL);
	}

	rsamp_ratio = (dev->rtl_xtal * TWO_POW(22)) / samp_rate;
	rsamp_ratio &= 0x0ffffffc;

	real_rsamp_ratio = rsamp_ratio | ((rsamp_ratio & 0x08000000) << 1);
	real_rate = (dev->rtl_xtal * TWO_POW(22)) / real_rsamp_ratio;

	if ( ((double)samp_rate) != real_rate )
		fprintf(stderr, "Exact sample rate is: %f Hz\n", real_rate);

	dev->rate = (uint32_t)real_rate;

	if (dev->tuner && dev->tuner->set_bw && !dev->direct_sampling) {
		rtlsdr_set_i2c_repeater(dev, 1);
		dev->tuner->set_bw(dev, dev->bw > 0 ? dev->bw : dev->rate);
		rtlsdr_set_i2c_repeater(dev, 0);
	}

	tmp = (rsamp_ratio >> 16);
	r |= rtlsdr_demod_write_reg(dev, 1, 0x9f, tmp, 2);
	tmp = rsamp_ratio & 0xffff;
	r |= rtlsdr_demod_write_reg(dev, 1, 0xa1, tmp, 2);

	r |= rtlsdr_set_sample_freq_correction(dev, dev->corr);

	/* reset demod (bit 3, soft_rst) */
	r |= rtlsdr_demod_write_reg(dev, 1, 0x01, 0x14, 1);
	r |= rtlsdr_demod_write_reg(dev, 1, 0x01, 0x10, 1);
	dev->i2c_repeater_active = 0;

	/* recalculate offset frequency if offset tuning is enabled */
	if (dev->offs_freq)
		rtlsdr_set_offset_tuning(dev, 1);

	return r;
}

int rtlsdr_set_sample_rate(rtlsdr_dev_t *dev, uint32_t samp_rate)
{
	int r;
	rtlsdr_ctrl_lock(dev);
	r = _rtlsdr_set_sample_rate(dev, samp_rate);
	rtlsdr_ctrl_unlock(dev);
	return r;
}

uint32_t rtlsdr_get_sample_rate(rtlsdr_dev_t *dev)
{
	if (!dev)
		return 0;

	return dev->rate;
}

int rtlsdr_set_testmode(rtlsdr_dev_t *dev, int on)
{
	if (!dev)
		return -1;
	rtlsdr_set_i2c_repeater(dev, 0);

	return rtlsdr_demod_write_reg(dev, 0, 0x19, on ? 0x03 : 0x05, 1);
}

int rtlsdr_set_agc_mode(rtlsdr_dev_t *dev, int on)
{
	int r;

	if (!dev)
		return -1;

	rtlsdr_ctrl_lock(dev);
	rtlsdr_set_i2c_repeater(dev, 0);
	r = rtlsdr_demod_write_reg(dev, 0, 0x19, on ? 0x25 : 0x05, 1);
	rtlsdr_ctrl_unlock(dev);
	return r;
}

int rtlsdr_get_dagc_gain(rtlsdr_dev_t *dev)
{
	if (!dev)
		return -1;

	return (int)(rtlsdr_demod_read_reg(dev, 3, 0x05, 1) & 0xff);
}

static int _rtlsdr_get_signal_strength(rtlsdr_dev_t *dev, int *rf_level, int *if_level)
{
	uint16_t raw;

	if (!dev)
		return -1;

	if (if_level) {
		raw = rtlsdr_demod_read_reg(dev, 3, 0x59, 2);
		/* 14-bit two's complement s(14, 13f) */
		if (raw & 0x2000)
			*if_level = (int)(int16_t)((raw & 0x3fff) | 0xc000);
		else
			*if_level = (int)(raw & 0x3fff);
	}

	if (rf_level) {
		if ((dev->tuner_type == RTLSDR_TUNER_R820T) ||
		    (dev->tuner_type == RTLSDR_TUNER_R828D)) {
			rtlsdr_set_i2c_repeater(dev, 1);
			*rf_level = r82xx_get_rf_indicator(&dev->r82xx_p);
			rtlsdr_set_i2c_repeater(dev, 0);
		} else {
			raw = rtlsdr_demod_read_reg(dev, 3, 0x5b, 2);
			if (raw & 0x2000)
				*rf_level = (int)(int16_t)((raw & 0x3fff) | 0xc000);
			else
				*rf_level = (int)(raw & 0x3fff);
		}
	}

	return 0;
}

int rtlsdr_get_signal_strength(rtlsdr_dev_t *dev, int *rf_level, int *if_level)
{
	int r;
	rtlsdr_ctrl_lock(dev);
	r = _rtlsdr_get_signal_strength(dev, rf_level, if_level);
	rtlsdr_ctrl_unlock(dev);
	return r;
}

static int _rtlsdr_set_direct_sampling(rtlsdr_dev_t *dev, int on)
{
	int r = 0;
	uint32_t bw;

	if (!dev)
		return -1;

	if (on < 0 || on > 2) {
		if (on == 3)
			return 0;
		return RTLSDR_NEG_ERR(EINVAL);
	}

	if (on == dev->direct_sampling)
		return 0;

	rtlsdr_set_i2c_repeater(dev, 0);

	/* common to all direct modes */
	if (on) {
		if (dev->tuner && dev->tuner->exit) {
			rtlsdr_set_i2c_repeater(dev, 1);
			r = dev->tuner->exit(dev);
			rtlsdr_set_i2c_repeater(dev, 0);
			dev->tuner_initialized = 0;
		}

		/* disable Zero-IF mode */
		r |= rtlsdr_demod_write_reg(dev, 1, 0xb1, 0x1a, 1);

		/* only enable In-phase ADC input */
		r |= rtlsdr_demod_write_reg(dev, 0, 0x08, 0x4d, 1);

		/* swap I and Q ADC, this allows to select between two inputs */
		r |= rtlsdr_demod_write_reg(dev, 0, 0x06, (on == 2) ? 0x90 : 0x80, 1);

		/* disable spectrum inversion */
		r |= set_spectrum_inversion(dev, 0);

		fprintf(stderr, "Enabled direct sampling mode, input %i\n", on);
		dev->direct_sampling = on;
	} else {
		/* disable direct sampling */
		if ((dev->tuner_type == RTLSDR_TUNER_R820T) ||
		    (dev->tuner_type == RTLSDR_TUNER_R828D)) {
			/* disable Zero-IF mode */
			r |= rtlsdr_demod_write_reg(dev, 1, 0xb1, 0x1a, 1);

			/* only enable In-phase ADC input */
			r |= rtlsdr_demod_write_reg(dev, 0, 0x08, 0x4d, 1);

			/* Already configured */
		} else {
			/* enable In-phase + Quadrature ADC input */
			r |= rtlsdr_demod_write_reg(dev, 0, 0x08, 0xcd, 1);

			/* Enable Zero-IF mode */
			r |= rtlsdr_demod_write_reg(dev, 1, 0xb1, 0x1b, 1);
		}

		/* opt_adc_iq = 0, default ADC_I/ADC_Q datapath */
		r |= rtlsdr_demod_write_reg(dev, 0, 0x06, 0x80, 1);

		fprintf(stderr, "Disabled direct sampling mode\n");
		dev->direct_sampling = 0;

		if (dev->tuner && dev->tuner->init) {
			rtlsdr_set_i2c_repeater(dev, 1);
			r |= dev->tuner->init(dev);
			rtlsdr_set_i2c_repeater(dev, 0);
			dev->tuner_initialized = 1;
		}

		bw = dev->bw > 0 ? dev->bw : dev->rate;
		if (dev->tuner && dev->tuner->set_bw && bw > 0) {
			rtlsdr_set_i2c_repeater(dev, 1);
			r |= dev->tuner->set_bw(dev, bw);
			rtlsdr_set_i2c_repeater(dev, 0);
		}

		if (dev->tuner && dev->tuner->set_gain_mode) {
			rtlsdr_set_i2c_repeater(dev, 1);
			r |= dev->tuner->set_gain_mode((void *)dev, dev->gain_mode);
			rtlsdr_set_i2c_repeater(dev, 0);
		}

		if (dev->gain_mode && dev->tuner && dev->tuner->set_gain) {
			rtlsdr_set_i2c_repeater(dev, 1);
			r |= dev->tuner->set_gain((void *)dev, dev->gain);
			rtlsdr_set_i2c_repeater(dev, 0);
		}
	}

	/* retune now that we have changed the config */
	if (dev->freq || dev->direct_sampling)
		r |= rtlsdr_set_center_freq(dev, dev->freq);

	return r;
}

int rtlsdr_set_direct_sampling(rtlsdr_dev_t *dev, int on)
{
	int r;
	rtlsdr_ctrl_lock(dev);
	r = _rtlsdr_set_direct_sampling(dev, on);
	rtlsdr_ctrl_unlock(dev);
	return r;
}

int rtlsdr_get_direct_sampling(rtlsdr_dev_t *dev)
{
	if (!dev)
		return -1;

	return dev->direct_sampling;
}

static int _rtlsdr_set_offset_tuning(rtlsdr_dev_t *dev, int on)
{
	int r = 0;

	if (!dev)
		return -1;

	rtlsdr_set_i2c_repeater(dev, 0);

	if ((dev->tuner_type == RTLSDR_TUNER_R820T) ||
	    (dev->tuner_type == RTLSDR_TUNER_R828D))
		return -2;

	if (dev->direct_sampling)
		return -3;

	/* based on keenerds 1/f noise measurements */
	dev->offs_freq = on ? ((dev->rate / 2) * 170 / 100) : 0;

	if (dev->tuner && dev->tuner->set_bw) {
		rtlsdr_set_i2c_repeater(dev, 1);
		r |= dev->tuner->set_bw(dev, on ? (2 * dev->offs_freq) : dev->rate);
		rtlsdr_set_i2c_repeater(dev, 0);
	}

	if (dev->freq)
		r |= rtlsdr_set_center_freq(dev, dev->freq);
	return r;
}

int rtlsdr_set_offset_tuning(rtlsdr_dev_t *dev, int on)
{
	int r;
	rtlsdr_ctrl_lock(dev);
	r = _rtlsdr_set_offset_tuning(dev, on);
	rtlsdr_ctrl_unlock(dev);
	return r;
}

int rtlsdr_get_offset_tuning(rtlsdr_dev_t *dev)
{
	if (!dev)
		return -1;

	return (dev->offs_freq) ? 1 : 0;
}

static int _rtlsdr_set_dithering(rtlsdr_dev_t *dev, int dither)
{
	int r = -1;

	if (!dev)
		return -1;

	if ((dev->tuner_type == RTLSDR_TUNER_R820T) ||
	    (dev->tuner_type == RTLSDR_TUNER_R828D)) {
		rtlsdr_set_i2c_repeater(dev, 1);
		r = r82xx_set_dither(&dev->r82xx_p, dither);
		rtlsdr_set_i2c_repeater(dev, 0);
		return r;
	}

	return -2;
}

int rtlsdr_set_dithering(rtlsdr_dev_t *dev, int dither)
{
	int r;
	rtlsdr_ctrl_lock(dev);
	r = _rtlsdr_set_dithering(dev, dither);
	rtlsdr_ctrl_unlock(dev);
	return r;
}

rtlsdr_dongle_t *find_known_device(uint16_t vid, uint16_t pid)
{
	unsigned int i;
	rtlsdr_dongle_t *device = NULL;

	for (i = 0; i < sizeof(known_devices)/sizeof(rtlsdr_dongle_t); i++ ) {
		if (known_devices[i].vid == vid && known_devices[i].pid == pid) {
			device = &known_devices[i];
			break;
		}
	}

	if (!device && bad_devices_enabled) {
		if ((custom_bad_device.vid != 0 || custom_bad_device.pid != 0) &&
		    custom_bad_device.vid == vid && custom_bad_device.pid == pid) {
			device = &custom_bad_device;
		} else {
			for (i = 0; i < sizeof(bad_devices)/sizeof(rtlsdr_dongle_t); i++ ) {
				if (bad_devices[i].vid == vid && bad_devices[i].pid == pid) {
					device = &bad_devices[i];
					break;
				}
			}
		}
	}

	return device;
}

uint32_t rtlsdr_get_device_count(void)
{
	int i;
	libusb_context *ctx;
	libusb_device **list;
	uint32_t device_count = 0;
	struct libusb_device_descriptor dd;
	ssize_t cnt;

#ifdef _WIN32
	if (wine_usbfs_detected()) {
		device_count = wine_usbfs_get_device_count();
		if (device_count > 0)
			return device_count;
	}
#endif

	libusb_init(&ctx);

	cnt = libusb_get_device_list(ctx, &list);
	if (cnt < 0) {
		libusb_exit(ctx);
		return 0;
	}

	for (i = 0; i < cnt; i++) {
		libusb_get_device_descriptor(list[i], &dd);

		if (find_known_device(dd.idVendor, dd.idProduct))
			device_count++;
	}

	libusb_free_device_list(list, 1);

	libusb_exit(ctx);

	return device_count;
}

const char *rtlsdr_get_device_name(uint32_t index)
{
	int i;
	libusb_context *ctx;
	libusb_device **list;
	struct libusb_device_descriptor dd;
	rtlsdr_dongle_t *device = NULL;
	uint32_t device_count = 0;
	ssize_t cnt;

#ifdef _WIN32
	if (wine_usbfs_detected()) {
		const char *name = wine_usbfs_get_device_name(index);
		if (name && name[0])
			return name;
	}
#endif

	libusb_init(&ctx);

	cnt = libusb_get_device_list(ctx, &list);
	if (cnt < 0) {
		libusb_exit(ctx);
		return "";
	}

	for (i = 0; i < cnt; i++) {
		libusb_get_device_descriptor(list[i], &dd);

		device = find_known_device(dd.idVendor, dd.idProduct);

		if (device) {
			device_count++;

			if (index == device_count - 1)
				break;
		}
	}

	libusb_free_device_list(list, 1);

	libusb_exit(ctx);

	if (device)
		return device->name;
	else
		return "";
}

int rtlsdr_get_device_usb_strings(uint32_t index, char *manufact,
				   char *product, char *serial)
{
	int r = -2;
	int i;
	libusb_context *ctx;
	libusb_device **list;
	struct libusb_device_descriptor dd;
	rtlsdr_dongle_t *device = NULL;
	rtlsdr_dev_t devt;
	uint32_t device_count = 0;
	ssize_t cnt;

#ifdef _WIN32
	if (wine_usbfs_detected()) {
		r = wine_usbfs_get_device_usb_strings(index, manufact, product, serial);
		if (!r)
			return 0;
	}
#endif

	memset(&devt, 0, sizeof(devt));

	libusb_init(&ctx);

	cnt = libusb_get_device_list(ctx, &list);
	if (cnt < 0) {
		libusb_exit(ctx);
		return -1;
	}

	for (i = 0; i < cnt; i++) {
		libusb_get_device_descriptor(list[i], &dd);

		device = find_known_device(dd.idVendor, dd.idProduct);

		if (device) {
			device_count++;

			if (index == device_count - 1) {
				r = libusb_open(list[i], &devt.devh);
				if (!r) {
					r = rtlsdr_get_usb_strings(&devt,
								   manufact,
								   product,
								   serial);
					libusb_close(devt.devh);
				}
				break;
			}
		}
	}

	libusb_free_device_list(list, 1);

	libusb_exit(ctx);

	return r;
}

int rtlsdr_get_index_by_serial(const char *serial)
{
	int i, cnt, r;
	char str[256];

	if (!serial)
		return -1;

#ifdef _WIN32
	if (wine_usbfs_detected()) {
		int idx = wine_usbfs_get_index_by_serial(serial);
		if (idx >= 0)
			return idx;
	}
#endif

	cnt = rtlsdr_get_device_count();

	if (!cnt)
		return -2;

	for (i = 0; i < cnt; i++) {
		r = rtlsdr_get_device_usb_strings(i, NULL, NULL, str);
		if (!r && !strcmp(serial, str))
			return i;
	}

	return -3;
}

/* Returns true if the manufact_check and product_check strings match what is in the dongles EEPROM */
int rtlsdr_check_dongle_model(void *dev, char *manufact_check, char *product_check)
{
	if ((strcmp(((rtlsdr_dev_t *)dev)->manufact, manufact_check) == 0&& strcmp(((rtlsdr_dev_t *)dev)->product, product_check) == 0))
		return 1;

	return 0;
}

const char* librtlsdr_get_version(void)
{
    return RTL_SDR_VERSION_STRING;
}

int rtlsdr_open(rtlsdr_dev_t **out_dev, uint32_t index)
{
	int r;
	int i;
	libusb_device **list;
	rtlsdr_dev_t *dev = NULL;
	libusb_device *device = NULL;
	uint32_t device_count = 0;
	struct libusb_device_descriptor dd;
	uint8_t reg;
	ssize_t cnt;

	dev = malloc(sizeof(rtlsdr_dev_t));
	if (NULL == dev)
		return RTLSDR_NEG_ERR(ENOMEM);

	memset(dev, 0, sizeof(rtlsdr_dev_t));
	rtlsdr_ctrl_lock_init(dev);
	memcpy(dev->fir, fir_default, sizeof(fir_default));

#ifdef _WIN32
	dev->wine_fd = -1;
	if (wine_usbfs_detected()) {
		int fd = wine_usbfs_open(index);
		if (fd >= 0) {
			dev->use_wine_usbfs = 1;
			dev->wine_fd = fd;
			goto init_hw;
		}
	}
#endif

	libusb_init(&dev->ctx);

	cnt = libusb_get_device_list(dev->ctx, &list);
	if (cnt < 0) {
		r = -1;
		goto err;
	}

	for (i = 0; i < cnt; i++) {
		device = list[i];

		libusb_get_device_descriptor(list[i], &dd);

		if (find_known_device(dd.idVendor, dd.idProduct)) {
			device_count++;
		}

		if (index == device_count - 1)
			break;

		device = NULL;
	}

	if (!device) {
		libusb_free_device_list(list, 1);
		r = -1;
		goto err;
	}

	r = libusb_open(device, &dev->devh);
	if (r < 0) {
		libusb_free_device_list(list, 1);
		fprintf(stderr, "usb_open error %d\n", r);
		if(r == LIBUSB_ERROR_ACCESS)
			fprintf(stderr, "Please fix the device permissions, e.g. "
			"by installing the udev rules file rtl-sdr.rules\n");
		goto err;
	}

	libusb_free_device_list(list, 1);

	if (libusb_kernel_driver_active(dev->devh, 0) == 1) {
		dev->driver_active = 1;

#ifdef DETACH_KERNEL_DRIVER
		if (!libusb_detach_kernel_driver(dev->devh, 0)) {
			fprintf(stderr, "Detached kernel driver\n");
		} else {
			fprintf(stderr, "Detaching kernel driver failed!");
			goto err;
		}
#else
		fprintf(stderr, "\nKernel driver is active, or device is "
				"claimed by second instance of librtlsdr."
				"\nIn the first case, please either detach"
				" or blacklist the kernel module\n"
				"(dvb_usb_rtl28xxu), or enable automatic"
				" detaching at compile time.\n\n");
#endif
	}

	r = libusb_claim_interface(dev->devh, 0);
	if (r < 0) {
		fprintf(stderr, "usb_claim_interface error %d\n", r);
		goto err;
	}

#ifdef _WIN32
init_hw:
#endif
	dev->biast_gpio_pin_no = 0;
	dev->gpio_state_known = 0;
	dev->gpio_state = 0;
	dev->i2c_repeater_active = -1;
	dev->dev_lost = 1;

	dev->rtl_xtal = DEF_RTL_XTAL_FREQ;

	/* perform a dummy write, if it fails, reset the device */
	if (rtlsdr_write_reg(dev, USBB, USB_SYSCTL, 0x09, 1) < 0) {
		fprintf(stderr, "Resetting device...\n");
#ifdef _WIN32
		if (dev->use_wine_usbfs)
			wine_usbfs_reset_device(dev->wine_fd);
		else
#endif
		libusb_reset_device(dev->devh);
	}

	rtlsdr_init_baseband(dev);
	dev->dev_lost = 0;

	/* Get device manufacturer and product id */
#ifdef _WIN32
	if (dev->use_wine_usbfs) {
		wine_usbfs_get_device_usb_strings(index, dev->manufact, dev->product, dev->serial);
	} else
#endif
	r = rtlsdr_get_usb_strings(dev, dev->manufact, dev->product, NULL);

	/* Probe tuners */
	rtlsdr_set_i2c_repeater(dev, 1);

	reg = rtlsdr_i2c_read_reg(dev, E4K_I2C_ADDR, E4K_CHECK_ADDR);
	if (reg == E4K_CHECK_VAL) {
		fprintf(stderr, "Found Elonics E4000 tuner\n");
		dev->tuner_type = RTLSDR_TUNER_E4000;
		goto found;
	}

	reg = rtlsdr_i2c_read_reg(dev, FC0013_I2C_ADDR, FC0013_CHECK_ADDR);
	if (reg == FC0013_CHECK_VAL) {
		fprintf(stderr, "Found Fitipower FC0013 tuner\n");
		dev->tuner_type = RTLSDR_TUNER_FC0013;
		goto found;
	}

	reg = rtlsdr_i2c_read_reg(dev, MAX2112_I2C_ADDR, MAX2112_CHECK_ADDR);
	if (reg == MAX2112_CHECK_VAL) {
		fprintf(stderr, "Found Maxim MAX2112 tuner\n");
		dev->tuner_type = RTLSDR_TUNER_MAX2112;
		rtlsdr_set_gpio_output(dev, 7);
		rtlsdr_set_gpio_bit(dev, 7, 1); // MUX to MAX2112
		goto found;
	}

	reg = rtlsdr_i2c_read_reg(dev, R820T_I2C_ADDR, R82XX_CHECK_ADDR);
	if (reg == R82XX_CHECK_VAL) {
		fprintf(stderr, "Found Rafael Micro R820T/T2 or R860 tuner\n");

		if (rtlsdr_check_dongle_model(dev, "RTLSDRBlog", "Blog V4L"))
			fprintf(stderr, "RTL-SDR Blog V4 Lite Detected\n");

		dev->tuner_type = RTLSDR_TUNER_R820T;
		rtlsdr_set_gpio_output(dev, 7);
		rtlsdr_set_gpio_bit(dev, 7, 0); // MUX to R820T
		goto found;
	}

	reg = rtlsdr_i2c_read_reg(dev, R828D_I2C_ADDR, R82XX_CHECK_ADDR);
	if (reg == R82XX_CHECK_VAL) {
		fprintf(stderr, "Found Rafael Micro R828D tuner\n");

		if (rtlsdr_check_dongle_model(dev, "RTLSDRBlog", "Blog V4"))
			fprintf(stderr, "RTL-SDR Blog V4 Detected\n");

		dev->tuner_type = RTLSDR_TUNER_R828D;
		goto found;
	}

	/* initialise GPIOs */
	rtlsdr_set_gpio_output(dev, 4);

	/* reset tuner before probing */
	rtlsdr_set_gpio_bit(dev, 4, 1);
	rtlsdr_set_gpio_bit(dev, 4, 0);

	reg = rtlsdr_i2c_read_reg(dev, FC2580_I2C_ADDR, FC2580_CHECK_ADDR);
	if ((reg & 0x7f) == FC2580_CHECK_VAL) {
		fprintf(stderr, "Found FCI 2580 tuner\n");
		dev->tuner_type = RTLSDR_TUNER_FC2580;
		goto found;
	}

	reg = rtlsdr_i2c_read_reg(dev, FC0012_I2C_ADDR, FC0012_CHECK_ADDR);
	if (reg == FC0012_CHECK_VAL) {
		fprintf(stderr, "Found Fitipower FC0012 tuner\n");
		rtlsdr_set_gpio_output(dev, 6);
		dev->tuner_type = RTLSDR_TUNER_FC0012;
		goto found;
	}

found:
	/* use the rtl clock value by default */
	dev->tun_xtal = dev->rtl_xtal;
	dev->tuner = &tuners[dev->tuner_type];

	switch (dev->tuner_type) {
	case RTLSDR_TUNER_R828D:
		/* If NOT an RTL-SDR Blog V4, set typical R828D 16 MHz freq. Otherwise, keep at 28.8 MHz. */
		if (!(rtlsdr_check_dongle_model(dev, "RTLSDRBlog", "Blog V4"))) {
			dev->tun_xtal = R828D_XTAL_FREQ;
		}
		/* fall-through */
	case RTLSDR_TUNER_R820T:
		/* disable Zero-IF mode */
		rtlsdr_demod_write_reg(dev, 1, 0xb1, 0x1a, 1);

		/* only enable In-phase ADC input */
		rtlsdr_demod_write_reg(dev, 0, 0x08, 0x4d, 1);

		break;
	case RTLSDR_TUNER_MAX2112:
		/* enable RF AGC loop and Hold AAGC Value */
		/* this keeps the MAX2112 RF gain low to reduce power consumption */
		/* otherwise the default value causes the MAX2112 to overheat */
		rtlsdr_demod_write_reg(dev, 1, 0x04, 0x60, 1);
		break;
	case RTLSDR_TUNER_UNKNOWN:
		fprintf(stderr, "No supported tuner found\n");
		rtlsdr_set_direct_sampling(dev, 1);
		break;
	default:
		break;
	}

	if (dev->tuner->init) {
		rtlsdr_set_i2c_repeater(dev, 1);
		r = dev->tuner->init(dev);
		dev->tuner_initialized = 1;
	}

	rtlsdr_set_i2c_repeater(dev, 0);

	*out_dev = dev;

	return 0;
err:
	if (dev) {
#ifdef _WIN32
		if (dev->use_wine_usbfs && dev->wine_fd >= 0)
			wine_usbfs_close(dev->wine_fd);
#endif
		if (dev->devh)
			libusb_close(dev->devh);
		if (dev->ctx)
			libusb_exit(dev->ctx);

		rtlsdr_ctrl_lock_destroy(dev);
		free(dev);
	}

	return r;
}

static int _rtlsdr_free_async_buffers(rtlsdr_dev_t *dev);

int rtlsdr_close(rtlsdr_dev_t *dev)
{
	if (!dev)
		return -1;

	if (RTLSDR_RUNNING == dev->async_status)
		rtlsdr_cancel_async(dev);

	rtlsdr_set_i2c_repeater(dev, 0);

	if(!dev->dev_lost) {
		/* block until all async operations have been completed (if any) */
		while (RTLSDR_INACTIVE != dev->async_status) {
#ifdef _WIN32
			Sleep(1);
#else
			usleep(1000);
#endif
		}

		rtlsdr_deinit_baseband(dev);
	}

#ifdef _WIN32
	if (dev->use_wine_usbfs) {
		wine_usbfs_close(dev->wine_fd);
		dev->wine_fd = -1;
		dev->use_wine_usbfs = 0;
		rtlsdr_ctrl_lock_destroy(dev);
		free(dev);
		return 0;
	}
#endif

	_rtlsdr_free_async_buffers(dev);

	libusb_release_interface(dev->devh, 0);

#ifdef DETACH_KERNEL_DRIVER
	if (dev->driver_active) {
		if (!libusb_attach_kernel_driver(dev->devh, 0))
			fprintf(stderr, "Reattached kernel driver\n");
		else
			fprintf(stderr, "Reattaching kernel driver failed!\n");
	}
#endif

	libusb_close(dev->devh);

	libusb_exit(dev->ctx);

	rtlsdr_ctrl_lock_destroy(dev);
	free(dev);

	return 0;
}

int rtlsdr_reset_buffer(rtlsdr_dev_t *dev)
{
	if (!dev)
		return -1;
	rtlsdr_set_i2c_repeater(dev, 0);

	rtlsdr_write_reg(dev, USBB, USB_EPA_CTL, 0x1002, 2);
	rtlsdr_write_reg(dev, USBB, USB_EPA_CTL, 0x0000, 2);
	rtlsdr_write_reg(dev, USBB, USB_EPA_FIFO_CFG + 3, 0x00, 1);

	return 0;
}

int rtlsdr_get_dropped_blocks(rtlsdr_dev_t *dev)
{
	if (!dev)
		return -1;

	return (int)rtlsdr_read_reg(dev, USBB, USB_EPA_FIFO_CFG + 3, 1);
}

int rtlsdr_read_sync(rtlsdr_dev_t *dev, void *buf, int len, int *n_read)
{
	if (!dev)
		return -1;

#ifdef _WIN32
	if (dev->use_wine_usbfs)
		return wine_usbfs_bulk_transfer(dev->wine_fd, 0x81, (unsigned char *)buf, len, n_read, BULK_TIMEOUT);
#endif

	return libusb_bulk_transfer(dev->devh, 0x81, buf, len, n_read, BULK_TIMEOUT);
}

static void LIBUSB_CALL _libusb_callback(struct libusb_transfer *xfer)
{
	rtlsdr_dev_t *dev = (rtlsdr_dev_t *)xfer->user_data;

	if (LIBUSB_TRANSFER_COMPLETED == xfer->status) {
#ifdef __HAIKU__
		if (RTLSDR_CANCELING == dev->async_status) {
			dev->xfer_inflight--;
			return;
		}
#endif
		if (dev->cb)
			dev->cb(xfer->buffer, xfer->actual_length, dev->cb_ctx);

#ifdef __HAIKU__
		if (RTLSDR_CANCELING == dev->async_status) {
			dev->xfer_inflight--;
			return;
		}
		if (libusb_submit_transfer(xfer) < 0)
			dev->xfer_inflight--;
#else
		libusb_submit_transfer(xfer); /* resubmit transfer */
#endif
		dev->xfer_errors = 0;
	} else {
#ifdef __HAIKU__
		dev->xfer_inflight--;
#endif
		if (LIBUSB_TRANSFER_CANCELLED != xfer->status) {
#ifndef _WIN32
			if (LIBUSB_TRANSFER_ERROR == xfer->status)
				dev->xfer_errors++;

			if (dev->xfer_errors >= dev->xfer_buf_num ||
			    LIBUSB_TRANSFER_NO_DEVICE == xfer->status) {
#endif
				dev->dev_lost = 1;
				fprintf(stderr, "cb transfer status: %d, "
					"canceling...\n", xfer->status);
#ifndef _WIN32
			}
#endif
		}
	}
}

int rtlsdr_wait_async(rtlsdr_dev_t *dev, rtlsdr_read_async_cb_t cb, void *ctx)
{
	return rtlsdr_read_async(dev, cb, ctx, 0, 0);
}

static int _rtlsdr_alloc_async_buffers(rtlsdr_dev_t *dev)
{
	unsigned int i;

	if (!dev)
		return -1;

	if (!dev->xfer) {
		dev->xfer = malloc(dev->xfer_buf_num *
				   sizeof(struct libusb_transfer *));
		if (!dev->xfer)
			return RTLSDR_NEG_ERR(ENOMEM);

		for(i = 0; i < dev->xfer_buf_num; ++i) {
			dev->xfer[i] = libusb_alloc_transfer(0);
			if (!dev->xfer[i]) {
				_rtlsdr_free_async_buffers(dev);
				return RTLSDR_NEG_ERR(ENOMEM);
			}
		}
	}

	if (dev->xfer_buf)
		return -2;

	dev->xfer_buf = malloc(dev->xfer_buf_num * sizeof(unsigned char *));
	if (!dev->xfer_buf)
		return RTLSDR_NEG_ERR(ENOMEM);
	memset(dev->xfer_buf, 0, dev->xfer_buf_num * sizeof(unsigned char *));
#if defined(ENABLE_ZEROCOPY) && defined (__linux__) && LIBUSB_API_VERSION >= 0x01000105
	fprintf(stderr, "Allocating %d zero-copy buffers\n", dev->xfer_buf_num);
 	dev->use_zerocopy = 1;
	for (i = 0; i < dev->xfer_buf_num; ++i) {
		dev->xfer_buf[i] = libusb_dev_mem_alloc(dev->devh, dev->xfer_buf_len);
 		if (dev->xfer_buf[i]) {
			/* Check if Kernel usbfs mmap() bug is present: if the
			 * mapping is correct, the buffers point to memory that
			 * was memset to 0 by the Kernel, otherwise, they point
			 * to random memory. We check if the buffers are zeroed
			 * and otherwise fall back to buffers in userspace.
			 */
			if (dev->xfer_buf[i][0] || memcmp(dev->xfer_buf[i],
							  dev->xfer_buf[i] + 1,
							  dev->xfer_buf_len - 1)) {
				fprintf(stderr, "Detected Kernel usbfs mmap() "
						"bug, falling back to buffers "
						"in userspace\n");
				dev->use_zerocopy = 0;
				break;
			}
		} else {
			fprintf(stderr, "Failed to allocate zero-copy "
					"buffer for transfer %d\nFalling "
					"back to buffers in userspace\n", i);
 			dev->use_zerocopy = 0;
			break;
		}
	}
 	/* zero-copy buffer allocation failed (partially or completely)
	 * we need to free the buffers again if already allocated */
	if (!dev->use_zerocopy) {
		for (i = 0; i < dev->xfer_buf_num; ++i) {
			if (dev->xfer_buf[i])
				libusb_dev_mem_free(dev->devh,
						    dev->xfer_buf[i],
						    dev->xfer_buf_len);
		}
	}
#endif
 	/* no zero-copy available, allocate buffers in userspace */
	if (!dev->use_zerocopy) {
		for (i = 0; i < dev->xfer_buf_num; ++i) {
			dev->xfer_buf[i] = malloc(dev->xfer_buf_len);

			if (!dev->xfer_buf[i]) {
				_rtlsdr_free_async_buffers(dev);
				return RTLSDR_NEG_ERR(ENOMEM);
			}
		}
	}

	return 0;
}

static int _rtlsdr_free_async_buffers(rtlsdr_dev_t *dev)
{
	unsigned int i;

	if (!dev)
		return -1;

	if (dev->xfer) {
		for(i = 0; i < dev->xfer_buf_num; ++i) {
			if (dev->xfer[i]) {
				libusb_free_transfer(dev->xfer[i]);
			}
		}

		free(dev->xfer);
		dev->xfer = NULL;
	}

	if (dev->xfer_buf) {
		for (i = 0; i < dev->xfer_buf_num; ++i) {
			if (dev->xfer_buf[i]) {
				if (dev->use_zerocopy) {
#if defined (__linux__) && LIBUSB_API_VERSION >= 0x01000105
					libusb_dev_mem_free(dev->devh,
							    dev->xfer_buf[i],
							    dev->xfer_buf_len);
#endif
				} else {
					free(dev->xfer_buf[i]);
				}
			}
		}

		free(dev->xfer_buf);
		dev->xfer_buf = NULL;
	}

	return 0;
}

int rtlsdr_read_async(rtlsdr_dev_t *dev, rtlsdr_read_async_cb_t cb, void *ctx,
			  uint32_t buf_num, uint32_t buf_len)
{
	unsigned int i;
	int r = 0;
	struct timeval tv = { 1, 0 };
#ifdef __HAIKU__
	int drain_idle = 0;
	int prev_inflight = 0;
	struct timeval drain_tv = { 0, 200000 };
#else
	struct timeval zerotv = { 0, 0 };
#endif
	enum rtlsdr_async_status next_status = RTLSDR_INACTIVE;

	if (!dev)
		return -1;

#ifdef _WIN32
	if (dev->use_wine_usbfs)
		return wine_usbfs_read_async(dev->wine_fd, cb, ctx, buf_num, buf_len,
		                            (int *)&dev->async_status, &dev->async_cancel,
		                            &dev->dev_lost);
#endif

	if (RTLSDR_INACTIVE != dev->async_status)
		return -2;

	dev->async_status = RTLSDR_RUNNING;
	dev->async_cancel = 0;

	dev->cb = cb;
	dev->cb_ctx = ctx;

	if (buf_num > 0)
		dev->xfer_buf_num = buf_num;
	else
		dev->xfer_buf_num = DEFAULT_BUF_NUMBER;

	if (buf_len > 0 && buf_len % 512 == 0) /* len must be multiple of 512 */
		dev->xfer_buf_len = buf_len;
	else
		dev->xfer_buf_len = DEFAULT_BUF_LENGTH;

	r = _rtlsdr_alloc_async_buffers(dev);
	if (r < 0) {
		dev->async_status = RTLSDR_INACTIVE;
		return r;
	}

#ifdef __HAIKU__
	dev->xfer_inflight = 0;
#endif
	for(i = 0; i < dev->xfer_buf_num; ++i) {
		libusb_fill_bulk_transfer(dev->xfer[i],
					  dev->devh,
					  0x81,
					  dev->xfer_buf[i],
					  dev->xfer_buf_len,
					  _libusb_callback,
					  (void *)dev,
					  BULK_TIMEOUT);

		r = libusb_submit_transfer(dev->xfer[i]);
		if (r < 0) {
			fprintf(stderr, "Failed to submit transfer %i\n"
					"Please increase your allowed " 
					"usbfs buffer size with the "
					"following command:\n"
					"echo 0 > /sys/module/usbcore"
					"/parameters/usbfs_memory_mb\n", i);
			dev->async_status = RTLSDR_CANCELING;
			break;
		}
#ifdef __HAIKU__
		dev->xfer_inflight++;
#endif
	}

	while (RTLSDR_INACTIVE != dev->async_status) {
#ifdef __HAIKU__
		if (RTLSDR_CANCELING == dev->async_status) {
			prev_inflight = dev->xfer_inflight;
			r = libusb_handle_events_timeout_completed(dev->ctx,
								   &drain_tv,
								   NULL);
		} else {
			r = libusb_handle_events_timeout_completed(dev->ctx, &tv,
								   &dev->async_cancel);
		}
#else
		r = libusb_handle_events_timeout_completed(dev->ctx, &tv,
							   &dev->async_cancel);
#endif
		if (r < 0) {
			/*fprintf(stderr, "handle_events returned: %d\n", r);*/
			if (r == LIBUSB_ERROR_INTERRUPTED) /* stray signal */
				continue;
			break;
		}

		/* Check if device was lost due to transfer errors */
		if (dev->dev_lost && RTLSDR_RUNNING == dev->async_status) {
			dev->async_status = RTLSDR_CANCELING;
		}

		if (RTLSDR_CANCELING == dev->async_status) {
			next_status = RTLSDR_INACTIVE;

			if (!dev->xfer)
				break;

#ifdef __HAIKU__
			/* Drain in-flight transfers without libusb_cancel_transfer() */
			if (dev->dev_lost || dev->xfer_inflight <= 0) {
				next_status = RTLSDR_INACTIVE;
				break;
			}
			if (dev->xfer_inflight < prev_inflight) {
				drain_idle = 0;
			} else if (++drain_idle >= 25) { /* 5s without progress (?) */
				dev->dev_lost = 1;
				next_status = RTLSDR_INACTIVE;
				break;
			}
			next_status = RTLSDR_CANCELING;
#else
			for(i = 0; i < dev->xfer_buf_num; ++i) {
				if (!dev->xfer[i])
					continue;

				if (LIBUSB_TRANSFER_CANCELLED !=
						dev->xfer[i]->status) {
					r = libusb_cancel_transfer(dev->xfer[i]);
					/* handle events after canceling
					 * to allow transfer status to
					 * propagate */
#if defined(_WIN32)
					Sleep(1);
#endif
					libusb_handle_events_timeout_completed(dev->ctx,
									       &zerotv, NULL);
					if (r < 0)
						continue;

					next_status = RTLSDR_CANCELING;
				}
			}

			if (dev->dev_lost || RTLSDR_INACTIVE == next_status) {
				/* handle any events that still need to
				 * be handled before exiting after we
				 * just cancelled all transfers */
				libusb_handle_events_timeout_completed(dev->ctx,
								       &zerotv, NULL);
				break;
			}
#endif
		}
	}

	_rtlsdr_free_async_buffers(dev);

	dev->async_status = next_status;

	if (dev->dev_lost)
		return -1;

	return r;
}

int rtlsdr_cancel_async(rtlsdr_dev_t *dev)
{
	if (!dev)
		return -1;

#ifdef _WIN32
	if (dev->use_wine_usbfs) {
		dev->async_cancel = 1;
		dev->async_status = RTLSDR_CANCELING;
		return wine_usbfs_cancel_async(dev->wine_fd);
	}
#endif

	/* if streaming, try to cancel gracefully */
	if (RTLSDR_RUNNING == dev->async_status) {
		dev->async_status = RTLSDR_CANCELING;
		dev->async_cancel = 1;
		return 0;
	}

	/* if called while in pending state, change the state forcefully */
#if 0
	if (RTLSDR_INACTIVE != dev->async_status) {
		dev->async_status = RTLSDR_INACTIVE;
		return 0;
	}
#endif
	return -2;
}

uint32_t rtlsdr_get_tuner_clock(void *dev)
{
	uint32_t tuner_freq;

	if (!dev)
		return 0;

	/* read corrected clock value */
	if (rtlsdr_get_xtal_freq((rtlsdr_dev_t *)dev, NULL, &tuner_freq))
		return 0;

	return tuner_freq;
}

int rtlsdr_i2c_write_fn(void *dev, uint8_t addr, uint8_t *buf, int len)
{
	int r;
	int retries = 2;
	if (!dev)
		return -1;
	do {
		r = rtlsdr_i2c_write(((rtlsdr_dev_t *)dev), addr, buf, len);
		if (r >= 0)
		    return r;
		rtlsdr_set_i2c_repeater(dev, 2);
		retries--;
	} while (retries > 0);
	return -1;
}

int rtlsdr_i2c_read_fn(void *dev, uint8_t addr, uint8_t *buf, int len)
{
	int r;
	int retries = 2;
	if (!dev)
		return -1;
	do {
		r = rtlsdr_i2c_read(((rtlsdr_dev_t *)dev), addr, buf, len);
		if (r >= 0)
		    return r;
		rtlsdr_set_i2c_repeater(dev, 2);
		retries--;
	} while (retries > 0);
	return -1;
}

int rtlsdr_set_bias_tee_gpio(rtlsdr_dev_t *dev, int gpio, int on)
{
	int r;

	if (!dev)
		return -1;
	if (gpio < 0 || gpio > 7)
		return RTLSDR_NEG_ERR(EINVAL);

	rtlsdr_ctrl_lock(dev);
	r = rtlsdr_set_gpio_output(dev, (uint8_t)gpio);
	if (r >= 0)
		r = rtlsdr_set_gpio_bit(dev, (uint8_t)gpio, on);
	rtlsdr_ctrl_unlock(dev);

	return r;
}

int rtlsdr_set_bias_tee(rtlsdr_dev_t *dev, int on)
{
	if (!dev)
		return -1;

	return rtlsdr_set_bias_tee_gpio(dev, dev->biast_gpio_pin_no, on);
}

struct rtl28xxu_reg_val_mask {
	int block;
	uint16_t reg;
	uint8_t val;
	uint8_t mask;
};

static int rtlsdr_read_regs(rtlsdr_dev_t *dev, uint8_t block, uint16_t addr, uint8_t *data, uint8_t len)
{
	int r;
	uint16_t index;

	if (!dev)
		return -1;

	index = (block << 8);
	if (block == IRB) index = (SYSB << 8) | 0x01;

	r = rtlsdr_ctrl_transfer(dev, CTRL_IN, 0, addr, index, data, len, CTRL_TIMEOUT);

	if (r < 0)
		fprintf(stderr, "%s failed with %d\n", __FUNCTION__, r);

	return r;
}

static int rtlsdr_write_reg_mask(rtlsdr_dev_t *d, int block, uint16_t reg, uint8_t val,
		uint8_t mask)
{
	uint8_t tmp;

	/* no need for read if whole reg is written */
	if (mask != 0xff) {
		tmp = rtlsdr_read_reg(d, block, reg, 1);

		val &= mask;
		tmp &= ~mask;
		val |= tmp;
	}

	return rtlsdr_write_reg(d, block, reg, (uint16_t)val, 1);
}

#define ARRAY_SIZE(x) (sizeof(x) / sizeof((x)[0]))

int rtlsdr_ir_query(rtlsdr_dev_t *d, uint8_t *buf, size_t buf_len)
{
	int ret = -1;
	size_t i, len;
	uint8_t rx_if, rx_bc;
	static const struct rtl28xxu_reg_val_mask refresh_tab[] = {
		{IRB, IR_RX_IF,			   0x03, 0xff},
		{IRB, IR_RX_BUF_CTRL,		 0x80, 0xff},
		{IRB, IR_RX_CTRL,			 0x80, 0xff},
	};

	if (!d || !buf || buf_len == 0)
		return -1;

	/* init remote controller */
	if (!d->rc_active) {
		/*
		 * System registers (SYSB) and USB registers (USBB):
		 * DEMOD_CTL_1: un-gate CIR clock and disable demod IR override.
		 * USB_CTRL: enable IR clock in USB controller.
		 * GPD/GPOE/GPO: configure GPIO3 as output and drive HIGH to power IR receiver.
		 * IRB registers: CIR peripheral settings.
		 */
		static const struct rtl28xxu_reg_val_mask init_tab[] = {
			{SYSB, DEMOD_CTL_1,		 0x00, 0x04},
			{SYSB, DEMOD_CTL_1,		 0x00, 0x08},
			{USBB, USB_CTRL,		  0x20, 0x20},
			{SYSB, GPD,			   0x00, 0x08},
			{SYSB, GPOE,			  0x08, 0x08},
			{SYSB, GPO,			   0x08, 0x08},
			{IRB, IR_MAX_DURATION0,	   0xd0, 0xff},
			{IRB, IR_MAX_DURATION1,	   0x07, 0xff},
			{IRB, IR_IDLE_LEN0,		   0xc0, 0xff},
			{IRB, IR_IDLE_LEN1,		   0x00, 0xff},
			{IRB, IR_GLITCH_LEN,		  0x03, 0xff},
			{IRB, IR_RX_CLK,			  0x09, 0xff},
			{IRB, IR_RX_CFG,			  0x1c, 0xff},
			{IRB, IR_MAX_H_TOL_LEN,	   0x1e, 0xff},
			{IRB, IR_MAX_L_TOL_LEN,	   0x1e, 0xff},
			{IRB, IR_RX_CTRL,			 0x80, 0xff},
		};

		for (i = 0; i < ARRAY_SIZE(init_tab); i++) {
			ret = rtlsdr_write_reg_mask(d, init_tab[i].block, init_tab[i].reg,
					init_tab[i].val, init_tab[i].mask);
			if (ret < 0) {
				fprintf(stderr, "write %lu reg %d %.4x %.2x %.2x failed\n", (unsigned long)i, init_tab[i].block,
						init_tab[i].reg, init_tab[i].val, init_tab[i].mask);
				goto err;
			}
		}

		d->rc_active = 1;
	}

	rx_if = (uint8_t)rtlsdr_read_reg(d, IRB, IR_RX_IF, 1);

	if (rx_if != 0x83) {
		if (rx_if != 0 && rx_if != 0x82 && rx_if != 0x81) {
			fprintf(stderr, "read IR_RX_IF unexpected: %.2x\n", rx_if);
		}
		return 0;
	}

	rx_bc = (uint8_t)rtlsdr_read_reg(d, IRB, IR_RX_BC, 1);
	len = rx_bc;

	if (len == 0) {
		/* False alarm or empty packet, refresh hardware */
		for (i = 0; i < ARRAY_SIZE(refresh_tab); i++) {
			rtlsdr_write_reg_mask(d, refresh_tab[i].block, refresh_tab[i].reg,
					refresh_tab[i].val, refresh_tab[i].mask);
		}
		return 0;
	}

	if (len > buf_len) {
		/* Buffer too small: flush hardware FIFO so it doesn't deadlock */
		for (i = 0; i < ARRAY_SIZE(refresh_tab); i++) {
			rtlsdr_write_reg_mask(d, refresh_tab[i].block, refresh_tab[i].reg,
					refresh_tab[i].val, refresh_tab[i].mask);
		}
		return -2;
	}

	/* read raw code from hw */
	ret = rtlsdr_read_regs(d, IRB, IR_RX_BUF, buf, (uint8_t)len);
	if (ret < 0)
		goto err;

	/* let hw receive new code */
	for (i = 0; i < ARRAY_SIZE(refresh_tab); i++) {
		ret = rtlsdr_write_reg_mask(d, refresh_tab[i].block, refresh_tab[i].reg,
				refresh_tab[i].val, refresh_tab[i].mask);
		if (ret < 0)
			goto err;
	}

	return (int)len;

err:
	fprintf(stderr, "%s failed: %d\n", __FUNCTION__, ret);
	return ret;
}

