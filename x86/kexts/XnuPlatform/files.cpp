// SPDX-License-Identifier: APSL-2.0
/*
 * Files for macOS's Data volume from the loader (x86/xnu86's files=, /chosen/xnulinux-files): Linux never writes the
 * disk, so what the hosted system needs changed on it (Setup Assistant's per-user state, say) is written here, by a
 * thread of this kext, through macOS's own APFS, once the folders the files go in exist (the Data volume mounts at
 * /System/Volumes/Data a few seconds into the boot). Each file is written whole: its bytes from the start, its size
 * then set to theirs, its owner, group and mode as given.
 */
#include <IOKit/IOLib.h>
extern "C" {
#include <sys/types.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/uio.h>
#include <sys/vnode.h>
#include <kern/thread.h>
errno_t VNOP_MKDIR(vnode_t dvp, vnode_t *vpp, struct componentname *cnp, struct vnode_attr *vap, vfs_context_t ctx);
}

#include "files.h"

static struct xnu_file *xnu_files;
static unsigned int xnu_nfiles;

/* Ensure missing subdirectories exist under /System/Volumes/Data/Library/ once the Data volume is mounted. */
static int
xnu_mkdir_under_library(const char *dir, vfs_context_t ctx)
{
	static const char prefix[] = "/System/Volumes/Data/Library/";
	const size_t plen = sizeof(prefix) - 1;
	char cur[XNU_FILE_PATH];
	vnode_t vp = NULLVP;

	if (strncmp(dir, prefix, plen) != 0) {
		return 0;
	}
	/* Wait until /System/Volumes/Data/Library itself is mounted and present */
	if (vnode_lookup("/System/Volumes/Data/Library", 0, &vp, ctx) != 0) {
		return 0;
	}
	int libdir = vnode_isdir(vp);
	vnode_put(vp);
	if (!libdir) {
		return 0;
	}

	strlcpy(cur, dir, sizeof(cur));
	for (char *p = cur + plen; *p; ) {
		char *slash = strchr(p, '/');
		if (slash) {
			*slash = 0;
		}
		vp = NULLVP;
		if (vnode_lookup(cur, 0, &vp, ctx) == 0) {
			int ok = vnode_isdir(vp);
			vnode_put(vp);
			if (!ok) {
				return 0;
			}
		} else {
			char *comp = strrchr(cur, '/');
			if (!comp || comp == cur) {
				return 0;
			}
			*comp = 0;
			vnode_t dvp = NULLVP;
			if (vnode_lookup(cur, 0, &dvp, ctx) != 0) {
				*comp = '/';
				return 0;
			}
			*comp = '/';
			char *name = comp + 1;
			struct componentname cn;
			memset(&cn, 0, sizeof(cn));
			cn.cn_nameiop = CREATE;
			cn.cn_flags = ISLASTCN;
			cn.cn_pnbuf = name;
			cn.cn_pnlen = (int)strlen(name) + 1;
			cn.cn_nameptr = name;
			cn.cn_namelen = (int)strlen(name);
			struct vnode_attr va;
			VATTR_INIT(&va);
			VATTR_SET(&va, va_type, VDIR);
			VATTR_SET(&va, va_mode, 0755);
			VATTR_SET(&va, va_uid, 0);
			VATTR_SET(&va, va_gid, 0);
			vnode_t newvp = NULLVP;
			int err = VNOP_MKDIR(dvp, &newvp, &cn, &va, ctx);
			vnode_put(dvp);
			if (newvp != NULLVP) {
				vnode_put(newvp);
			}
			if (err != 0 && err != EEXIST) {
				IOLog("XnuPlatform: mkdir %s failed (error %d)\n", cur, err);
				return 0;
			}
		}
		if (!slash) {
			break;
		}
		*slash = '/';
		p = slash + 1;
	}
	return 1;
}

