// SPDX-License-Identifier: GPL-2.0-only
/*
 * xnu86-screen: the hosted macOS on the laptop's own screen, with its keyboard and touchpad.
 *
 * Run as root while XNU runs (x86/xnu86 with fb=): it moves to a free virtual terminal (as Ctrl+Alt+F3 would; GNOME
 * gives up the screen there), takes the DRM device that drives the built-in panel, and copies XNU's framebuffer
 * (/dev/xnu86-fb) to the panel FPS times a second. It takes the keyboards, mice and touchpads too (EVIOCGRAB: Linux
 * sees none of their input meanwhile) and turns their events into HID reports for XnuHID (/dev/xnu86-input).
 *
 * Ctrl+Alt+Backspace gives everything back and returns to the terminal it came from; so does the end of XNU's run
 * (the module's devices then fail with ENODEV), -t's time limit, and SIGINT or SIGTERM.
 *
 * Keys go as a Mac keyboard has them: Alt is Command and the Windows key is Option (the keys next to the space bar
 * are Command on a Mac). The touchpad: one finger moves the pointer, two scroll, pressing it clicks, pressing it with
 * two fingers on it is a right click, and so are a tap and a two-finger tap. Its fingers go to macOS too: once Apple's
 * trackpad driver is up there (through VoodooInput), it has those, with macOS's gestures and its own settings, and
 * XnuHID leaves out the pointer made of them here. -m: the pointer only.
 *
 *   cc -O3 -march=native -Wall -pthread -o xnu86-screen xnu86-screen.c        (needs only the kernel's headers)
 *   sudo ./xnu86-screen [-f FPS] [-t SECONDS] [-c /dev/dri/cardN] [-m]
 */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>
#include <drm/drm.h>
#include <drm/drm_mode.h>
#include <linux/input.h>
#include <linux/kd.h>
#include <linux/vt.h>

#define FB_DEV "/dev/xnu86-fb"
#define IN_DEV "/dev/xnu86-input"
#define FB_PARAM "/sys/module/xnu86/parameters/fb"
#define MAX_IN 32
#define MAX_FINGERS 10

static volatile sig_atomic_t stop;
static int in_wake_fd = -1;
static void wake_input(void)
{
	if (in_wake_fd >= 0) {
		uint64_t v = 1;
		ssize_t r = write(in_wake_fd, &v, sizeof(v));
		(void)r;
	}
}
static void on_signal(int sig) { (void)sig; stop = 1; wake_input(); }

/* ---- the panel ---- */

static int drm = -1;
static uint32_t crtc_id, conn_id, fb_ids[2], dumb_handles[2];
static struct drm_mode_modeinfo mode;
static struct drm_mode_crtc saved_crtc;
static uint8_t *scans[2];
static uint8_t *scan;
static uint32_t scan_pitch;
static uint64_t scan_size;
static int n_drm_bufs = 1, front_buf = 0, page_flip_ok = 1, flip_pending = 0;

static void wait_flip(int timeout_ms)
{
	while (flip_pending) {
		struct pollfd p = { .fd = drm, .events = POLLIN };
		int r = poll(&p, 1, timeout_ms);
		if (r <= 0) {
			flip_pending = 0;
			break;
		}
		if (p.revents & POLLIN) {
			uint8_t evbuf[1024];
			ssize_t n = read(drm, evbuf, sizeof(evbuf));
			ssize_t off = 0;
			while (n > 0 && off + (ssize_t)sizeof(struct drm_event) <= n) {
				struct drm_event *ev = (struct drm_event *)(evbuf + off);
				if (ev->type == DRM_EVENT_FLIP_COMPLETE)
					flip_pending = 0;
				if (!ev->length)
					break;
				off += ev->length;
			}
		}
	}
}

static int connector_ok(int fd, uint32_t id, struct drm_mode_modeinfo *m, uint32_t *encoder, uint32_t *type)
{
	struct drm_mode_get_connector c = { .connector_id = id };
	struct drm_mode_modeinfo *modes;
	uint32_t *encs;
	int ok = 0;

	if (ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &c) || c.connection != 1 || c.count_modes == 0)
		return 0;
	modes = calloc(c.count_modes, sizeof(*modes));
	encs = calloc(c.count_encoders ? c.count_encoders : 1, sizeof(*encs));
	c.modes_ptr = (uintptr_t)modes;
	c.encoders_ptr = (uintptr_t)encs;
	c.count_props = 0;
	if (!ioctl(fd, DRM_IOCTL_MODE_GETCONNECTOR, &c) && c.count_modes) {
		*m = modes[0];
		for (uint32_t i = 0; i < c.count_modes; i++)
			if (modes[i].type & DRM_MODE_TYPE_PREFERRED) {
				*m = modes[i];
				break;
			}
		*encoder = c.encoder_id ? c.encoder_id : (c.count_encoders ? encs[0] : 0);
		*type = c.connector_type;
		ok = 1;
	}
	free(modes);
	free(encs);
	return ok;
}

/* the card and connector of the built-in panel (eDP, else LVDS, else any connected one) */
static int find_panel(const char *want)
{
	int best_rank = -1;

	for (int n = 0; n < 16; n++) {
		char path[300];
		struct drm_mode_card_res r = { 0 };
		uint32_t *conns, *crtcs;
		int fd;

		snprintf(path, sizeof(path), "/dev/dri/card%d", n);
		if (want && strcmp(want, path))
			continue;
		fd = open(path, O_RDWR | O_CLOEXEC);
		if (fd < 0)
			continue;
		if (ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &r) || !r.count_connectors || !r.count_crtcs) {
			close(fd);
			continue;
		}
		conns = calloc(r.count_connectors, sizeof(*conns));
		crtcs = calloc(r.count_crtcs, sizeof(*crtcs));
		r.connector_id_ptr = (uintptr_t)conns;
		r.crtc_id_ptr = (uintptr_t)crtcs;
		r.count_fbs = r.count_encoders = 0;
		if (!ioctl(fd, DRM_IOCTL_MODE_GETRESOURCES, &r)) {
			for (uint32_t i = 0; i < r.count_connectors; i++) {
				struct drm_mode_modeinfo m;
				uint32_t enc_id = 0, type = 0, crtc = 0;
				int rank;

				if (!connector_ok(fd, conns[i], &m, &enc_id, &type))
					continue;
				rank = type == DRM_MODE_CONNECTOR_eDP ? 3 : type == DRM_MODE_CONNECTOR_LVDS ? 2 : 1;
				if (rank <= best_rank)
					continue;
				if (enc_id) {
					struct drm_mode_get_encoder e = { .encoder_id = enc_id };

					if (!ioctl(fd, DRM_IOCTL_MODE_GETENCODER, &e)) {
						crtc = e.crtc_id;
						for (uint32_t k = 0; !crtc && k < r.count_crtcs; k++)
							if (e.possible_crtcs & (1u << k))
								crtc = crtcs[k];
					}
				}
				if (!crtc)
					continue;
				if (drm >= 0 && drm != fd)
					close(drm);
				drm = fd;
				conn_id = conns[i];
				crtc_id = crtc;
				mode = m;
				best_rank = rank;
				fprintf(stderr, "xnu86-screen: %s, connector %u (%s), %ux%u@%u\n", path, conn_id,
					rank == 3 ? "eDP" : rank == 2 ? "LVDS" : "external", m.hdisplay, m.vdisplay, m.vrefresh);
			}
		}
		free(conns);
		free(crtcs);
		if (drm != fd)
			close(fd);
	}
	return best_rank >= 0 ? 0 : -1;
}

