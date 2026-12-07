/*
 * usbc_sense: USB-C source current rating from CC1/CC2. API in usbc_sense.h.
 * Channels from devicetree `zephyr,user` io-channels "cc1" (PA5, ADC IN5) and "cc2" (PA6, IN6).
 *
 * Only the CC wire facing the source carries Rp (the other is open, or Ra in an e-marked cable),
 * so the higher of the two is the one that counts.
 */
#include <zephyr/kernel.h>
#include <zephyr/drivers/adc.h>
#include <zephyr/sys/util.h>
#include "usbc_sense.h"

/* Sink-side thresholds on Rd from the USB Type-C spec (vRd-Connect / vRd-USB / vRd-1.5 / vRd-3.0) */
#define CC_CONNECT_MV 200    /* below → no source pull-up seen */
#define CC_1A5_MV     660    /* 0.66 V and up → 1.5 A */
#define CC_3A0_MV     1230   /* 1.23 V and up → 3.0 A */

/* Thresholds compared in raw counts, converted at compile time: count = mV * 4096 / vref.
 * Avoids adc_raw_to_millivolts_dt(), which pulls in a 64-bit divide (~0.4 KB) on the M0+.
 * Rounded up so `raw >= count` matches the old `mV >= threshold` test exactly
 * (old: mV = raw * vref >> 12, truncated). vref comes from the devicetree (adc1 vref-mv). */
#define CC_VREF_MV    DT_PROP(DT_IO_CHANNELS_CTLR_BY_NAME(DT_PATH(zephyr_user), cc1), vref_mv)
#define CC_FULL_SCALE 4096   /* 12-bit, zephyr,resolution of channels 5/6 */
#define CC_MV_TO_RAW(mv) (((mv) * CC_FULL_SCALE + CC_VREF_MV - 1) / CC_VREF_MV)

#define CC_CONNECT_RAW CC_MV_TO_RAW(CC_CONNECT_MV)   /* 249 @ 3300 mV */
#define CC_1A5_RAW     CC_MV_TO_RAW(CC_1A5_MV)       /* 820 */
#define CC_3A0_RAW     CC_MV_TO_RAW(CC_3A0_MV)       /* 1527 */

static const struct adc_dt_spec cc[] = {
	ADC_DT_SPEC_GET_BY_NAME(DT_PATH(zephyr_user), cc1),
	ADC_DT_SPEC_GET_BY_NAME(DT_PATH(zephyr_user), cc2),
};
BUILD_ASSERT(DT_PROP(DT_CHILD(DT_IO_CHANNELS_CTLR_BY_NAME(DT_PATH(zephyr_user), cc1), channel_5),
		     zephyr_resolution) == 12, "CC_FULL_SCALE assumes 12-bit CC channels");

/* One ADC read, raw counts; <0 on error. CC is a steady DC level, so no averaging. */
static int cc_raw(const struct adc_dt_spec *ch)
{
	int16_t raw;
	struct adc_sequence seq = { .buffer = &raw, .buffer_size = sizeof(raw) };

	adc_sequence_init_dt(ch, &seq);
	if (adc_read_dt(ch, &seq)) {
		return -EIO;
	}
	return raw;
}

int usbc_init(void)
{
	for (size_t i = 0; i < ARRAY_SIZE(cc); i++) {
		if (!adc_is_ready_dt(&cc[i]) || adc_channel_setup_dt(&cc[i])) {
			return -ENODEV;
		}
	}
	return 0;
}

int usbc_max_ma(void)
{
	int cc1 = cc_raw(&cc[0]);
	int cc2 = cc_raw(&cc[1]);

	if (cc1 < 0 || cc2 < 0) {
		return -EIO;
	}
	int v = MAX(cc1, cc2);

	if (v >= CC_3A0_RAW) {
		return 3000;
	}
	if (v >= CC_1A5_RAW) {
		return 1500;
	}
	if (v >= CC_CONNECT_RAW) {
		return 500;
	}
	return 0;
}
