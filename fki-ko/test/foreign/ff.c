// SPDX-License-Identifier: GPL-2.0-only
/* fki's lent pages (fki_foreign.c) on a real kernel: fki.ko and fftest.ko loaded, root, no hosted system. PASS or FAIL. */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>
struct rg { uint64_t pa, len; };
struct fo { uint64_t ranges, count; };
#define LEND _IOW('X', 4, struct fo)
#define HELD _IOW('X', 5, struct fo)
static int bad;
#define CK(x, ...) do { int ok_ = (x); printf("%s: ", ok_ ? "ok  " : "FAIL"); printf(__VA_ARGS__); puts(""); bad |= !ok_; } while (0)
static int hc, ft;
static int lend(struct rg *r, int n) { struct fo a = { (uintptr_t)r, n }; return ioctl(hc, LEND, &a); }
static int held(struct rg *r, int n) { struct fo a = { (uintptr_t)r, n }; return ioctl(hc, HELD, &a); }
static int count(uint64_t pa, uint64_t *word) { uint64_t v[2] = { pa }; ioctl(ft, 0xf05, v); if (word) *word = v[0]; return (int)v[1]; }
static int removed(const char *m) { return syscall(SYS_delete_module, m, O_NONBLOCK) ? -errno : 0; }
int main(void)
{
	uint64_t pa[2], w, k;
	setbuf(stdout, NULL);
	hc = open("/dev/xnu-hostcall", O_RDWR); ft = open("/dev/fftest", O_RDWR);
	if (hc < 0 || ft < 0 || ioctl(ft, 0xf01, pa)) { perror("setup"); puts("FAIL"); return 1; }
	struct rg a[4] = { { pa[0] + 0x3000, 0x2000 }, { pa[1] + 0x100000, 0x280000 }, { pa[0] + 0x1000, 0x1000 }, { pa[1], 0x1000 } };
	struct rg b[1] = { { pa[0] + 0x3ff000, 0x2000 } }, c[1] = { { 0x1000, 0x1000 } }, d[1] = { { pa[0] + 1, 0x1000 } }, e[1] = { { pa[0], 1ull << 40 } };
	CK(held(a, 4) == 0, "nothing lent: not held");
	if (pa[0] + 0x400000 != pa[1]) CK(lend(b, 1) < 0 && errno == EFAULT, "a range past the region's end is refused");
	CK(lend(c, 1) < 0 && errno == EFAULT, "a page of Linux's own is refused");
	CK(lend(d, 1) < 0 && errno == EINVAL, "an unaligned range is refused");
	CK(lend(e, 1) < 0 && errno == EINVAL, "a giant range is refused");
	CK(lend(a, 0) < 0 && errno == EINVAL, "no range is refused");
	int fd = lend(a, 4);
	CK(fd >= 0, "four pieces lent"); CK(held(a, 4) == 1, "held"); CK(held(a, 3) == 0, "another list is not");
	size_t size = lseek(fd, 0, SEEK_END);
	CK(size == 0x284000, "its size is %#zx", size);
	uint64_t *m = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	CK(m != MAP_FAILED, "mapped");
	int wrong = 0; size_t at = 0;
	for (int i = 0; i < 4; i++) for (k = 0; k < a[i].len; k += 8, at += 8) wrong += m[at / 8] != a[i].pa + k;
	CK(!wrong && at == size, "every word is the named pages', in order (%d wrong)", wrong);
	uint64_t *m2 = mmap(NULL, 0x3000, PROT_READ, MAP_SHARED, fd, 0x1000);
	CK(m2 != MAP_FAILED && m2[0] == a[0].pa + 0x1000 && m2[512] == a[1].pa, "a mapping from the second page");
	CK(mmap(NULL, size + 4096, PROT_READ, MAP_SHARED, fd, 0) == MAP_FAILED, "a longer mapping is refused");
	m[0] = 42; count(a[0].pa, &w); CK(w == 42, "a write reaches the foreign kernel's page");
	long n = ioctl(ft, 0xf03, fd);
	CK(n == 0x284, "a driver imports it: %ld pages", n);
	CK(removed("fki") != 0, "fki.ko does not unload meanwhile");
	close(fd); munmap(m, size); munmap(m2, 0x3000);
	CK(held(a, 4) == 1, "the driver still holds it");
	ioctl(ft, 0xf02, 0);	/* the foreign kernel stops and frees its memory, as rmmod xnu86 does */
	usleep(200000);
	count(pa[1] + 0x100000, &w);
	CK(count(pa[0], NULL) == 1 && count(pa[1], NULL) == 1 && w == pa[1] + 0x100000, "its memory has not gone back to Linux");
	CK(lend(a, 4) < 0 && errno == EFAULT, "and is not lent again");
	ioctl(ft, 0xf04, 0);	/* the driver lets go */
	usleep(300000);
	CK(held(a, 4) == 0, "not held any more");
	CK(count(pa[0], NULL) == 0 && count(pa[1], NULL) == 0, "its memory is Linux's again");
	CK(ioctl(ft, 0xf01, pa) == 0, "memory again for a next run");
	struct rg g[1] = { { pa[0], 0x400000 } };
	for (k = 0; k < 2000; k++) { int f = lend(g, 1); if (f < 0) break; close(f); }
	CK(k == 2000, "lent and let go 2000 times"); usleep(300000); CK(held(g, 1) == 0, "not held");
	ioctl(ft, 0xf02, 0); CK(count(pa[0], NULL) == 0, "freed at once when nothing is lent");
	close(ft); close(hc);
	CK(removed("fftest") == 0 && removed("fki") == 0, "both modules unload");
	puts(bad ? "RESULT FAIL" : "RESULT PASS");
	return bad;
}
