// SPDX-License-Identifier: APSL-2.0
/* files.cpp: the loader's files for macOS's Data volume (x86/xnu86 files=), written once their folders exist */
#ifndef XNU_FILES_H
#define XNU_FILES_H

#include <stdint.h>

#define XNU_FILE_PATH 1024

struct xnu_file {
	char path[XNU_FILE_PATH];       /* absolute: /System/Volumes/Data/ and the loader's path */
	const void *data;
	uint32_t len, uid, gid, mode;
	int done, error;
};

#ifdef __cplusplus
extern "C" {
#endif
void xnu_files_start(struct xnu_file *files, unsigned int n);
#ifdef __cplusplus
}
#endif

#endif