static int panel_on(void)
{
	struct drm_mode_crtc set = { 0 };
	int tries;

	for (tries = 0; tries < 50 && ioctl(drm, DRM_IOCTL_SET_MASTER, 0); tries++)
		usleep(100000);		/* until the desktop has let go of it, after the switch of terminal */
	if (tries == 50) {
		perror("xnu86-screen: DRM_IOCTL_SET_MASTER");
		return -1;
	}
	saved_crtc.crtc_id = crtc_id;
	ioctl(drm, DRM_IOCTL_MODE_GETCRTC, &saved_crtc);
	n_drm_bufs = 0;
	for (int i = 0; i < 2; i++) {
		struct drm_mode_create_dumb c = { .width = mode.hdisplay, .height = mode.vdisplay, .bpp = 32 };
		struct drm_mode_fb_cmd f = { 0 };
		struct drm_mode_map_dumb md = { 0 };
		uint8_t *m;

		if (ioctl(drm, DRM_IOCTL_MODE_CREATE_DUMB, &c)) {
			if (i == 0) { perror("xnu86-screen: CREATE_DUMB"); return -1; }
			break;
		}
		dumb_handles[i] = c.handle;
		if (i == 0) {
			scan_pitch = c.pitch;
			scan_size = c.size;
		} else if (c.pitch != scan_pitch || c.size != scan_size) {
			struct drm_mode_destroy_dumb d = { .handle = c.handle };
			ioctl(drm, DRM_IOCTL_MODE_DESTROY_DUMB, &d);
			dumb_handles[i] = 0;
			break;
		}
		f.width = mode.hdisplay;
		f.height = mode.vdisplay;
		f.pitch = c.pitch;
		f.bpp = 32;
		f.depth = 24;
		f.handle = c.handle;
		if (ioctl(drm, DRM_IOCTL_MODE_ADDFB, &f)) {
			if (i == 0) { perror("xnu86-screen: ADDFB"); return -1; }
			break;
		}
		fb_ids[i] = f.fb_id;
		md.handle = c.handle;
		if (ioctl(drm, DRM_IOCTL_MODE_MAP_DUMB, &md)) {
			if (i == 0) { perror("xnu86-screen: MAP_DUMB"); return -1; }
			break;
		}
		m = mmap(NULL, scan_size, PROT_READ | PROT_WRITE, MAP_SHARED, drm, md.offset);
		if (m == MAP_FAILED) {
			if (i == 0) { perror("xnu86-screen: mmap"); return -1; }
			break;
		}
		memset(m, 0, scan_size);
		scans[i] = m;
		n_drm_bufs++;
	}
	front_buf = 0;
	scan = scans[0];
	page_flip_ok = n_drm_bufs > 1;
	set.crtc_id = crtc_id;
	set.fb_id = fb_ids[0];
	set.set_connectors_ptr = (uintptr_t)&conn_id;
	set.count_connectors = 1;
	set.mode = mode;
	set.mode_valid = 1;
	if (ioctl(drm, DRM_IOCTL_MODE_SETCRTC, &set)) {
		perror("xnu86-screen: SETCRTC");
		return -1;
	}
	return 0;
}

static void panel_off(void)
{
	if (drm < 0)
		return;
	wait_flip(50);
	if (saved_crtc.mode_valid && saved_crtc.fb_id) {
		saved_crtc.set_connectors_ptr = (uintptr_t)&conn_id;
		saved_crtc.count_connectors = 1;
		ioctl(drm, DRM_IOCTL_MODE_SETCRTC, &saved_crtc);
	}
	for (int i = 0; i < 2; i++) {
		if (scans[i]) {
			munmap(scans[i], scan_size);
			scans[i] = NULL;
		}
		if (fb_ids[i]) {
			ioctl(drm, DRM_IOCTL_MODE_RMFB, &fb_ids[i]);
			fb_ids[i] = 0;
		}
		if (dumb_handles[i]) {
			struct drm_mode_destroy_dumb d = { .handle = dumb_handles[i] };
			ioctl(drm, DRM_IOCTL_MODE_DESTROY_DUMB, &d);
			dumb_handles[i] = 0;
		}
	}
	ioctl(drm, DRM_IOCTL_DROP_MASTER, 0);
	close(drm);
	drm = -1;
}

/* XNU's framebuffer onto the panel, centred (or cut) if the sizes differ; -1 once XNU's run is over */
/*
 * XNU's framebuffer is read whole each frame into a copy (cur) and compared row by row with the last frame's (prev):
 * only the rows that changed are written to the panel's buffer (write-combined memory, slow to write) and reported to
 * the driver as damage (DIRTYFB clips), so a still screen with a moving pointer costs a few rows, not 14 MiB a frame.
 */
#define MAX_CLIPS 16
#define XNU86_FB_HDR_MAGIC 0x42444246u

struct xnu86_fb_hdr {
	uint32_t magic;
	uint32_t version;
	uint32_t slot_stride;
	uint32_t active_slot;
	uint32_t active_w;
	uint32_t active_h;
	uint64_t frame_seq;
};

static uint8_t *cur, *prevs[2], *prev, *fb_map;
static size_t fb_map_size, fb_slot_bytes;
static int have_prevs[2], have_prev, fb_map_tried;
static const struct xnu86_fb_hdr *fb_hdr;
static unsigned int frame_tick;

/*
 * macOS's screen drawn at half the panel's size (fb=1280x720 on a 2560x1440 panel) is shown at twice the size, each
 * pixel as four: a quarter of the pixels for WindowServer to draw in software, as a Retina Mac draws its "looks like"
 * size. Otherwise it is shown as it is, centred.
 */
static uint32_t scale = 1;

/*
 * A screen of another size than the panel (3200x1800 on 2560x1440: macOS's "looks like 1600x900" at twice the size) is
 * fitted to it by areas: each pixel of the panel is the mean of what it covers, at most MAX_COVER pixels each way.
 */
#define MAX_COVER 4
struct cover { uint32_t at; uint16_t n, w[MAX_COVER]; };	/* (w: of 256) */
static struct cover *cover_x, *cover_y;

static struct cover *covers(uint32_t from, uint32_t to)
{
	struct cover *c = calloc(to, sizeof(*c));

	for (uint32_t i = 0; c && i < to; i++) {
		uint64_t a = (uint64_t)i * from, b = a + from;	/* in 1/to pixels */
		unsigned int sum = 0, most = 0;

		c[i].at = a / to;
		for (uint64_t k = a / to; k * to < b && c[i].n < MAX_COVER; k++) {
			uint64_t l = k * to > a ? k * to : a, h = (k + 1) * to < b ? (k + 1) * to : b;

			c[i].w[c[i].n] = (h - l) * 256 / from;
			sum += c[i].w[c[i].n];
			if (c[i].w[c[i].n] > c[i].w[most])
				most = c[i].n;
			c[i].n++;
		}
		c[i].w[most] += 256 - sum;
	}
	return c;
}

#ifdef __AVX2__
#include <immintrin.h>
/* cover_x's weights as the vectors want them: of 65536, the two pixels' four channels */
static uint16_t cover_w[8192][8];
static int cover_taps;

static void covers_packed(uint32_t pw)
{
	cover_taps = 0;
	for (uint32_t x = 0; x < pw; x++) {
		if (cover_x[x].n > cover_taps)
			cover_taps = cover_x[x].n;
		for (int k = 0; k < 2; k++)
			for (int c = 0; c < 4; c++)
				cover_w[x][k * 4 + c] = cover_x[x].w[k] > 255 ? 65535 : cover_x[x].w[k] * 256;
	}
}
#endif

typedef uint32_t v4 __attribute__((vector_size(16)));

/* one row of the panel from the rows of the (copied) screen it covers */
static void smaller_row(const uint8_t *from, size_t row, const struct cover *cy, uint32_t w, uint32_t pw, uint32_t *to)
{
	static __thread uint16_t sum[8192 * 4 + 16];
	static __thread uint32_t line[8192];

	for (int k = 0; k < cy->n; k++) {
		const uint8_t *src = from + (size_t)(cy->at + k) * row;
		uint16_t f = cy->w[k];

		if (k == 0)
			for (uint32_t i = 0; i < w * 4; i++)
				sum[i] = src[i] * f;
		else
			for (uint32_t i = 0; i < w * 4; i++)
				sum[i] += src[i] * f;
	}
	uint32_t x = 0;
#ifdef __AVX2__
	/*
	 * two pixels at a time, each with the two it covers beside each other in one load (no gathers: the microcode made
	 * them slow on these processors)
	 */
	const __m256i round = _mm256_set1_epi16(128);

	for (; cover_taps <= 2 && x + 2 <= pw; x += 2) {
		__m256i px = _mm256_inserti128_si256(
			_mm256_castsi128_si256(_mm_loadu_si128((const __m128i *)(sum + cover_x[x].at * 4))),
			_mm_loadu_si128((const __m128i *)(sum + cover_x[x + 1].at * 4)), 1);
		__m256i t = _mm256_mulhi_epu16(px, _mm256_loadu_si256((const __m256i *)cover_w[x]));

		t = _mm256_add_epi16(_mm256_add_epi16(t, _mm256_unpackhi_epi64(t, t)), round);
		t = _mm256_srli_epi16(t, 8);
		_mm_storel_epi64((__m128i *)(line + x), _mm_packus_epi16(
			_mm_unpacklo_epi64(_mm256_castsi256_si128(t), _mm256_extracti128_si256(t, 1)), _mm_setzero_si128()));
	}
#endif
	for (; x < pw; x++) {
		const struct cover *cx = &cover_x[x];
		const uint16_t *a = sum + cx->at * 4;
		v4 t = { 0x8000, 0x8000, 0x8000, 0x8000 };

		for (int k = 0; k < cx->n; k++, a += 4)
			t += (v4){ a[0], a[1], a[2], a[3] } * (uint32_t)cx->w[k];
		t >>= 16;
		line[x] = t[0] | t[1] << 8 | t[2] << 16;
	}
	memcpy(to, line, (size_t)pw * 4);
}

