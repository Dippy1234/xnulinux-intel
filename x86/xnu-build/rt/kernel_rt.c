// SPDX-License-Identifier: GPL-2.0-only
/*
 * What the x86_64 kernel takes from Apple's compiler runtime (libclang_rt.cc_kext.a, part of Apple's Command Line Tools,
 * not public): only the two LLVM profile-buffer functions OSKext's PGO support calls (OSKextGrabPgoDataLocked). This
 * kernel is not built with profile instrumentation, so there is never a profile to hand out: no size, and writing fails
 * (OSKext then answers EIO).
 */
#include <stdint.h>

uint64_t __llvm_profile_get_size_for_buffer_internal(const char *DataBegin, const char *DataEnd, const char *CountersBegin,
	const char *CountersEnd, const char *BitmapBegin, const char *BitmapEnd, const char *NamesBegin, const char *NamesEnd,
	const char *VTableBegin, const char *VTableEnd, const char *VNamesBegin, const char *VNamesEnd)
{
	return 0;
}

int __llvm_profile_write_buffer_internal(char *Buffer, const char *DataBegin, const char *DataEnd,
	const char *CountersBegin, const char *CountersEnd, const char *BitmapBegin, const char *BitmapEnd,
	const char *NamesBegin, const char *NamesEnd)
{
	return -1;
}
