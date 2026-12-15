// SPDX-License-Identifier: GPL-2.0-only
/* What osfmk/i386/sha256_ni.c takes from XNU, for sha256_ni_test.py: CR0.TS and the interrupt flag are two variables. */
#include <cpuid.h>
#include <stdint.h>
typedef int boolean_t;
#define FALSE 0
#define CR0_TS 8
enum { eax, ebx, ecx, edx };
extern int ts, interrupts, preemption, wrong;
static inline void cpuid(uint32_t *r) { __cpuid_count(r[0], r[2], r[0], r[1], r[2], r[3]); }
static inline unsigned long get_cr0(void) { return ts ? CR0_TS : 0; }
static inline void clear_ts(void) { wrong += interrupts || !preemption; ts = 0; }	/* an interrupt would set it again */
static inline void set_ts(void) { wrong += interrupts || !preemption; ts = 1; }
static inline boolean_t ml_set_interrupts_enabled(boolean_t on) { int was = interrupts; interrupts = on; return was; }
static inline void disable_preemption(void) { preemption++; }
static inline void enable_preemption(void) { preemption--; }