/*
 * The rows of a frame are shared out among WORKERS threads and the caller, BAND at a time: at 3200x1800 one thread alone
 * takes 6.5 ms for a frame of which all has changed, longer than a 240 Hz panel shows it, and the input waits for it.
 */
#define WORKERS 4
#define BAND 32

static struct {
	pthread_mutex_t lock;
	pthread_cond_t go, done;
	void (*rows)(uint32_t from, uint32_t to);
	uint32_t next, count;
	unsigned int round, busy;
	int started;
} crew = { .lock = PTHREAD_MUTEX_INITIALIZER, .go = PTHREAD_COND_INITIALIZER, .done = PTHREAD_COND_INITIALIZER };

static void crew_bands(void)
{
	uint32_t y;

	while ((y = __atomic_fetch_add(&crew.next, BAND, __ATOMIC_RELAXED)) < crew.count)
		crew.rows(y, y + BAND < crew.count ? y + BAND : crew.count);
}

static void *crew_member(void *arg)
{
	unsigned int seen = 0;

	(void)arg;
	pthread_mutex_lock(&crew.lock);
	for (;;) {
		while (crew.round == seen)
			pthread_cond_wait(&crew.go, &crew.lock);
		seen = crew.round;
		pthread_mutex_unlock(&crew.lock);
		crew_bands();
		pthread_mutex_lock(&crew.lock);
		if (--crew.busy == 0)
			pthread_cond_signal(&crew.done);
	}
	return NULL;
}

/* rows(from, to) for all of 0..count, and back when all are done; -1: the threads could not be started */
static int in_bands(void (*rows)(uint32_t, uint32_t), uint32_t count)
{
	while (crew.started < WORKERS) {
		pthread_t t;
		int err = pthread_create(&t, NULL, crew_member, NULL);

		if (err) {
			fprintf(stderr, "xnu86-screen: pthread_create: %s\n", strerror(err));
			return -1;
		}
		pthread_detach(t);
		crew.started++;
	}
	pthread_mutex_lock(&crew.lock);
	crew.rows = rows;
	crew.count = count;
	crew.next = 0;
	crew.busy = WORKERS;
	crew.round++;
	pthread_cond_broadcast(&crew.go);
	pthread_mutex_unlock(&crew.lock);
	crew_bands();
	pthread_mutex_lock(&crew.lock);
	while (crew.busy)
		pthread_cond_wait(&crew.done, &crew.lock);
	pthread_mutex_unlock(&crew.lock);
	return 0;
}

/* what the bands of the frame in hand are made of */
static struct {
	const uint8_t *src;
	uint32_t w, pw, dx, dy, cw;
	int any_changed;
	uint8_t changed[8192], drawn[8192];		/* by macOS's rows; by the panel's */
} fit;

static void fit_compare(uint32_t from, uint32_t to)
{
	size_t row = (size_t)fit.w * 4;
	int any = 0;

	for (uint32_t y = from; y < to; y++) {
		fit.changed[y] = !have_prev || memcmp(fit.src + y * row, prev + y * row, row);
		if (fit.changed[y]) {
			memcpy(prev + y * row, fit.src + y * row, row);
			any = 1;
		}
	}
	if (any)
		__atomic_store_n(&fit.any_changed, 1, __ATOMIC_RELAXED);
}

static void fit_draw(uint32_t from, uint32_t to)
{
	for (uint32_t y = from; y < to; y++) {
		const struct cover *cy = &cover_y[y];

		fit.drawn[y] = 0;
		for (int k = 0; k < cy->n; k++)
			fit.drawn[y] |= fit.changed[cy->at + k];
		if (fit.drawn[y])
			smaller_row(prev, (size_t)fit.w * 4, cy, fit.w, fit.pw,
				(uint32_t *)(scan + (size_t)(fit.dy + y) * scan_pitch) + fit.dx);
	}
}

static int copy_fitted(const uint8_t *src_fb, uint32_t w, uint32_t h, uint32_t target_fb_id, int *changed_out)
{
	/* the whole panel, or as much of it as keeps the shape */
	uint32_t pw = mode.hdisplay, ph = (uint32_t)((uint64_t)h * pw / w), dx, dy;
	struct drm_clip_rect clips[MAX_CLIPS];
	struct drm_mode_fb_dirty_cmd dirty = { .fb_id = target_fb_id };
	unsigned int nclips = 0;

	*changed_out = 0;
	if (ph > mode.vdisplay) {
		ph = mode.vdisplay;
		pw = (uint32_t)((uint64_t)w * ph / h);
	}
	dx = (mode.hdisplay - pw) / 2;
	dy = (mode.vdisplay - ph) / 2;
	if (!cover_x) {
		cover_x = covers(w, pw);
		cover_y = covers(h, ph);
		if (!cover_x || !cover_y || w > MAX_COVER * pw / 2 || w > 8192 || h > 8192)
			return -1;
#ifdef __AVX2__
		covers_packed(pw);
#endif
	}
	fit.src = src_fb;
	fit.w = w;
	fit.pw = pw;
	fit.dx = dx;
	fit.dy = dy;
	fit.any_changed = 0;
	if (in_bands(fit_compare, h))
		return -1;
	if (!fit.any_changed) {
		have_prev = 1;
		return 0;
	}
	if (in_bands(fit_draw, ph))
		return -1;
	have_prev = 1;
	*changed_out = 1;
	for (uint32_t y = 0; y < ph; y++) {
		if (!fit.drawn[y])
			continue;
		if (nclips && clips[nclips - 1].y2 == dy + y)
			clips[nclips - 1].y2++;
		else if (nclips < MAX_CLIPS)
			clips[nclips++] = (struct drm_clip_rect){ dx, dy + y, dx + pw, dy + y + 1 };
		else
			clips[nclips - 1].y2 = dy + y + 1;
	}
	if (nclips) {
		dirty.num_clips = nclips;
		dirty.clips_ptr = (uint64_t)(uintptr_t)clips;
		ioctl(drm, DRM_IOCTL_MODE_DIRTYFB, &dirty);
	}
	return 0;
}

/* macOS's size changed (its Displays settings): all of the next frame, fitted anew */
static void new_size(void)
{
	free(cover_x);
	free(cover_y);
	cover_x = cover_y = NULL;
	have_prevs[0] = have_prevs[1] = have_prev = 0;
}

static void native_copy(uint32_t from, uint32_t to)
{
	size_t row = (size_t)fit.w * 4;
	int s = __atomic_load_n(&scale, __ATOMIC_RELAXED), any = 0;

	for (uint32_t y = from; y < to; y++) {
		uint32_t py = fit.dy + y * (uint32_t)s;
		const uint8_t *srow = fit.src + y * row;
		uint8_t chg = !have_prev || memcmp(srow, prev + y * row, row);

		fit.changed[y] = chg;
		if (!chg)
			continue;
		any = 1;
		memcpy(prev + y * row, srow, row);
		if (s == 1) {
			memcpy(scan + (size_t)py * scan_pitch + fit.dx * 4, prev + y * row, (size_t)fit.cw * 4);
		} else {
			const uint32_t *src = (const uint32_t *)(prev + y * row);
			uint32_t *d0 = (uint32_t *)(scan + (size_t)py * scan_pitch + fit.dx * 4);
			uint32_t *d1 = (uint32_t *)(scan + (size_t)(py + 1) * scan_pitch + fit.dx * 4);

			for (uint32_t x = 0; x < fit.cw / 2; x++) {
				d0[2 * x] = d0[2 * x + 1] = src[x];
				d1[2 * x] = d1[2 * x + 1] = src[x];
			}
		}
	}
	if (any)
		__atomic_store_n(&fit.any_changed, 1, __ATOMIC_RELAXED);
}

