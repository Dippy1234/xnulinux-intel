// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * HiDPI ("Retina") on the hosted macOS's panel. macOS offers a screen's modes at twice the size only when
 * DisplayResolutionEnabled is set in /Library/Preferences/com.apple.windowserver.plist. As root (a LaunchDaemon) this
 * sets that one key, leaving the rest of the file; as root and as the user (a LaunchAgent) it then picks the HiDPI mode of
 * the panel's full resolution, once for each resolution: what is chosen in System Settings after that stays.
 */
#include <CoreGraphics/CoreGraphics.h>
#include <fcntl.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static FILE *out;

static void enable(void)
{
	CFStringRef app = CFSTR("com.apple.windowserver"), key = CFSTR("DisplayResolutionEnabled");
	CFPropertyListRef have = CFPreferencesCopyValue(key, app, kCFPreferencesAnyUser, kCFPreferencesCurrentHost);

	if (!have || CFGetTypeID(have) != CFBooleanGetTypeID() || !CFBooleanGetValue(have)) {
		CFPreferencesSetValue(key, kCFBooleanTrue, app, kCFPreferencesAnyUser, kCFPreferencesCurrentHost);
		fprintf(out, "xnu-hidpi: HiDPI modes on: %d\n",
		    CFPreferencesSynchronize(app, kCFPreferencesAnyUser, kCFPreferencesCurrentHost));
	}
	if (have)
		CFRelease(have);
}

/* 1: nothing (more) to do, 0: not yet */
static int pick(const char *dir)
{
	CGDirectDisplayID d = CGMainDisplayID();
	CGDisplayModeRef cur = d ? CGDisplayCopyDisplayMode(d) : NULL, best = NULL;
	const void *k[] = { kCGDisplayShowDuplicateLowResolutionModes }, *v[] = { kCFBooleanTrue };
	CGDisplayConfigRef cf;
	char mark[1100];
	int err, fd;

	if (!cur)
		return 0;
	if (CGDisplayModeGetPixelWidth(cur) > CGDisplayModeGetWidth(cur)) {
		fprintf(out, "xnu-hidpi: the screen looks like %zux%zu, drawn with %zux%zu\n", CGDisplayModeGetWidth(cur),
		    CGDisplayModeGetHeight(cur), CGDisplayModeGetPixelWidth(cur), CGDisplayModeGetPixelHeight(cur));
		return 1;
	}
	CFDictionaryRef opt = CFDictionaryCreate(NULL, k, v, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
	CFArrayRef all = CGDisplayCopyAllDisplayModes(d, opt);
	for (CFIndex i = 0; all && i < CFArrayGetCount(all); i++) {
		CGDisplayModeRef m = (CGDisplayModeRef)CFArrayGetValueAtIndex(all, i);

		if (CGDisplayModeGetPixelWidth(m) == 2 * CGDisplayModeGetWidth(m) &&
		    (!best || CGDisplayModeGetPixelWidth(m) > CGDisplayModeGetPixelWidth(best)))
			best = m;
	}
	if (!best)
		return 0;
	snprintf(mark, sizeof(mark), "%s/.xnu-hidpi-%zux%zu", dir, CGDisplayModeGetPixelWidth(best), CGDisplayModeGetPixelHeight(best));
	if (access(mark, F_OK) == 0)
		return 1;
	err = CGBeginDisplayConfiguration(&cf);
	if (!err)
		err = CGConfigureDisplayWithDisplayMode(cf, d, best, NULL);
	if (!err)
		err = CGCompleteDisplayConfiguration(cf, kCGConfigurePermanently);
	fprintf(out, "xnu-hidpi: looks like %zux%zu, drawn with %zux%zu: %d\n", CGDisplayModeGetWidth(best),
	    CGDisplayModeGetHeight(best), CGDisplayModeGetPixelWidth(best), CGDisplayModeGetPixelHeight(best), err);
	if (err)
		return 0;
	fd = open(mark, O_CREAT | O_WRONLY, 0644);
	if (fd >= 0)
		close(fd);
	return 1;
}

int main(int argc, char **argv)
{
	int tries = argc > 1 ? atoi(argv[1]) : 0;
	char dir[1024] = "/Library/Application Support";
	struct passwd *pw;

	out = fopen("/dev/console", "w");
	if (!out)
		out = stderr;
	setvbuf(out, NULL, _IOLBF, 0);
	if (getuid() == 0)
		enable();
	else if ((pw = getpwuid(getuid())))
		snprintf(dir, sizeof(dir), "%s/Library/Application Support", pw->pw_dir);
	/* each try is a new process: one that asked before WindowServer was there never gets its display */
	sleep(3);
	if (pick(dir))
		return 0;
	if (tries < 40) {
		char n[12];

		snprintf(n, sizeof(n), "%d", tries + 1);
		execl(argv[0], argv[0], n, (char *)NULL);
	}
	fprintf(out, "xnu-hidpi: no HiDPI mode here (after the next start of macOS, if they were only now turned on)\n");
	return 0;
}
