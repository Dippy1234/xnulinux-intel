/* SPDX-License-Identifier: GPL-2.0-only */
/* Shared between fki's own files (not part of the interface in fki.h). */
#ifndef FKI_INTERNAL_H
#define FKI_INTERNAL_H

/* Run fn(arg) where Linux may run it (a Linux-compliant stack), keeping the caller's exception mask. */
void fki_linux_runs_ext(void (*fn)(void *), void *arg);

/* Architecture backend hooks (fki_arm64.c). */
int fki_arch_init(void);
void fki_arch_exit(void);
void fki_arch_linux_runs(void (*fn)(void *), void *arg);
void fki_fpsimd_forget(void);

int fki_cpu_map(int cpu);
int fki_hostcall_init(void);
void fki_hostcall_exit(void);
int fki_chan_init(void);
void fki_chan_exit(void);
/* The foreign kernel's memory lent to Linux's drivers (fki_foreign.c). */
struct fki_phys_range { __u64 pa, len; };
void fki_foreign_region(const struct fki_region *r);
bool fki_foreign_region_done(const struct fki_region *r);
void fki_contig_release(struct fki_region *r);		/* the backend's free, with no driver to wait for */
long fki_foreign_lend(u64 ranges, u64 count);
long fki_foreign_held(u64 ranges, u64 count);
void fki_foreign_exit(void);
/* Raise host events (fki.h: FKI_EVENT_*), from any Linux context. */
void fki_event_raise(unsigned int events);
#endif
