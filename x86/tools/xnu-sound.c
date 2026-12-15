// SPDX-License-Identifier: GPL-2.0-only
/*
 * Plays the hosted macOS's sound card (x86/kexts/XnuAudio) on Linux: raw samples (stereo, 48 kHz, S16_LE) from
 * /dev/xnu-chan2 to the user's PipeWire, through ALSA's "pipewire" device.
 *
 * and the microphone the other way, through /dev/xnu-chan5, while macOS listens.
 *
 *   sudo xnu-sound [-s SINK] [-m SOURCE] [-u UID]	(UID: default SUDO_UID; SINK, SOURCE: PipeWire nodes' names,
 *							default the default ones)
 *
 * Three processes: the player and the microphone, as the user, and root's, which gives that user /dev/snd back when logind takes it away
 * (macOS's screen is on a terminal of no session, so the desktop's is not the active one and PipeWire loses the card).
 *
 * cc -O2 -Wall -o xnu-sound xnu-sound.c -lasound
 */
#define _GNU_SOURCE
#include <alsa/asoundlib.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define RATE	48000
#define TARGET	(RATE / 20)	/* frames kept in hand: 50 ms */
#define SLACK	(RATE / 100)
#define CHUNK	2048

static volatile sig_atomic_t stop;
static void on_signal(int s) { (void)s; stop = 1; }

static double now(void)
{
	struct timespec t;

	clock_gettime(CLOCK_MONOTONIC, &t);
	return t.tv_sec + t.tv_nsec / 1e9;
}

/* ---- root's part: /dev/snd stays the user's ---- */

static void keep_access(const char *user)
{
	DIR *d = opendir("/dev/snd");
	struct dirent *e;
	char path[300], who[100];
	struct passwd *pw = getpwnam(user);
	pid_t p;

	if (!d || !pw) {
		if (d)
			closedir(d);
		return;
	}
	snprintf(who, sizeof(who), "u:%u:rw", pw->pw_uid);
	while ((e = readdir(d))) {
		int lacks;

		if (e->d_type != DT_CHR)
			continue;
		snprintf(path, sizeof(path), "/dev/snd/%s", e->d_name);
		if (seteuid(pw->pw_uid))
			break;
		lacks = faccessat(AT_FDCWD, path, R_OK | W_OK, AT_EACCESS) && errno == EACCES;
		if (seteuid(0))
			break;
		if (!lacks)
			continue;
		p = fork();
		if (!p) {
			execl("/usr/bin/setfacl", "setfacl", "-m", who, path, NULL);
			_exit(127);
		}
		if (p > 0)
			waitpid(p, NULL, 0);
	}
	closedir(d);
}

/* the rest of a child's life is the user's, in the user's PipeWire session */
static void be_user(uid_t uid, const char *name, struct passwd *pw)
{
	char dir[64];

	prctl(PR_SET_PDEATHSIG, SIGTERM);
	if (geteuid() == 0 && (initgroups(name, pw->pw_gid) || setgid(pw->pw_gid) || setuid(uid))) {
		perror("xnu-sound: the user");
		_exit(1);
	}
	prctl(PR_SET_PDEATHSIG, SIGTERM);	/* (changing the user cleared it) */
	snprintf(dir, sizeof(dir), "/run/user/%u", uid);
	setenv("XDG_RUNTIME_DIR", dir, 1);
	setenv("HOME", pw->pw_dir, 1);
}

/* ---- the player ---- */

static snd_pcm_t *pcm_open(void)
{
	snd_pcm_t *p;
	int err = snd_pcm_open(&p, "pipewire", SND_PCM_STREAM_PLAYBACK, SND_PCM_NONBLOCK);

	if (!err)
		err = snd_pcm_set_params(p, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 2, RATE, 1, 200000);
	if (err < 0) {
		static int said;

		if (!said++)
			fprintf(stderr, "xnu-sound: PipeWire: %s\n", snd_strerror(err));
		return NULL;
	}
	return p;
}

