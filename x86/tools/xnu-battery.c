// SPDX-License-Identifier: GPL-2.0-only
/*
 * xnu-battery: feeds Linux /sys/class/power_supply (AC & battery) to XnuBattery
 * over /dev/xnu-chan0 while XNU runs.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "../kexts/XnuBattery/battery_proto.h"

#define CHAN_DEV "/dev/xnu-chan0"
#define PS_DIR   "/sys/class/power_supply"

static volatile sig_atomic_t stop;
static void on_sig(int s) { (void)s; stop = 1; }

static int read_str(const char *dir, const char *file, char *buf, size_t len)
{
	char path[512];
	int fd;
	ssize_t n;

	snprintf(path, sizeof(path), "%s/%s", dir, file);
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	n = read(fd, buf, len - 1);
	close(fd);
	if (n <= 0)
		return -1;
	buf[n] = '\0';
	while (n > 0 && (buf[n - 1] == '\n' || buf[n - 1] == '\r' || buf[n - 1] == ' '))
		buf[--n] = '\0';
	return 0;
}

static long long read_ll(const char *dir, const char *file, long long def)
{
	char buf[64];

	if (read_str(dir, file, buf, sizeof(buf)))
		return def;
	return strtoll(buf, NULL, 10);
}

static void read_power_supply(struct xbat_state *out)
{
	DIR *d = opendir(PS_DIR);
	struct dirent *e;
	int found_ac = 0, ac_online = 0;
	int found_bat = 0;

	memset(out, 0, sizeof(*out));
	out->magic = XBAT_MAGIC;
	out->time_min = -1;

	while (d && (e = readdir(d))) {
		char dir[512], type[32];

		if (e->d_name[0] == '.')
			continue;
		snprintf(dir, sizeof(dir), "%s/%s", PS_DIR, e->d_name);
		if (read_str(dir, "type", type, sizeof(type)))
			continue;

		if (!strcmp(type, "Mains") || !strcmp(type, "USB")) {
			found_ac = 1;
			if (read_ll(dir, "online", 0) > 0)
				ac_online = 1;
		} else if (!strcmp(type, "Battery") && !found_bat) {
			char status[32] = "";
			long long present = read_ll(dir, "present", 1);
			long long cap = read_ll(dir, "capacity", -1);
			long long vnow = read_ll(dir, "voltage_now", 0);
			long long vdesign = read_ll(dir, "voltage_min_design", 15000000);
			long long cnow = read_ll(dir, "charge_now", -1);
			long long cfull = read_ll(dir, "charge_full", -1);
			long long cdesign = read_ll(dir, "charge_full_design", -1);
			long long inow = read_ll(dir, "current_now", -1);
			long long cycles = read_ll(dir, "cycle_count", 0);

			if (!present)
				continue;
			found_bat = 1;
			out->flags |= XBAT_BATT_PRESENT;
			read_str(dir, "status", status, sizeof(status));

			/* Fallback to energy_* (µWh / µW) if charge_* (µAh / µA) are absent */
			if (cfull < 0 || cnow < 0) {
				long long enow = read_ll(dir, "energy_now", -1);
				long long efull = read_ll(dir, "energy_full", -1);
				long long edesign = read_ll(dir, "energy_full_design", -1);
				long long pnow = read_ll(dir, "power_now", -1);
				long long vref = vnow > 0 ? vnow : vdesign;
				if (vref > 0) {
					if (enow >= 0) cnow = enow * 1000000LL / vref;
					if (efull >= 0) cfull = efull * 1000000LL / vref;
					if (edesign >= 0) cdesign = edesign * 1000000LL / vref;
					if (pnow >= 0 && inow < 0) inow = pnow * 1000000LL / vref;
				}
			}

			out->voltage_mv = (uint32_t)((vnow > 0 ? vnow : vdesign) / 1000);
			out->max_mah = cfull > 0 ? (uint32_t)(cfull / 1000) : 100;
			out->design_mah = cdesign > 0 ? (uint32_t)(cdesign / 1000) : out->max_mah;
			out->current_mah = cnow >= 0 ? (uint32_t)(cnow / 1000) :
					   (cap >= 0 ? (uint32_t)(out->max_mah * (uint64_t)cap / 100) : out->max_mah);
			if (out->current_mah > out->max_mah && out->max_mah > 0)
				out->current_mah = out->max_mah;
			out->pct = cap >= 0 && cap <= 100 ? (uint32_t)cap :
				   (out->max_mah ? (uint32_t)((uint64_t)out->current_mah * 100 / out->max_mah) : 100);
			out->cycle_count = cycles > 0 ? (uint32_t)cycles : 0;

			if (!strcasecmp(status, "Charging")) {
				out->flags |= XBAT_CHARGING;
				long long ma = inow >= 0 ? llabs(inow) / 1000 : 0;
				out->amperage_ma = (int32_t)ma;
				if (ma > 0 && out->max_mah > out->current_mah)
					out->time_min = (int32_t)((uint64_t)(out->max_mah - out->current_mah) * 60 / (uint64_t)ma);
			} else if (!strcasecmp(status, "Discharging")) {
				long long ma = inow >= 0 ? llabs(inow) / 1000 : 0;
				out->amperage_ma = -(int32_t)ma;
				if (ma > 0)
					out->time_min = (int32_t)((uint64_t)out->current_mah * 60 / (uint64_t)ma);
			} else if (!strcasecmp(status, "Full") || out->pct >= 100) {
				out->flags |= XBAT_FULLY_CHARGED;
				out->amperage_ma = 0;
				out->time_min = 0;
			}

			read_str(dir, "manufacturer", out->mfg, sizeof(out->mfg));
			read_str(dir, "model_name", out->model, sizeof(out->model));
			read_str(dir, "serial_number", out->serial, sizeof(out->serial));
		}
	}
	if (d)
		closedir(d);

	if (ac_online || !found_ac || (!found_bat && !found_ac))
		out->flags |= XBAT_AC_ONLINE;
	if (!found_bat) {
		out->pct = 100;
		out->current_mah = 100;
		out->max_mah = 100;
		out->design_mah = 100;
		out->voltage_mv = 15000;
		snprintf(out->mfg, sizeof(out->mfg), "xnulinux");
	}
}

int main(void)
{
	int fd = -1;
	struct xbat_state prev = {}, cur;
	int have_prev = 0;
	int ticks = 0;

	signal(SIGINT, on_sig);
	signal(SIGTERM, on_sig);
	signal(SIGHUP, on_sig);

	for (int i = 0; i < 60 && !stop; i++) {
		fd = open(CHAN_DEV, O_WRONLY | O_CLOEXEC);
		if (fd >= 0 || errno != ENOENT)
			break;
		usleep(250000);
	}
	if (fd < 0) {
		perror("xnu-battery: open " CHAN_DEV);
		return 1;
	}

	while (!stop) {
		read_power_supply(&cur);
		/* Send whenever anything changes, or every 10s so late kext start picks it up cleanly */
		if (!have_prev || memcmp(&cur, &prev, sizeof(cur)) != 0 || (ticks % 10) == 0) {
			ssize_t w = write(fd, &cur, sizeof(cur));
			if (w < 0) {
				if (errno == ENODEV || errno == EPIPE)
					break;
			} else if ((size_t)w == sizeof(cur)) {
				prev = cur;
				have_prev = 1;
			}
		}
		ticks++;
		sleep(1);
	}

	close(fd);
	return 0;
}