static void init_fb_map(int fbfd, size_t full)
{
	size_t slot = (full + 4095) & ~(size_t)4095;
	size_t total = 2 * slot + 4096;
	void *m;

	if (fb_map_tried)
		return;
	fb_map_tried = 1;
	m = mmap(NULL, total, PROT_READ, MAP_SHARED, fbfd, 0);
	if (m != MAP_FAILED) {
		const struct xnu86_fb_hdr *hdr = (const struct xnu86_fb_hdr *)((const uint8_t *)m + 2 * slot);
		if (hdr->magic == XNU86_FB_HDR_MAGIC && hdr->version == 1 && hdr->slot_stride == slot) {
			fb_map = (uint8_t *)m;
			fb_map_size = total;
			fb_slot_bytes = slot;
			fb_hdr = hdr;
			fprintf(stderr, "xnu86-screen: using double-buffered direct mmap for %s (%zu bytes)\n", FB_DEV, total);
			return;
		}
		munmap(m, total);
	}
	m = mmap(NULL, full, PROT_READ, MAP_SHARED, fbfd, 0);
	if (m != MAP_FAILED) {
		fb_map = (uint8_t *)m;
		fb_map_size = full;
		fprintf(stderr, "xnu86-screen: using direct mmap for %s (%zu bytes)\n", FB_DEV, full);
	}
}

static int copy_frame(int fbfd, uint32_t w, uint32_t h, size_t full, const uint8_t *slot_src)	/* full: the framebuffer's bytes, the largest size's */
{
	uint32_t cw, ch, dx, dy;
	size_t row = (size_t)w * 4, size = row * h, done = 0;
	struct drm_clip_rect clips[MAX_CLIPS];
	struct drm_mode_fb_dirty_cmd dirty = { 0 };
	unsigned int nclips = 0;
	const uint8_t *src_fb;
	int s, back, changed = 0;

	s = mode.hdisplay >= 2 * w && mode.vdisplay >= 2 * h ? 2 : 1;
	__atomic_store_n(&scale, s, __ATOMIC_RELAXED);
	cw = w * s < mode.hdisplay ? w * s : mode.hdisplay;
	ch = h * s < mode.vdisplay ? h * s : mode.vdisplay;
	dx = (mode.hdisplay - cw) / 2;
	dy = (mode.vdisplay - ch) / 2;
	init_fb_map(fbfd, full);
	if (!prevs[0]) {
		prevs[0] = malloc(full);
		if (n_drm_bufs > 1)
			prevs[1] = malloc(full);
		if (!fb_map)
			cur = malloc(full);
		if (!prevs[0] || (n_drm_bufs > 1 && !prevs[1]) || (!fb_map && !cur))
			return -1;
	}
	if (slot_src) {
		src_fb = slot_src;
	} else if (fb_map) {
		if ((++frame_tick & 31) == 0) {
			uint8_t probe;
			if (pread(fbfd, &probe, 1, 0) <= 0)
				return -1;
		}
		src_fb = fb_map;
	} else {
		while (done < size) {
			ssize_t n = pread(fbfd, cur + done, size - done, (off_t)done);
			if (n <= 0)
				return -1;
			done += (size_t)n;
		}
		src_fb = cur;
	}
	back = (n_drm_bufs > 1 && page_flip_ok) ? 1 - front_buf : 0;
	if (back != front_buf && flip_pending)
		wait_flip(100);
	scan = scans[back];
	prev = prevs[back];
	have_prev = have_prevs[back];
	dirty.fb_id = fb_ids[back];

	if (w != mode.hdisplay || h != mode.vdisplay) {
		int rc = copy_fitted(src_fb, w, h, fb_ids[back], &changed);
		have_prevs[back] = have_prev;
		if (rc || !changed)
			return rc;
	} else {
		fit.src = src_fb;
		fit.w = w;
		fit.cw = cw;
		fit.dx = dx;
		fit.dy = dy;
		fit.any_changed = 0;
		if (in_bands(native_copy, ch / (uint32_t)s))
			return -1;
		have_prev = 1;
		have_prevs[back] = 1;
		if (!fit.any_changed)
			return 0;
		for (uint32_t y = 0; y < ch / (uint32_t)s; y++) {
			uint32_t py;

			if (!fit.changed[y])
				continue;
			py = dy + y * (uint32_t)s;
			if (nclips && clips[nclips - 1].y2 == py) {
				clips[nclips - 1].y2 += s;		/* the row under the last band: the band grows */
			} else if (nclips < MAX_CLIPS) {
				clips[nclips++] = (struct drm_clip_rect){ dx, py, dx + cw, py + s };
			} else {
				clips[nclips - 1].y2 = py + s;	/* out of clips: the last one stretches to here */
			}
		}
		if (nclips) {
			dirty.num_clips = nclips;
			dirty.clips_ptr = (uint64_t)(uintptr_t)clips;
			ioctl(drm, DRM_IOCTL_MODE_DIRTYFB, &dirty);
		}
	}
	if (n_drm_bufs > 1 && page_flip_ok && back != front_buf) {
		struct drm_mode_crtc_page_flip pf = {
			.crtc_id = crtc_id,
			.fb_id = fb_ids[back],
			.flags = DRM_MODE_PAGE_FLIP_EVENT,
		};
		int fl = ioctl(drm, DRM_IOCTL_MODE_PAGE_FLIP, &pf);
		if (fl == -1 && errno == EBUSY) {
			wait_flip(100);
			fl = ioctl(drm, DRM_IOCTL_MODE_PAGE_FLIP, &pf);
		}
		if (fl == 0) {
			flip_pending = 1;
			front_buf = back;
		} else {
			struct drm_mode_crtc set = {
				.crtc_id = crtc_id, .fb_id = fb_ids[back],
				.set_connectors_ptr = (uintptr_t)&conn_id, .count_connectors = 1,
				.mode = mode, .mode_valid = 1,
			};
			page_flip_ok = 0;
			ioctl(drm, DRM_IOCTL_MODE_SETCRTC, &set);
			front_buf = back;
		}
	}
	return 0;
}

/* ---- the backlight: macOS's brightness (XnuDisplay's XnuBacklight, 0 to 1024, 4 bytes each) ---- */

#define LIGHT_CHAN "/dev/xnu-chan4"

static char light_path[300];
static int light_fd = -1, light_max, light_was = -1, light_said;

static int light_file(const char *name, int value)	/* value < 0: read it */
{
	char path[400];
	FILE *f;
	int v = -1;

	snprintf(path, sizeof(path), "%s/%s", light_path, name);
	f = fopen(path, value < 0 ? "r" : "w");
	if (!f)
		return -1;
	if (value >= 0)
		v = fprintf(f, "%d", value) > 0 ? 0 : -1;
	else if (fscanf(f, "%d", &v) != 1)
		v = -1;
	if (fclose(f))
		v = -1;
	return v;
}

static void light_on(void)
{
	DIR *d = opendir("/sys/class/backlight");
	struct dirent *e;

	while (d && (e = readdir(d)))
		if (e->d_name[0] != '.') {
			snprintf(light_path, sizeof(light_path), "/sys/class/backlight/%s", e->d_name);
			break;
		}
	if (d)
		closedir(d);
	light_max = light_path[0] ? light_file("max_brightness", -1) : -1;
	light_was = light_max > 0 ? light_file("brightness", -1) : -1;
	if (light_was >= 0)
		light_fd = open(LIGHT_CHAN, O_RDWR | O_NONBLOCK | O_CLOEXEC);
	fprintf(stderr, "xnu86-screen: backlight %s: %s\n", light_path[0] ? light_path : "(none)",
		light_fd >= 0 ? "macOS's" : "left alone");
}

static void light_read(unsigned int *w, unsigned int *h, size_t full)	/* and the screen's size, which comes the same way */
{
	uint32_t v[64];
	ssize_t n;
	int level = -1;

	if (light_fd < 0)
		return;
	while ((n = read(light_fd, v, sizeof(v))) >= 4)
		for (int i = 0; i < n / 4; i++) {
			unsigned int nw = v[i] >> 14 & 0x3fff, nh = v[i] & 0x3fff;

			if (!(v[i] >> 31)) {
				level = v[i] > 1024 ? 1024 : (int)v[i];
			} else if (nw >= 640 && nh >= 480 && (size_t)nw * nh * 4 <= full && (nw != *w || nh != *h)) {
				fprintf(stderr, "xnu86-screen: macOS draws %ux%u now\n", nw, nh);
				*w = nw;
				*h = nh;
				new_size();
			}
		}
	if (level < 0)
		return;
	/* the eye's steps, not the lamp's: the square; never quite dark, or nobody finds the keys */
	level = (int)((long long)light_max * level * level / (1024 * 1024));
	if (level < light_max / 100)
		level = light_max / 100;
	if (light_file("brightness", level) && !light_said++)
		perror("xnu86-screen: the backlight");
	if (!light_said++)
		fprintf(stderr, "xnu86-screen: macOS set the backlight to %d of %d\n", level, light_max);
}