static int play(int fd)
{
	static int16_t buf[(CHUNK + 1) * 2], silence[TARGET * 2];
	snd_pcm_t *pcm = NULL;
	double tried = 0, said = now();
	unsigned long long frames = 0, lost = 0;
	int peak = 0, starts = 0;
	size_t have = 0;	/* bytes of buf */

	while (!stop) {
		struct pollfd p = {.fd = fd, .events = POLLIN};
		snd_pcm_sframes_t delay = 0, r;
		size_t n;
		ssize_t got;

		if (poll(&p, 1, 300) <= 0) {
			if (pcm && snd_pcm_state(pcm) == SND_PCM_STATE_RUNNING)
				snd_pcm_drop(pcm);	/* macOS plays nothing */
			continue;
		}
		got = read(fd, (char *)buf + have, CHUNK * 4 - have);
		if (got == 0)
			break;		/* macOS is gone */
		if (got < 0) {
			if (errno == EINTR || errno == EAGAIN)
				continue;
			perror("xnu-sound: the channel");
			break;
		}
		have += got;
		n = have / 4;
		for (size_t i = 0; i < n * 2; i++)
			if (abs(buf[i]) > peak)
				peak = abs(buf[i]);
		if (!pcm && now() - tried > 1) {
			tried = now();
			pcm = pcm_open();
		}
		if (pcm && n) {
			size_t play = n;

			if (snd_pcm_state(pcm) != SND_PCM_STATE_RUNNING) {
				if (snd_pcm_prepare(pcm) < 0 || snd_pcm_writei(pcm, silence, TARGET) < 0) {
					snd_pcm_close(pcm);
					pcm = NULL;
				} else {
					snd_pcm_start(pcm);
					starts++;
				}
			} else if (!snd_pcm_delay(pcm, &delay)) {
				/* macOS's clock is not the card's: a frame less or more now and then keeps them together */
				if (delay > 4 * TARGET)
					play = 0;
				else if (delay > TARGET + SLACK)
					play--;
				else if (delay < TARGET - SLACK) {
					buf[n * 2] = buf[n * 2 - 2];
					buf[n * 2 + 1] = buf[n * 2 - 1];
					play++;
				}
			}
			if (pcm && play) {
				/* the bytes of a split frame, behind the last whole one, come again at the next read's start */
				uint32_t tail = 0;

				if (play > n)
					have &= ~3UL;	/* reads are whole frames in practice: the kext writes them so */
				memcpy(&tail, (char *)buf + n * 4, have - n * 4);
				r = snd_pcm_writei(pcm, buf, play);
				if (r < 0 && r != -EAGAIN && snd_pcm_recover(pcm, r, 1) < 0) {
					snd_pcm_close(pcm);
					pcm = NULL;
				}
				lost += r < 0 ? play : play - r;
			}
		} else {
			lost += n;
		}
		frames += n;
		memmove(buf, (char *)buf + n * 4, have - n * 4);
		have -= n * 4;
		if (now() - said > 10) {
			fprintf(stderr, "xnu-sound: %llu frames from macOS, %llu not played, loudest %d, in hand %ld ms, %d starts\n",
				frames, lost, peak, (long)delay * 1000 / RATE, starts);
			peak = 0;
			said = now();
		}
	}
	fprintf(stderr, "xnu-sound: over: %llu frames from macOS, %llu not played\n", frames, lost);
	if (pcm)
		snd_pcm_close(pcm);
	return 0;
}

/* ---- the microphone ---- */

