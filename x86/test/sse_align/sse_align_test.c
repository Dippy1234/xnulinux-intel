// SPDX-License-Identifier: GPL-2.0-only
/*
 * The kernel's stand-in for SSE instructions with a misaligned operand (osfmk/i386/sse_align.h, patch 0030) against the
 * processor: random instructions of every kind it may meet are run with an aligned operand for real, and by the stand-in.
 *   cc -O1 -I XNU/osfmk sse_align_test.c && ./a.out
 */
#include <i386/sse_align.h>
#include <signal.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

static sigjmp_buf out;
static void fault(int s) { siglongjmp(out, s); }
static uint64_t rnd(void) { return (uint64_t)mrand48() << 32 ^ (uint32_t)mrand48(); }

static void fill(sse_reg *r)
{
	switch (rnd() % 4) {
	case 0: r->q[0] = rnd(); r->q[1] = rnd(); break;
	case 1: for (int i = 0; i < 4; i++) { float f = (float)(int)rnd() / 1000.0f; memcpy(&r->d[i], &f, 4); } break;
	case 2: for (int i = 0; i < 2; i++) { double f = (double)(int)rnd() / 1000.0; memcpy(&r->q[i], &f, 8); } break;
	default: r->q[0] = rnd() % 40; r->q[1] = rnd() % 40; break;
	}
}

int main(void)
{
	static const uint8_t pfx[4] = { 0, 0x66, 0xf3, 0xf2 };
	static uint8_t arena[65536] __attribute__((aligned(4096)));
	static struct sse_image before, real, mine, saved;
	uint8_t *code = mmap(0, 4096, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS | MAP_32BIT, -1, 0);
	long done = 0, kinds = 0, bad = 0;

	if (code == MAP_FAILED) { perror("mmap"); return 1; }
	signal(SIGSEGV, fault); signal(SIGILL, fault); signal(SIGFPE, fault); signal(SIGBUS, fault);
	for (int map = 1; map <= 3; map++) for (int pre = 0; pre < 4; pre++) for (int op = 0; op < 256; op++) {
		int known = 0;

		if (map == 1 && (op == 0x38 || op == 0x3a)) continue;        /* the other two maps */

		for (int n = 0; n < 400; n++) {
			uint64_t gpr[16] = { 0 };
			uint8_t *p = code;
			unsigned rex = 0x40 | (rnd() & 7), form = rnd() % 5, reg = rnd() & 7, off = 16 * (rnd() % 256), idx;
			uint8_t *at = arena + 8192 + off;
			struct sse_insn in;
			sse_reg mem, after;

			/* the instruction: operand by [rax/r8 + ...], the forms that do not need other registers */
			if (pre) *p++ = pfx[pre];
			if (rex & 2) form = 3;          /* an index register */
			*p++ = rex;
			*p++ = 0x0f; if (map > 1) *p++ = map == 2 ? 0x38 : 0x3a;
			*p++ = op;
			idx = (rex & 2) ? 9 : 1;        /* r9 or rcx */
			if (form == 0) *p++ = reg << 3, gpr[(rex & 1) * 8] = (uint64_t)at;
			else if (form == 1) *p++ = 0x40 | reg << 3, *p++ = 0xf0, gpr[(rex & 1) * 8] = (uint64_t)at + 16;
			else if (form == 2) { int32_t d = -0x1230; *p++ = 0x80 | reg << 3; memcpy(p, &d, 4); p += 4; gpr[(rex & 1) * 8] = (uint64_t)at + 0x1230; }
			else if (form == 3) *p++ = 0x44 | reg << 3, *p++ = 0x80 | 1 << 3, *p++ = 0x10, gpr[idx] = 100, gpr[(rex & 1) * 8] = (uint64_t)at - 416;
			else { *p++ = 0x04 | reg << 3; *p++ = 0x20; gpr[(rex & 1) * 8] = (uint64_t)at; }        /* sib, no index */
			*p++ = rnd(); p[0] = p[1] = p[2] = 0x90;        /* an immediate, if it takes one; else dropped below */
			if (!sse_insn_decode(code, p - code, (uint64_t)code, gpr, &in)) continue;
			code[in.length] = 0xc3;
			if (in.addr != (uint64_t)at || in.reg != (reg | (rex & 4) << 1)) { bad++; printf("address or register: map %d pfx %d op %02x form %u\n", map, pre, op, form); break; }
			__asm__ volatile ("fxsave64 %0" : "=m" (before));
			for (int i = 0; i < 16; i++) fill(&before.xmm[i]);
			fill(&mem); memcpy(at, &mem, 16);
			mine = before; after = mem;
			__asm__ volatile ("fxsave64 %0" : "=m" (saved));
			idx = sse_insn_run(&in, &mine, &after);
			__asm__ volatile ("fxrstor64 %0" : : "m" (saved));
			if (idx) {
				/* for real */
				if (sigsetjmp(out, 1)) { bad++; printf("the processor refuses map %d pfx %d op %02x\n", map, pre, op); break; }
				register uint64_t r8 __asm__("r8") = gpr[8], r9 __asm__("r9") = gpr[9];
				__asm__ volatile ("fxsave64 %0\n\tfxrstor64 %2\n\tcall *%3\n\tfxsave64 %1\n\tfxrstor64 %0"
				    : "=m" (saved), "=m" (real) : "m" (before), "D" (code), "a" (gpr[0]), "c" (gpr[1]), "r" (r8), "r" (r9)
				    : "memory", "cc");
			} else break;
			known = 1; done++;
			if (memcmp(real.xmm, mine.xmm, sizeof real.xmm) || memcmp(at, &after, 16)) {
				bad++; printf("another result: map %d pfx %d op %02x imm %02x reg %u\n", map, pre, op, in.imm, in.reg); break;
			}
		}
		kinds += known;
	}
	printf("%ld instructions of %ld kinds run both ways, %ld wrong\n", done, kinds, bad);
	return bad != 0;
}