static void light_off(void)
{
	if (light_fd < 0)
		return;
	close(light_fd);
	light_fd = -1;
	light_file("brightness", light_was);
}

/* ---- the terminal ---- */

static int tty0 = -1, vt_tty = -1, old_vt, new_vt;

static int vt_switch(void)
{
	struct vt_stat st;
	char path[300];

	tty0 = open("/dev/tty0", O_RDWR | O_CLOEXEC);
	if (tty0 < 0 || ioctl(tty0, VT_GETSTATE, &st) || ioctl(tty0, VT_OPENQRY, &new_vt) || new_vt < 1) {
		perror("xnu86-screen: no free virtual terminal");
		return -1;
	}
	old_vt = st.v_active;
	snprintf(path, sizeof(path), "/dev/tty%d", new_vt);
	vt_tty = open(path, O_RDWR | O_CLOEXEC);
	if (vt_tty < 0 || ioctl(tty0, VT_ACTIVATE, new_vt) || ioctl(tty0, VT_WAITACTIVE, new_vt)) {
		perror("xnu86-screen: switching terminal");
		return -1;
	}
	ioctl(vt_tty, KDSETMODE, KD_GRAPHICS);	/* the console draws nothing on it meanwhile */
	fprintf(stderr, "xnu86-screen: on terminal %d (back to %d at the end)\n", new_vt, old_vt);
	return 0;
}

static void vt_back(void)
{
	if (vt_tty >= 0) {
		ioctl(vt_tty, KDSETMODE, KD_TEXT);
		close(vt_tty);
	}
	if (tty0 >= 0 && old_vt > 0) {
		ioctl(tty0, VT_ACTIVATE, old_vt);
		ioctl(tty0, VT_WAITACTIVE, old_vt);
	}
	if (tty0 >= 0)
		close(tty0);
}

/* ---- input ---- */

enum { IN_KEYBOARD = 1, IN_MOUSE = 2, IN_TOUCHPAD = 4, IN_KEYS = 8 };	/* (IN_KEYS: the firmware's brightness keys) */

static struct input {
	char path[300];
	int fd, kind;
	int absmin_x, absmax_x, absmin_y, absmax_y, res;
	int x, y, last_x, last_y, have_last, touching, fingers;
	int dx, dy, wheel, hwheel, scroll_acc_x, scroll_acc_y;
	int buttons;
	double frac_x, frac_y;		/* travel too small for a whole step yet */
	/* the fingers (multitouch protocol B), and a tap */
	int mt, mtmin_x, mtmax_x, mtmin_y, mtmax_y, slot, pressed, mt_dirty;
	struct finger { int id, was, x, y; } f[MAX_FINGERS];
	long long down_ms, travel;
	int tap_fingers, tap_spoilt;
} ins[MAX_IN];
static int nin, infd = -1, pointer_only, watch = -1;

#define BIT(a, n) ((a)[(n) / 8] & (1 << ((n) % 8)))

/*
 * Those there are that it does not have yet: at the start, and again when one comes (a Bluetooth mouse or keyboard that
 * Linux has paired, or one on USB), so macOS has it as it has the laptop's own.
 */
static void open_inputs(void)
{
	DIR *d = opendir("/dev/input");
	struct dirent *e;

	while (d && (e = readdir(d)) && nin < MAX_IN) {
		unsigned char ev[EV_MAX / 8 + 1] = { 0 }, keys[KEY_MAX / 8 + 1] = { 0 }, rel[REL_MAX / 8 + 1] = { 0 },
			      abs[ABS_MAX / 8 + 1] = { 0 }, props[INPUT_PROP_MAX / 8 + 1] = { 0 };
		char path[300], name[128] = "";
		struct input *in = &ins[nin];
		int fd;

		if (strncmp(e->d_name, "event", 5))
			continue;
		snprintf(path, sizeof(path), "/dev/input/%s", e->d_name);
		for (fd = 0; fd < nin && strcmp(ins[fd].path, path); fd++)
			;
		if (fd < nin)
			continue;
		fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
		if (fd < 0)
			continue;
		ioctl(fd, EVIOCGNAME(sizeof(name)), name);
		ioctl(fd, EVIOCGBIT(0, sizeof(ev)), ev);
		ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(keys)), keys);
		ioctl(fd, EVIOCGBIT(EV_REL, sizeof(rel)), rel);
		ioctl(fd, EVIOCGBIT(EV_ABS, sizeof(abs)), abs);
		ioctl(fd, EVIOCGPROP(sizeof(props)), props);
		memset(in, 0, sizeof(*in));
		snprintf(in->path, sizeof(in->path), "%s", path);
		in->fd = fd;
		if (BIT(ev, EV_KEY) && BIT(keys, KEY_A) && BIT(keys, KEY_SPACE))
			in->kind |= IN_KEYBOARD;
		if (BIT(ev, EV_REL) && BIT(rel, REL_X) && BIT(rel, REL_Y) && BIT(keys, BTN_LEFT))
			in->kind |= IN_MOUSE;
		if (BIT(ev, EV_ABS) && BIT(abs, ABS_X) && BIT(abs, ABS_Y) && BIT(keys, BTN_TOOL_FINGER) &&
		    !BIT(props, INPUT_PROP_DIRECT)) {
			struct input_absinfo ax, ay;

			if (!ioctl(fd, EVIOCGABS(ABS_X), &ax) && !ioctl(fd, EVIOCGABS(ABS_Y), &ay)) {
				in->kind |= IN_TOUCHPAD;
				in->absmin_x = ax.minimum;
				in->absmax_x = ax.maximum;
				in->absmin_y = ay.minimum;
				in->absmax_y = ay.maximum;
				in->res = ax.resolution > 0 ? ax.resolution : 0;
				for (int i = 0; i < MAX_FINGERS; i++)
					in->f[i].id = in->f[i].was = -1;
				if (!pointer_only && BIT(abs, ABS_MT_SLOT) && BIT(abs, ABS_MT_TRACKING_ID) &&
				    !ioctl(fd, EVIOCGABS(ABS_MT_POSITION_X), &ax) && ax.maximum > ax.minimum &&
				    !ioctl(fd, EVIOCGABS(ABS_MT_POSITION_Y), &ay) && ay.maximum > ay.minimum) {
					in->mt = 1;
					in->mtmin_x = ax.minimum;
					in->mtmax_x = ax.maximum;
					in->mtmin_y = ay.minimum;
					in->mtmax_y = ay.maximum;
				}
			}
		}
		if (!in->kind && BIT(ev, EV_KEY) && BIT(keys, KEY_BRIGHTNESSUP))
			in->kind |= IN_KEYS;
		if (!in->kind || ioctl(fd, EVIOCGRAB, 1)) {
			close(fd);
			continue;
		}
		fprintf(stderr, "xnu86-screen: %s: %s%s%s%s\n", path, name, in->kind & IN_KEYBOARD ? " (keyboard)" : "",
			in->kind & IN_MOUSE ? " (mouse)" : "", in->kind & IN_TOUCHPAD ? " (touchpad)" : in->kind & IN_KEYS ? " (brightness keys)" : "");
		nin++;
	}
	if (d)
		closedir(d);
}