static int hear(int fd)
{
	static int16_t buf[480 * 2];
	snd_pcm_t *pcm = NULL;
	unsigned long long frames = 0, lost = 0;
	int on = 0, peak = 0, err;
	struct pollfd p = {.fd = fd, .events = POLLIN};

	while (!stop) {
		uint32_t cmd;
		ssize_t n;
		snd_pcm_sframes_t r;

		if (poll(&p, 1, on ? 0 : 500) > 0) {
			n = read(fd, &cmd, sizeof(cmd));
			if (n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR))
				break;			/* macOS is gone */
			if (n == sizeof(cmd) && cmd <= 1 && (int)cmd != on) {
				on = cmd;
				fprintf(stderr, "xnu-sound: macOS %s the microphone\n", on ? "listens to" : "leaves");
				if (!on) {
					fprintf(stderr, "xnu-sound: %llu frames heard, %llu lost, loudest %d\n", frames, lost, peak);
					frames = lost = peak = 0;
				}
			}
		}
		if (!on) {
			if (pcm)
				snd_pcm_close(pcm);	/* and it is off, not only unheard */
			pcm = NULL;
			continue;
		}
		if (!pcm) {
			err = snd_pcm_open(&pcm, "pipewire", SND_PCM_STREAM_CAPTURE, 0);
			if (!err)
				err = snd_pcm_set_params(pcm, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED, 2, RATE, 1, 40000);
			if (!err)
				err = snd_pcm_start(pcm);
			if (err < 0) {
				fprintf(stderr, "xnu-sound: the microphone: %s\n", snd_strerror(err));
				if (pcm)
					snd_pcm_close(pcm);
				pcm = NULL;
				sleep(1);
				continue;
			}
		}
		err = snd_pcm_wait(pcm, 200);		/* (a read would wait for ever on a source that is away) */
		if (!err)
			continue;
		r = err < 0 ? err : snd_pcm_readi(pcm, buf, 480);
		if (r < 0) {
			if (snd_pcm_recover(pcm, r, 1) < 0 || snd_pcm_start(pcm) < 0) {
				snd_pcm_close(pcm);
				pcm = NULL;
				usleep(100000);
			}
			continue;
		}
		for (int i = 0; i < r * 2; i++)
			if (abs(buf[i]) > peak)
				peak = abs(buf[i]);
		frames += r;
		n = write(fd, buf, r * 4);
		if (n < 0 && errno != EAGAIN && errno != EINTR)
			break;
		if (n < r * 4)
			lost += r - (n > 0 ? n / 4 : 0);
	}
	if (pcm)
		snd_pcm_close(pcm);
	return 0;
}

int main(int argc, char **argv)
{
	const char *source = NULL, *sink = NULL, *env = getenv("SUDO_UID");
	uid_t uid = env ? atoi(env) : getuid();
	struct passwd *pw;
	char name[64];
	struct sigaction sa = {.sa_handler = on_signal};
	int fd, mic, o, st;
	pid_t child, ear = -1;

	while ((o = getopt(argc, argv, "s:m:u:")) != -1) {
		if (o == 's')
			sink = optarg;
		else if (o == 'm')
			source = optarg;
		else if (o == 'u')
			uid = atoi(optarg);
		else
			return 2;
	}
	pw = getpwuid(uid);
	if (!pw) {
		fprintf(stderr, "xnu-sound: no user %u\n", uid);
		return 1;
	}
	snprintf(name, sizeof(name), "%s", pw->pw_name);
	fd = open("/dev/xnu-chan2", O_RDWR | O_CLOEXEC);
	if (fd < 0) {
		perror("xnu-sound: /dev/xnu-chan2");
		return 1;
	}
	mic = open("/dev/xnu-chan5", O_RDWR | O_CLOEXEC | O_NONBLOCK);
	sigaction(SIGINT, &sa, NULL);
	sigaction(SIGTERM, &sa, NULL);
	if (mic >= 0)
		ear = fork();
	if (!ear) {
		close(fd);
		be_user(uid, name, pw);
		setenv("PIPEWIRE_ALSA", "{ node.name=macOS-microphone node.description=macOS }", 1);
		if (source) {
			setenv("PIPEWIRE_NODE", source, 1);
			setenv("PIPEWIRE_ALSA", "{ node.name=macOS-microphone node.description=macOS node.dont-fallback=true node.linger=true }", 1);
		}
		_exit(hear(mic));
	}
	if (mic >= 0)
		close(mic);
	child = fork();
	if (child < 0) {
		perror("xnu-sound: fork");
		return 1;
	}
	if (!child) {
		be_user(uid, name, pw);
		if (sink) {	/* that one, and no other while it is away */
			setenv("PIPEWIRE_NODE", sink, 1);
			setenv("PIPEWIRE_ALSA", "{ node.name=macOS node.description=macOS node.dont-fallback=true node.linger=true }", 1);
		} else {
			setenv("PIPEWIRE_ALSA", "{ node.name=macOS node.description=macOS }", 1);
		}
		_exit(play(fd));
	}
	close(fd);
	while (!stop && waitpid(child, &st, WNOHANG) == 0) {
		if (geteuid() == 0)
			keep_access(name);
		usleep(500000);
	}
	kill(child, SIGTERM);
	waitpid(child, &st, 0);
	if (ear > 0) {
		kill(ear, SIGTERM);
		waitpid(ear, &st, 0);
	}
	return 0;
}
