/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * XnuDarwin27: macOS 27's user space on Tahoe's Intel kexts. Only in the collection made for macOS 27.
 *
 * macOS 27 has no Intel kexts, so Tahoe's Sandbox runs there, and two things it is asked are new to it: a compiled
 * profile numbers its operations as 27's libsandbox does (Tahoe's profile_init refuses the count: EINVAL, and the
 * daemon stops itself), and dirhelper asks to verify a directory's storage class (call 0x108) before it makes
 * /var/folders. The translation is hao's (sandbox_profile.h, sandbox_storage_class.h, sandbox_table.h). kcgen's
 * --detour sends the two functions of Sandbox here and gives each its original's way in (x27_*_original).
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/vnode.h>
#include <libkern/OSAtomic.h>
#include <libkern/libkern.h>
#include <string.h>

#include "sandbox_profile.h"
#include "sandbox_storage_class.h"
#include "sandbox_table.h"

struct proc;
extern "C" {
extern int vnode_getfromfd(vfs_context_t ctx, int fd, vnode_t *vpp);
extern int mac_vnop_getxattr(vnode_t vp, const char *name, char *buf, size_t len, size_t *attrlen);

/* Room for the displaced instructions and the jump back: kcgen fills it, and refuses anything but this pattern. */
#define ORIGINAL(name) __asm__(".text\n.globl _" #name "\n.p2align 4\n_" #name ":\n.fill 32, 1, 0xcc\n")
ORIGINAL(x27_profile_init_original);
ORIGINAL(x27_policy_syscall_original);
extern int x27_profile_init_original(void *profile, unsigned char *data, size_t size);
extern int x27_policy_syscall_original(struct proc *p, int call, user_addr_t arg);

int x27_profile_init(void *profile, unsigned char *data, size_t size);
int x27_policy_syscall(struct proc *p, int call, user_addr_t arg);
}

static volatile UInt32 x27_logged;      /* the messages already given: one of each is enough */

static int
x27_first(UInt32 bit)
{
	return !(OSBitOrAtomic(bit, &x27_logged) & bit);
}

int
x27_profile_init(void *profile, unsigned char *data, size_t size)
{
	size_t length;
	unsigned reason;
	int status = sandbox_profile_adapt(data, size, &sandbox_layout, &length, &reason);

	if (status == SANDBOX_ADAPTED && x27_first(1u << 31)) {
		printf("XnuDarwin27: Sandbox profiles go from %u to %u operations\n", sandbox_layout.target_ops,
		    sandbox_layout.donor_ops);
	} else if (status == SANDBOX_REFUSED && x27_first(reason)) {
		printf("XnuDarwin27: a Sandbox profile could not be translated (reason %#x)\n", reason);
	}
	return x27_profile_init_original(profile, data, length);
}

static int
x27_verify_storage_class(user_addr_t arg)
{
	uint64_t request[2];
	char requested[SANDBOX_CLASS_MAX], value[SANDBOX_CLASS_MAX] = { 0 };
	size_t length = 0;
	vnode_t vp;
	int fd, error;

	if ((error = copyin(arg, request, sizeof(request)))) {
		return error;
	}
	if (!request[1]) {
		return EINVAL;
	}
	if ((error = copyinstr(request[1], requested, sizeof(requested), &length)) ||
	    (error = sandbox_storage_class_fd(request[0], &fd)) ||
	    (error = vnode_getfromfd(vfs_context_current(), fd, &vp))) {
		return error;
	}
	length = 0;
	error = mac_vnop_getxattr(vp, "com.apple.rootless", value, sizeof(value), &length);
	vnode_put(vp);
	if (error) {
		return error;
	}
	if (length >= sizeof(value)) {
		return ERANGE;
	}
	value[length] = 0;
	return sandbox_storage_class_verdict(value, length, requested);
}

int
x27_policy_syscall(struct proc *p, int call, user_addr_t arg)
{
	return call == SANDBOX_VERIFY_STORAGE_CLASS ? x27_verify_storage_class(arg) :
	       x27_policy_syscall_original(p, call, arg);
}
