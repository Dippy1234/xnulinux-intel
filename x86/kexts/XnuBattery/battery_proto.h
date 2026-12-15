// SPDX-License-Identifier: GPL-2.0-only OR APSL-2.0
#ifndef XNULINUX_BATTERY_PROTO_H
#define XNULINUX_BATTERY_PROTO_H

#include <stdint.h>

#define XBAT_CHAN  0
#define XBAT_MAGIC 0x54414258u /* "XBAT" */

#define XBAT_AC_ONLINE     (1u << 0)
#define XBAT_BATT_PRESENT  (1u << 1)
#define XBAT_CHARGING      (1u << 2)
#define XBAT_FULLY_CHARGED (1u << 3)

struct xbat_state {
	uint32_t magic;
	uint32_t flags;
	uint32_t pct;
	uint32_t current_mah;
	uint32_t max_mah;
	uint32_t design_mah;
	uint32_t voltage_mv;
	int32_t  amperage_ma;
	int32_t  time_min;
	uint32_t cycle_count;
	char     mfg[16];
	char     model[16];
	char     serial[24];
};

#endif