/* Linux key codes to HID keyboard usages (page 7), what the boot report carries */
static uint8_t hid_usage(int code)
{
	static const uint8_t t[KEY_MAX + 1] = {
		[KEY_A] = 0x04, [KEY_B] = 0x05, [KEY_C] = 0x06, [KEY_D] = 0x07, [KEY_E] = 0x08, [KEY_F] = 0x09,
		[KEY_G] = 0x0a, [KEY_H] = 0x0b, [KEY_I] = 0x0c, [KEY_J] = 0x0d, [KEY_K] = 0x0e, [KEY_L] = 0x0f,
		[KEY_M] = 0x10, [KEY_N] = 0x11, [KEY_O] = 0x12, [KEY_P] = 0x13, [KEY_Q] = 0x14, [KEY_R] = 0x15,
		[KEY_S] = 0x16, [KEY_T] = 0x17, [KEY_U] = 0x18, [KEY_V] = 0x19, [KEY_W] = 0x1a, [KEY_X] = 0x1b,
		[KEY_Y] = 0x1c, [KEY_Z] = 0x1d, [KEY_1] = 0x1e, [KEY_2] = 0x1f, [KEY_3] = 0x20, [KEY_4] = 0x21,
		[KEY_5] = 0x22, [KEY_6] = 0x23, [KEY_7] = 0x24, [KEY_8] = 0x25, [KEY_9] = 0x26, [KEY_0] = 0x27,
		[KEY_ENTER] = 0x28, [KEY_ESC] = 0x29, [KEY_BACKSPACE] = 0x2a, [KEY_TAB] = 0x2b, [KEY_SPACE] = 0x2c,
		[KEY_MINUS] = 0x2d, [KEY_EQUAL] = 0x2e, [KEY_LEFTBRACE] = 0x2f, [KEY_RIGHTBRACE] = 0x30,
		[KEY_BACKSLASH] = 0x31, [KEY_SEMICOLON] = 0x33, [KEY_APOSTROPHE] = 0x34, [KEY_GRAVE] = 0x35,
		[KEY_COMMA] = 0x36, [KEY_DOT] = 0x37, [KEY_SLASH] = 0x38, [KEY_CAPSLOCK] = 0x39,
		[KEY_F1] = 0x3a, [KEY_F2] = 0x3b, [KEY_F3] = 0x3c, [KEY_F4] = 0x3d, [KEY_F5] = 0x3e, [KEY_F6] = 0x3f,
		[KEY_F7] = 0x40, [KEY_F8] = 0x41, [KEY_F9] = 0x42, [KEY_F10] = 0x43, [KEY_F11] = 0x44, [KEY_F12] = 0x45,
		[KEY_SYSRQ] = 0x46, [KEY_SCROLLLOCK] = 0x47, [KEY_PAUSE] = 0x48, [KEY_INSERT] = 0x49, [KEY_HOME] = 0x4a,
		[KEY_PAGEUP] = 0x4b, [KEY_DELETE] = 0x4c, [KEY_END] = 0x4d, [KEY_PAGEDOWN] = 0x4e, [KEY_RIGHT] = 0x4f,
		[KEY_LEFT] = 0x50, [KEY_DOWN] = 0x51, [KEY_UP] = 0x52, [KEY_NUMLOCK] = 0x53, [KEY_KPSLASH] = 0x54,
		[KEY_KPASTERISK] = 0x55, [KEY_KPMINUS] = 0x56, [KEY_KPPLUS] = 0x57, [KEY_KPENTER] = 0x58,
		[KEY_KP1] = 0x59, [KEY_KP2] = 0x5a, [KEY_KP3] = 0x5b, [KEY_KP4] = 0x5c, [KEY_KP5] = 0x5d,
		[KEY_KP6] = 0x5e, [KEY_KP7] = 0x5f, [KEY_KP8] = 0x60, [KEY_KP9] = 0x61, [KEY_KP0] = 0x62,
		[KEY_KPDOT] = 0x63, [KEY_102ND] = 0x64, [KEY_COMPOSE] = 0x65, [KEY_KPEQUAL] = 0x67,
		[KEY_MUTE] = 0x7f, [KEY_VOLUMEUP] = 0x80, [KEY_VOLUMEDOWN] = 0x81,
	};
	return code >= 0 && code <= KEY_MAX ? t[code] : 0;
}

/* modifiers, as a Mac keyboard has them: bit 0 Control, 1 Shift, 2 Option, 3 Command; 4-7 the right-hand ones */
static int modifier_bit(int code)
{
	switch (code) {
	case KEY_LEFTCTRL: return 0;
	case KEY_LEFTSHIFT: return 1;
	case KEY_LEFTMETA: return 2;	/* the Windows key: Option */
	case KEY_LEFTALT: return 3;	/* Alt, next to the space bar: Command */
	case KEY_RIGHTCTRL: return 4;
	case KEY_RIGHTSHIFT: return 5;
	case KEY_RIGHTMETA: return 6;
	case KEY_RIGHTALT: return 7;
	}
	return -1;
}

static uint8_t mods, keys_down[6];
static int phys_ctrl, phys_alt;

static void send(int dev, const uint8_t *report, int len)
{
	uint8_t e[16] = { (uint8_t)dev, (uint8_t)len };

	memcpy(e + 2, report, len);
	if (write(infd, e, sizeof(e)) < 0 && errno == ENODEV)
		stop = 1;
}

static void send_keyboard(void)
{
	uint8_t r[8] = { mods, 0 };

	memcpy(r + 2, keys_down, 6);
	send(0, r, 8);
}

/* The panel's brightness keys, as a consumer control's. One press may come from two devices (the keyboard, the firmware) */
static void brightness_key(int code, int value)
{
	static struct timespec last;
	struct timespec now;
	uint8_t r[2] = { value ? (code == KEY_BRIGHTNESSUP ? 0x6f : 0x70) : 0, 0 };

	if (value == 1) {
		clock_gettime(CLOCK_MONOTONIC, &now);
		if ((now.tv_sec - last.tv_sec) * 1000 + (now.tv_nsec - last.tv_nsec) / 1000000 < 40)
			return;
		last = now;
	}
	if (value != 2)
		send(4, r, 2);
}

static void key(int code, int value)
{
	int bit = modifier_bit(code);
	uint8_t u;

	if (code == KEY_BRIGHTNESSUP || code == KEY_BRIGHTNESSDOWN) {
		brightness_key(code, value);
		return;
	}
	if (code == KEY_LEFTCTRL || code == KEY_RIGHTCTRL)
		phys_ctrl = value != 0;
	if (code == KEY_LEFTALT || code == KEY_RIGHTALT)
		phys_alt = value != 0;
	if (value == 1 && code == KEY_BACKSPACE && phys_ctrl && phys_alt) {
		stop = 1;		/* Ctrl+Alt+Backspace: back to Linux */
		return;
	}
	if (value == 2)
		return;			/* auto-repeat: macOS repeats keys itself */
	if (bit >= 0) {
		mods = value ? mods | (1 << bit) : mods & ~(1 << bit);
		send_keyboard();
		return;
	}
	u = hid_usage(code);
	if (!u)
		return;
	for (int i = 0; i < 6; i++)
		if (keys_down[i] == u) {
			if (!value) {
				memmove(keys_down + i, keys_down + i + 1, 5 - i);
				keys_down[5] = 0;
			}
			send_keyboard();
			return;
		}
	if (value)
		for (int i = 0; i < 6; i++)
			if (!keys_down[i]) {
				keys_down[i] = u;
				break;
			}
	send_keyboard();
}

/* of the touchpads, or of the others: macOS gets each from one of two drivers */
static int buttons_all(int touchpads)
{
	int b = 0;

	for (int i = 0; i < nin; i++)
		if (!(ins[i].kind & IN_TOUCHPAD) == !touchpads)
			b |= ins[i].buttons;
	return b;
}

static int unit(int v, int min, int max)	/* to 0..32767 */
{
	long long u = (long long)(v - min) * 32767 / (max - min);

	return u < 0 ? 0 : u > 32767 ? 32767 : (int)u;
}

/* The touchpad's fingers, a slot each (XnuHID.cpp's TouchSlot): those that touch first, then those that have just lifted */
static void send_fingers(struct input *in, long long ms)
{
	uint8_t e[MAX_FINGERS][16];
	int n = 0;

	for (int lifted = 0; lifted < 2; lifted++)
		for (int i = 0; i < MAX_FINGERS; i++) {
			struct finger *f = &in->f[i];
			int x = unit(f->x, in->mtmin_x, in->mtmax_x), y = unit(f->y, in->mtmin_y, in->mtmax_y);

			if (n >= MAX_FINGERS || (lifted ? f->id >= 0 || f->was < 0 : f->id < 0))
				continue;
			memset(e[n], 0, 16);
			e[n][0] = 2;
			e[n][1] = 14;
			e[n][2] = n;
			e[n][4] = i;
			e[n][5] = (lifted ? 0 : 1) | (n == 0 && in->pressed ? 2 : 0);
			e[n][6] = x;
			e[n][7] = x >> 8;
			e[n][8] = y;
			e[n][9] = y >> 8;
			e[n][10] = ms;
			e[n][11] = ms >> 8;
			n++;
		}
	for (int i = 0; i < MAX_FINGERS; i++)
		in->f[i].was = in->f[i].id;
	for (int i = 0; i < n; i++)
		e[i][3] = n;
	if (n && write(infd, e, n * 16) < 0 && errno == ENODEV)
		stop = 1;
}

