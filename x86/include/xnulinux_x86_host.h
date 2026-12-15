/* SPDX-License-Identifier: BSD-2-Clause */
/*
 * The interface between XNU's hosted x86_64 machine layer (x86/xnu-build/patches, XNULINUX_X86) and its Linux loader
 * (x86/xnu86). One copy: setup.sh puts it in the XNU tree as EXTERNAL_HEADERS/xnulinux_x86/xnulinux_x86_host.h.
 *
 * The loader fills a struct xnulinux_x86_host in Linux's memory (mapped in both worlds) and stores its address in XNU's
 * global `xnulinux_host` before XNU runs. Every function pointer here is the loader's code, called from the foreign
 * world with interrupts off; each one hands over to Linux and comes back (or, for stop, does not come back).
 */
#ifndef XNULINUX_X86_HOST_H
#define XNULINUX_X86_HOST_H

#define XNULINUX_X86_HOST_MAGIC		0x3638584c554e5821ULL	/* "!XNULX86" */
#define XNULINUX_X86_HOST_VERSION	13

/*
 * The world switch's window (x86/fxk/fxk.h): this CPU's block of the host's, at the same address in every CR3 of XNU's,
 * kernel and user. XNU's entry and exit code at the user boundary use three of its words, with no register free
 * (movabs to and from an absolute address):
 *   LINUX_GS   Linux's per-CPU base. KERNEL_GS_BASE holds it while XNU's user code runs, not XNU's cpu_data: Linux's NMI
 *              and #MC entries and the host's interrupt gates, which XNU's IDT shares, swapgs to it from user mode.
 *              XNU's exits to user mode put it in the GS base just before their swapgs.
 *   KERNEL_GS  XNU's own GS base, its cpu_data (the host restores it from here too). XNU's entries from user mode put
 *              it in the GS base just after their swapgs; XNU stores it here when it loads its GS base.
 *   SCRATCH    a word for the register those entries and exits borrow, interrupts off.
 */
#define XNULINUX_X86_WIN_VA		0xffff800000000000
#define XNULINUX_X86_WIN_LINUX_GS_OFF	0x010
#define XNULINUX_X86_WIN_KERNEL_GS_OFF	0x118
#define XNULINUX_X86_WIN_LINUX_GS	(XNULINUX_X86_WIN_VA + XNULINUX_X86_WIN_LINUX_GS_OFF)
#define XNULINUX_X86_WIN_KERNEL_GS	(XNULINUX_X86_WIN_VA + XNULINUX_X86_WIN_KERNEL_GS_OFF)
#define XNULINUX_X86_WIN_SCRATCH	(XNULINUX_X86_WIN_VA + 0x160)

#ifndef __ASSEMBLER__