/* the folder the file goes in exists (and is a folder) */
static int
xnu_file_folder(const char *path)
{
	char parent[XNU_FILE_PATH];
	char *slash;
	vnode_t vp = NULLVP;
	vfs_context_t ctx;
	int err, dir = 0;

	strlcpy(parent, path, sizeof(parent));
	slash = strrchr(parent, '/');
	if (slash == nullptr || slash == parent) {
		return 0;
	}
	*slash = 0;
	ctx = vfs_context_create(nullptr);
	if (ctx == nullptr) {
		return 0;
	}
	err = vnode_lookup(parent, 0, &vp, ctx);
	if (!err) {
		dir = vnode_isdir(vp);
		vnode_put(vp);
	} else {
		dir = xnu_mkdir_under_library(parent, ctx);
	}
	vfs_context_rele(ctx);
	return dir;
}

static int
xnu_file_write(const struct xnu_file *f)
{
	vfs_context_t ctx = vfs_context_create(nullptr);
	struct vnode_attr va;
	vnode_t vp = NULLVP;
	uio_t uio;
	int err, cerr;

	if (ctx == nullptr) {
		return ENOMEM;
	}
	err = vnode_open(f->path, O_CREAT | FWRITE | O_NOFOLLOW, (int)(f->mode & 07777), VNODE_LOOKUP_NOFOLLOW, &vp, ctx);
	if (err) {
		vfs_context_rele(ctx);
		return err;
	}
	if (!vnode_isreg(vp)) {
		err = EFTYPE;
	}
	if (!err && f->len) {
		const uint32_t max_chunk = 1u << 20;
		uint32_t off = 0;
		while (!err && off < f->len) {
			uint32_t piece = f->len - off;
			if (piece > max_chunk) {
				piece = max_chunk;
			}
			uio = uio_create(1, (off_t)off, UIO_SYSSPACE, UIO_WRITE);
			if (uio == nullptr) {
				err = ENOMEM;
			} else {
				uio_addiov(uio, CAST_USER_ADDR_T((const uint8_t *)f->data + off), piece);
				err = VNOP_WRITE(vp, uio, IO_UNIT | (off + piece == f->len ? IO_SYNC : 0), ctx);
				if (!err && uio_resid(uio)) {
					err = EIO;
				}
				uio_free(uio);
			}
			off += piece;
		}
	}
	if (!err) {
		/* the size the bytes have (what an older, longer file had beyond them goes), owner, group, mode */
		VATTR_INIT(&va);
		VATTR_SET(&va, va_data_size, f->len);
		VATTR_SET(&va, va_uid, f->uid);
		VATTR_SET(&va, va_gid, f->gid);
		VATTR_SET(&va, va_mode, f->mode & 07777);
		err = vnode_setattr(vp, &va, ctx);
	}
	cerr = vnode_close(vp, FWRITE, ctx);
	vfs_context_rele(ctx);
	return err ? err : cerr;
}

static void
xnu_files_thread(void *arg, wait_result_t wr)
{
	unsigned int left = xnu_nfiles, tries, i;

	(void)arg;
	(void)wr;
	/* a second apart, for up to half an hour: the Data volume, then each user's folders, come when they come */
	for (tries = 0; left && tries < 1800; tries++) {
		for (i = 0; i < xnu_nfiles; i++) {
			struct xnu_file *f = &xnu_files[i];
			int err;

			if (f->done || !xnu_file_folder(f->path)) {
				continue;
			}
			err = xnu_file_write(f);
			if (!err) {
				f->done = 1;
				left--;
				IOLog("XnuPlatform: wrote %s (%u bytes, owner %u:%u, mode %o)\n", f->path, f->len, f->uid,
				    f->gid, f->mode & 07777);
			} else if (err != f->error) {
				f->error = err;
				IOLog("XnuPlatform: writing %s failed (error %d): trying again\n", f->path, err);
			}
		}
		if (left) {
			IOSleep(1000);
		}
	}
	if (left) {
		IOLog("XnuPlatform: %u of the loader's %u file(s) not written in half an hour\n", left, xnu_nfiles);
	} else {
		IOLog("XnuPlatform: the loader's %u file(s) written\n", xnu_nfiles);
	}
}

extern "C" void
xnu_files_start(struct xnu_file *files, unsigned int n)
{
	thread_t thread;

	if (n == 0) {
		return;
	}
	xnu_files = files;
	xnu_nfiles = n;
	if (kernel_thread_start(xnu_files_thread, nullptr, &thread) != KERN_SUCCESS) {
		IOLog("XnuPlatform: no thread to write the loader's files\n");
		return;
	}
	thread_deallocate(thread);
}