/* dev 1: a mouse's; 3: made of the touchpad's fingers, which XnuHID leaves out while Apple's driver has the fingers */
static void send_pointer(int dev, int dx, int dy, int wheel, int hwheel)
{
	do {
		int sx = dx > 127 ? 127 : dx < -127 ? -127 : dx;
		int sy = dy > 127 ? 127 : dy < -127 ? -127 : dy;
		int sw = wheel > 127 ? 127 : wheel < -127 ? -127 : wheel;
		int sh = hwheel > 127 ? 127 : hwheel < -127 ? -127 : hwheel;
		uint8_t r[5] = { (uint8_t)(buttons_all(0) | (dev == 3 ? buttons_all(1) : 0)), (uint8_t)(int8_t)sx, (uint8_t)(int8_t)sy, (uint8_t)(int8_t)sw,
				 (uint8_t)(int8_t)sh };

		send(dev, r, 5);
		dx -= sx;
		dy -= sy;
		wheel -= sw;
		hwheel -= sh;
	} while (dx || dy || wheel || hwheel);
}

static void input_event(struct input *in, const struct input_event *ev)
{
	int dev = in->kind & IN_TOUCHPAD ? 3 : 1;
	long long ms = (long long)ev->input_event_sec * 1000 + ev->input_event_usec / 1000;

	switch (ev->type) {
	case EV_KEY:
		if (ev->code == BTN_LEFT || ev->code == BTN_RIGHT || ev->code == BTN_MIDDLE) {
			int b = ev->code == BTN_LEFT ? 1 : ev->code == BTN_RIGHT ? 2 : 4;

			if (b == 1 && (in->kind & IN_TOUCHPAD) && in->fingers >= 2)
				b = 2;		/* a two-finger press on the touchpad: the right button */
			if (ev->value)
				in->buttons |= b;
			else
				in->buttons &= (in->kind & IN_TOUCHPAD) ? ~3 : ~b;	/* a clickpad's press is either */
			in->pressed = (in->buttons & 3) != 0;
			in->mt_dirty = 1;
			in->tap_spoilt = 1;
			send_pointer(dev, 0, 0, 0, 0);
		} else if (ev->code == BTN_TOUCH) {
			in->touching = ev->value;
			in->have_last = 0;
			if (dev == 3 && ev->value) {
				in->down_ms = ms;
				in->travel = 0;
				in->tap_fingers = in->fingers;
				in->tap_spoilt = 0;
			} else if (dev == 3 && !in->tap_spoilt && ms - in->down_ms < 220 && in->travel < 14 &&
				   in->tap_fingers <= 2) {
				/* a tap: a click of the button, pressed and let go */
				in->buttons |= in->tap_fingers == 2 ? 2 : 1;
				send_pointer(dev, 0, 0, 0, 0);
				in->buttons &= ~3;
				send_pointer(dev, 0, 0, 0, 0);
			}
		} else if (ev->code == BTN_TOOL_FINGER && ev->value) {
			in->fingers = 1;
			in->have_last = 0;
		} else if (ev->code == BTN_TOOL_DOUBLETAP && ev->value) {
			in->fingers = 2;
			in->have_last = 0;
		} else if ((ev->code == BTN_TOOL_TRIPLETAP || ev->code == BTN_TOOL_QUADTAP) && ev->value) {
			in->fingers = 3;
			in->have_last = 0;
		} else if (in->kind & (IN_KEYBOARD | IN_KEYS)) {
			key(ev->code, ev->value);
		}
		break;
	case EV_REL:
		if (ev->code == REL_X)
			in->dx += ev->value;
		else if (ev->code == REL_Y)
			in->dy += ev->value;
		else if (ev->code == REL_WHEEL)
			in->wheel += ev->value;
		else if (ev->code == REL_HWHEEL)
			in->hwheel += ev->value;
		break;
	case EV_ABS:
		if (in->mt && ev->code >= ABS_MT_SLOT) {
			struct finger *f = in->slot >= 0 && in->slot < MAX_FINGERS ? &in->f[in->slot] : NULL;

			if (ev->code == ABS_MT_SLOT)
				in->slot = ev->value;
			else if (f && ev->code == ABS_MT_TRACKING_ID)
				f->id = ev->value;
			else if (f && ev->code == ABS_MT_POSITION_X)
				f->x = ev->value;
			else if (f && ev->code == ABS_MT_POSITION_Y)
				f->y = ev->value;
			in->mt_dirty = 1;
		} else if (ev->code == ABS_X)
			in->x = ev->value;
		else if (ev->code == ABS_Y)
			in->y = ev->value;
		break;
	case EV_SYN:
		if (in->mt && in->mt_dirty)
			send_fingers(in, ms);
		in->mt_dirty = 0;
		if (in->kind & IN_TOUCHPAD) {
			if (in->touching && in->fingers > in->tap_fingers)
				in->tap_fingers = in->fingers;
			if (in->touching && in->have_last) {
				/*
				 * touchpad units to panel pixels: 18 a millimetre when it says its resolution, else its width
				 * 1.5 screens; then to macOS's pixels, half as many when its screen is shown at twice the size
				 */
				double sx = (in->res ? 18.0 / in->res
						     : 1.5 * mode.hdisplay / (in->absmax_x - in->absmin_x + 1)) /
					    __atomic_load_n(&scale, __ATOMIC_RELAXED);
				int mx, my;

				/* whole steps now, the rest kept: a slow finger's every move is less than one */
				in->frac_x += (in->x - in->last_x) * sx;
				in->frac_y += (in->y - in->last_y) * sx;
				mx = (int)in->frac_x;
				my = (int)in->frac_y;
				in->frac_x -= mx;
				in->frac_y -= my;
				in->travel += abs(mx) + abs(my);
				if (in->fingers >= 2) {
					in->scroll_acc_x += mx;
					in->scroll_acc_y += my;
					/* one wheel step per 24 pixels of travel, natural direction as on a Mac */
					in->wheel += in->scroll_acc_y / 24;
					in->hwheel -= in->scroll_acc_x / 24;
					in->scroll_acc_y %= 24;
					in->scroll_acc_x %= 24;
				} else {
					in->dx += mx;
					in->dy += my;
				}
			}
			if (in->touching) {
				in->last_x = in->x;
				in->last_y = in->y;
				in->have_last = 1;
			} else {
				in->fingers = 0;
				in->scroll_acc_x = in->scroll_acc_y = 0;
				in->frac_x = in->frac_y = 0;
			}
		}
		if (in->dx || in->dy || in->wheel || in->hwheel) {
			send_pointer(dev, in->dx, in->dy, in->wheel, in->hwheel);
			in->dx = in->dy = in->wheel = in->hwheel = 0;
		}
		break;
	}
}

/* one that is gone (its keys are let go, all of them: which were its own is not known) */
static void drop_input(int i)
{
	fprintf(stderr, "xnu86-screen: %s is gone\n", ins[i].path);
	close(ins[i].fd);
	memmove(&ins[i], &ins[i + 1], (nin - i - 1) * sizeof(ins[0]));
	nin--;
	memset(keys_down, 0, sizeof(keys_down));
	mods = 0;
	phys_ctrl = phys_alt = 0;
	send_keyboard();
	send_pointer(1, 0, 0, 0, 0);
}

static void release_inputs(void)
{
	memset(keys_down, 0, sizeof(keys_down));
	mods = 0;
	if (infd >= 0) {
		for (int i = 0; i < nin; i++)
			ins[i].buttons = 0;
		send_keyboard();
		send_pointer(3, 0, 0, 0, 0);
		for (int i = 0; i < nin; i++)
			if (ins[i].mt) {
				ins[i].pressed = 0;
				for (int k = 0; k < MAX_FINGERS; k++)
					ins[i].f[k].id = -1;
				send_fingers(&ins[i], 0);
			}
	}
	for (int i = 0; i < nin; i++) {
		ioctl(ins[i].fd, EVIOCGRAB, 0);
		close(ins[i].fd);
	}
	nin = 0;
}