struct xnulinux_x86_host {
	unsigned long long magic;
	unsigned long long version;
	/* one line of console output (no newline needed); the string may be anywhere in XNU's memory */
	void (*puts)(const char *line);
	/* leave the foreign world for good: the loader's run of XNU ends with code */
	void (*stop)(unsigned long long code) __attribute__((noreturn));
	/*
	 * What XNU's own page tables need of the foreign world's (Idle_PTs_init merges them in before loading them):
	 * kernel_top, the top-level entries for slots 256..511 (Linux's kernel half and the world switch's window);
	 * linux_pdpt511 and linux_pdpt510, Linux's second-level tables of the two slots it shares with XNU, whose entries
	 * go into XNU's own second-level tables of those slots. Addresses in Linux's memory, mapped in both worlds.
	 */
	const unsigned long long *kernel_top;
	const unsigned long long *linux_pdpt511;
	const unsigned long long *linux_pdpt510;
	/* how many CPUs XNU may use (in place of ACPI's MADT) */
	unsigned long long ncpus;
	/*
	 * XNU's local APIC timer and IPIs (Linux owns the real local APIC): arm this CPU's timer for a TSC
	 * value (0: disarm); send an interrupt (vector, with the ICR's delivery mode bits) to a CPU of XNU's.
	 * Both may be called with interrupts off, in any context.
	 */
	void (*set_timer)(unsigned long long tsc_deadline);
	void (*send_ipi)(unsigned int cpu, unsigned int icr);
	/*
	 * XNU's IDT (docs/x86_64-boot.md, 4e): the host's gates, 256 of them, for what XNU leaves to Linux (NMI, #DF, #MC,
	 * #VE, #VC, hardware interrupts); where XNU's fault stack (its IST1) goes while it runs (the host loads it as
	 * IST7, which Linux does not use); and the host's table of 256 handler addresses, which XNU fills in and the
	 * host jumps to when it delivers one of XNU's own interrupts (its local APIC timer). All three are the host's
	 * memory: Linux's world cannot read XNU's.
	 */
	const void *idt;
	unsigned long long *fault_stack;
	unsigned long long *vectors;
	/*
	 * A disk (xnu86 disk=: a file on Linux), for XnuDisk through the kernel's linux64_disk_*: its size in bytes (0:
	 * none), and a buffer of the host's, mapped in both worlds, that disk_io moves data through. disk_io(0 read or
	 * 1 write, length, offset) moves length bytes (at most disk_bounce_size) between the file and the buffer;
	 * disk_io(2, 0, 0) flushes the file. It returns the bytes moved (or 0 for a flush), negative on an error.
	 * One caller at a time; it may let Linux run (the I/O sleeps). disk_io(8 + op, ...) only starts the request (0; not
	 * 0: use the plain op), and disk_io(16, 0, 0), or 17 for a flush, returns its result, -EINPROGRESS until then.
	 */
	unsigned long long disk_size;
	void *disk_bounce;
	unsigned long long disk_bounce_size;
	long long (*disk_io)(int op, unsigned long long length, unsigned long long offset);
	/*
	 * XNU's SYSCALL entry (IA32_LSTAR while XNU runs: the host swaps LSTAR with each world). Runs in the foreign world,
	 * no switch to Linux.
	 */
	void (*set_syscall)(unsigned long long entry);
	/*
	 * XNU has nothing to run (machine_idle, interrupts off): Linux waits for it, until XNU's timer deadline (at most
	 * 100 ms), with its own idle, and comes back with an interrupt pending when the deadline is due; XNU takes it with
	 * interrupts on for a moment, as after a hlt. In place of XNU's sti; hlt, whose wakeups by the local APIC timer
	 * came late or not at all on real hardware. NULL: XNU halts as before.
	 */
	void (*idle)(void);
	/*
	 * Host calls (fki_hostcall, /dev/xnu-hostcall), for XnuDrm through the kernel's linux64_hostcall(): request and
	 * reply share hostcall_bounce (mapped in both worlds, at most hostcall_bounce_size bytes). Returns the reply's
	 * length or a negative Linux errno (-ENODEV when no service is open). One caller at a time; may let Linux run.
	 * hostcall(XNULINUX_X86_HC_START | len, max) only starts the call (0; not 0: use the plain one), and
	 * hostcall(XNULINUX_X86_HC_POLL, 0) returns its result, -EINPROGRESS until then.
	 */
#define XNULINUX_X86_HC_START	(1ULL << 62)
#define XNULINUX_X86_HC_POLL	(1ULL << 63)
	void *hostcall_bounce;
	unsigned long long hostcall_bounce_size;
	long long (*hostcall)(unsigned long long len, unsigned long long max);
	/*
	 * SMP (version 10): this CPU's XNU logical CPU number (0..ncpus-1), per-CPU kernel GS base and fault stack
	 * (IST7) updates, and starting a secondary CPU at entry(arg) using cr3.
	 */
	unsigned int (*cpu_id)(void);
	void (*set_kernel_gs)(unsigned long long gs);
	void (*set_fault_stack)(unsigned long long stack_top);
	void (*start_cpu)(unsigned int cpu_num, unsigned long long entry, unsigned long long arg, unsigned long long cr3);
	/*
	 * The Ethernet link to Linux's xnu0 (version 11), for XnuEthernet through the kernel's linux64_net_*: net_send
	 * sends the frame of length bytes in net_tx, net_recv puts the next frame Linux sent in net_rx and returns its
	 * length (0: none waits). Each buffer is net_size bytes, mapped in both worlds; one caller at a time for each.
	 */
	void *net_tx;
	void *net_rx;
	unsigned long long net_size;
	long long (*net_send)(unsigned long long length);
	long long (*net_recv)(void);
	/*
	 * Byte channels to Linux processes (version 12; fki_chan_*, /dev/xnu-chanN), for the kernel's xnulinux_chan_*:
	 * chan(op, channel, length), op 0 open, 1 close, 2 read (into chan_bounce), 3 write (from it), 4 state (bit 0:
	 * the Linux end is open, bit 1: the stream is over). Bytes moved, the state, or a negative errno; it never waits.
	 * chan_bounce is chan_bounce_size bytes, mapped in both worlds: one caller at a time.
	 */
	void *chan_bounce;
	unsigned long long chan_bounce_size;
	long long (*chan)(int op, unsigned int channel, unsigned long long length);
	/*
	 * Disk requests at the same time (version 13): disk_bounce is disk_slots buffers of disk_bounce_size bytes, and
	 * disk_io's op carries the number of its buffer, shifted by XNULINUX_X86_DISK_SLOT_SHIFT. One caller at a time for
	 * each; a flush (which has none) covers the writes that are done when it starts. Slot 0 alone is the older interface.
	 */
#define XNULINUX_X86_DISK_SLOT_SHIFT	8
	unsigned long long disk_slots;
};
#endif /* __ASSEMBLER__ */

#endif
