// SPDX-License-Identifier: GPL-2.0-or-later OR LGPL-3.0-or-later

// The iOS SDK has no <libproc.h>; libSystem exports its calls all the same. The one call the
// bundle makes and the records it fills, as XNU's bsd/sys/proc_info.h lays them out.
#ifndef IDROID_COMPAT_LIBPROC_H_
#define IDROID_COMPAT_LIBPROC_H_

#include <stdint.h>
#include <sys/cdefs.h>
#include <sys/mount.h>
#include <sys/param.h>
#include <sys/types.h>

#define PROC_PIDREGIONPATHINFO 8

struct proc_regioninfo {
	uint32_t pri_protection;
	uint32_t pri_max_protection;
	uint32_t pri_inheritance;
	uint32_t pri_flags;
	uint64_t pri_offset;
	uint32_t pri_behavior;
	uint32_t pri_user_wired_count;
	uint32_t pri_user_tag;
	uint32_t pri_pages_resident;
	uint32_t pri_pages_shared_now_private;
	uint32_t pri_pages_swapped_out;
	uint32_t pri_pages_dirtied;
	uint32_t pri_ref_count;
	uint32_t pri_shadow_depth;
	uint32_t pri_share_mode;
	uint32_t pri_private_pages_resident;
	uint32_t pri_shared_pages_resident;
	uint32_t pri_obj_id;
	uint32_t pri_depth;
	uint64_t pri_address;
	uint64_t pri_size;
};

struct vinfo_stat {
	uint32_t vst_dev;
	uint16_t vst_mode;
	uint16_t vst_nlink;
	uint64_t vst_ino;
	uid_t vst_uid;
	gid_t vst_gid;
	int64_t vst_atime;
	int64_t vst_atimensec;
	int64_t vst_mtime;
	int64_t vst_mtimensec;
	int64_t vst_ctime;
	int64_t vst_ctimensec;
	int64_t vst_birthtime;
	int64_t vst_birthtimensec;
	off_t vst_size;
	int64_t vst_blocks;
	int32_t vst_blksize;
	uint32_t vst_flags;
	uint32_t vst_gen;
	uint32_t vst_rdev;
	int64_t vst_qspare[2];
};

struct vnode_info {
	struct vinfo_stat vi_stat;
	int vi_type;
	int vi_pad;
	fsid_t vi_fsid;
};

struct vnode_info_path {
	struct vnode_info vip_vi;
	char vip_path[MAXPATHLEN];
};

struct proc_regionwithpathinfo {
	struct proc_regioninfo prp_prinfo;
	struct vnode_info_path prp_vip;
};

__BEGIN_DECLS
int proc_pidinfo(int pid, int flavor, uint64_t arg, void *buffer, int buffersize);
__END_DECLS

#endif