static void *input_thread(void *arg)
{
	(void)arg;
	setpriority(PRIO_PROCESS, 0, -15);
	while (!stop) {
		struct pollfd pfd[MAX_IN + 2];
		int nfds = 0;

		for (int i = 0; i < nin; i++)
			pfd[nfds++] = (struct pollfd){ .fd = ins[i].fd, .events = POLLIN };
		pfd[nfds++] = (struct pollfd){ .fd = watch, .events = POLLIN };	/* (-1: none, ignored) */
		pfd[nfds++] = (struct pollfd){ .fd = in_wake_fd, .events = POLLIN };
		if (poll(pfd, (nfds_t)nfds, -1) <= 0)
			continue;
		int n0 = nin;
		if (pfd[nfds - 1].revents & POLLIN) {
			uint64_t v;
			while (read(in_wake_fd, &v, sizeof(v)) > 0)
				;
			if (stop)
				break;
		}
		if (pfd[nfds - 2].revents & POLLIN) {
			char names[4096];
			while (read(watch, names, sizeof(names)) > 0)
				;
			open_inputs();
		}
		for (int i = n0 - 1; i >= 0; i--) {	/* from the last: one may go */
			struct input_event ev[64];
			ssize_t n;

			if (pfd[i].revents & (POLLERR | POLLHUP | POLLNVAL)) {
				drop_input(i);
				continue;
			}
			if (!(pfd[i].revents & POLLIN))
				continue;
			while ((n = read(ins[i].fd, ev, sizeof(ev))) > 0)
				for (size_t k = 0; k < (size_t)n / sizeof(ev[0]); k++)
					input_event(&ins[i], &ev[k]);
		}
	}
	return NULL;
}

int main(int argc, char **argv)
{
	const char *card = NULL;
	int fps = 0, limit = 0, opt, fbfd, rc = 1, have_in_thr = 0;
	unsigned int w = 0, h = 0;
	size_t full;
	struct timespec next, start;
	pthread_t in_thr;
	FILE *pf;

	while ((opt = getopt(argc, argv, "f:t:c:m")) != -1) {
		if (opt == 'f')
			fps = atoi(optarg) > 0 ? atoi(optarg) : 30;
		else if (opt == 't')
			limit = atoi(optarg);
		else if (opt == 'c')
			card = optarg;
		else if (opt == 'm')
			pointer_only = 1;
		else {
			fprintf(stderr, "usage: %s [-f FPS] [-t SECONDS] [-c /dev/dri/cardN] [-m]\n", argv[0]);
			return 2;
		}
	}
	for (int i = 0; i < 600 && access(FB_DEV, R_OK); i++)
		usleep(100000);		/* a minute for xnu86 to load */
	fbfd = open(FB_DEV, O_RDONLY | O_CLOEXEC);
	pf = fopen(FB_PARAM, "r");
	if (fbfd < 0 || !pf || fscanf(pf, "%ux%u", &w, &h) != 2) {
		fprintf(stderr, "xnu86-screen: no screen from xnu86 (load it with fb=WIDTHxHEIGHT)\n");
		return 1;
	}
	fclose(pf);
	full = (size_t)w * h * 4;
	infd = open(IN_DEV, O_WRONLY | O_CLOEXEC);
	if (infd < 0)
		fprintf(stderr, "xnu86-screen: no %s: the screen only, no keyboard or pointer\n", IN_DEV);
	if (find_panel(card)) {
		fprintf(stderr, "xnu86-screen: no connected display found\n");
		return 1;
	}
	if (fps <= 0)
		fps = (mode.vrefresh >= 30 && mode.vrefresh <= 240) ? (int)mode.vrefresh : 60;
	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
	signal(SIGHUP, on_signal);
	if (vt_switch() || panel_on())
		goto out;
	light_on();
	if (infd >= 0) {
		watch = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
		if (watch >= 0)
			inotify_add_watch(watch, "/dev/input", IN_CREATE);
		open_inputs();
		in_wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
		if (pthread_create(&in_thr, NULL, input_thread, NULL) == 0) {
			have_in_thr = 1;
		} else {
			fprintf(stderr, "xnu86-screen: input thread failed, falling back\n");
			goto out;
		}
	}
	fprintf(stderr, "xnu86-screen: macOS %ux%u on the panel at %d frames a second (%s); Ctrl+Alt+Backspace to leave\n", w, h,
		fps, (n_drm_bufs > 1 && page_flip_ok) ? "double-buffered" : "single-buffered");
	init_fb_map(fbfd, full);
	clock_gettime(CLOCK_MONOTONIC, &next);
	start = next;
	uint64_t last_seq = ~0ULL;
	unsigned int poll_div = 0;
	while (!stop) {
		struct timespec now;
		long step_ns = fb_hdr ? 1000000L : 1000000000L / fps;

		if (fb_hdr && __atomic_load_n(&fb_hdr->frame_seq, __ATOMIC_RELAXED) == 0)
			step_ns = 33333333L;		/* ~30 Hz during early boot progress bar */
		next.tv_nsec += step_ns;
		if (next.tv_nsec >= 1000000000L) {
			next.tv_nsec -= 1000000000L;
			next.tv_sec++;
		}
		while (!stop && clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &next, NULL) == EINTR)
			;
		if (stop)
			break;
		clock_gettime(CLOCK_MONOTONIC, &now);
		if ((long long)(now.tv_sec - next.tv_sec) * 1000000000LL + (now.tv_nsec - next.tv_nsec) > 100000000LL)
			next = now;
		if (limit > 0 && next.tv_sec - start.tv_sec >= limit) {
			fprintf(stderr, "xnu86-screen: %d seconds are up\n", limit);
			break;
		}
		if (fb_hdr) {
			uint64_t seq = __atomic_load_n(&fb_hdr->frame_seq, __ATOMIC_ACQUIRE);
			if ((++poll_div & 15) == 0 || seq != last_seq) {
				light_read(&w, &h, full);
				if (access(FB_DEV, R_OK)) {
					fprintf(stderr, "xnu86-screen: XNU's run is over\n");
					break;
				}
				uint8_t probe;
				if (pread(fbfd, &probe, 1, 0) <= 0) {
					fprintf(stderr, "xnu86-screen: XNU's run is over\n");
					break;
				}
			}
			if (seq == 0) {
				if (copy_frame(fbfd, w, h, full, fb_map)) {
					fprintf(stderr, "xnu86-screen: XNU's run is over\n");
					break;
				}
			} else if (seq != last_seq) {
				uint32_t slot_idx, aw, ah;
				for (;;) {
					slot_idx = __atomic_load_n(&fb_hdr->active_slot, __ATOMIC_ACQUIRE) & 1u;
					aw = __atomic_load_n(&fb_hdr->active_w, __ATOMIC_RELAXED);
					ah = __atomic_load_n(&fb_hdr->active_h, __ATOMIC_RELAXED);
					uint64_t seq2 = __atomic_load_n(&fb_hdr->frame_seq, __ATOMIC_ACQUIRE);
					if (seq2 == seq)
						break;
					seq = seq2;
				}
				if (aw >= 640 && ah >= 480 && (size_t)aw * ah * 4 <= full && (aw != w || ah != h)) {
					fprintf(stderr, "xnu86-screen: macOS draws %ux%u now\n", aw, ah);
					w = aw;
					h = ah;
					new_size();
				}
				last_seq = seq;
				if (copy_frame(fbfd, w, h, full, fb_map + (size_t)slot_idx * fb_slot_bytes)) {
					fprintf(stderr, "xnu86-screen: XNU's run is over\n");
					break;
				}
			}
		} else {
			light_read(&w, &h, full);
			if (access(FB_DEV, R_OK) || copy_frame(fbfd, w, h, full, NULL)) {
				fprintf(stderr, "xnu86-screen: XNU's run is over\n");
				break;
			}
		}
	}
	rc = 0;
out:
	stop = 1;
	wake_input();
	if (have_in_thr)
		pthread_join(in_thr, NULL);
	if (in_wake_fd >= 0)
		close(in_wake_fd);
	if (watch >= 0)
		close(watch);
	light_off();
	release_inputs();
	panel_off();
	vt_back();
	if (fb_map)
		munmap(fb_map, fb_map_size);
	close(fbfd);
	if (infd >= 0)
		close(infd);
	fprintf(stderr, "xnu86-screen: back to Linux\n");
	return rc;
}
