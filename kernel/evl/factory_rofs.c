// SPDX-License-Identifier: GPL-2.0
/*
 * Read-only host VFS mirror of LKL's authoritative /dev/evl hierarchy.
 *
 * Mounted automatically at host /dev/evl via an S_AUTOMOUNT directory in
 * devtmpfs (and also mountable manually via `mount -t evl_rofs none /dev/evl`).
 *
 * Security invariants:
 * - Superblock is unconditionally SB_RDONLY | SB_NOEXEC | SB_NOSUID.
 * - All opens with FMODE_WRITE / O_WRONLY / O_RDWR / O_CREAT / O_TRUNC /
 *   O_APPEND are rejected with -EROFS even for root (CAP_DAC_OVERRIDE).
 * - Host fds never set f_oob_state.data and cannot be used by oob_* or lkl_*.
 * - Only public readable streams (read/poll) and explicit GET_* read-only
 *   query ioctls are permitted; write, mmap, EVL_IOC_CLONE, and all mutating
 *   ioctls return -EROFS.
 * - Private elements are never published to this mirror.
 */

#include <linux/kernel.h>
#include <linux/string.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/mutex.h>
#include <linux/atomic.h>
#include <linux/fs.h>
#include <linux/fs_context.h>
#include <linux/mount.h>
#include <linux/namei.h>
#include <linux/dcache.h>
#include <linux/poll.h>
#include <linux/statfs.h>
#include <linux/uaccess.h>
#include <uapi/evl/control-abi.h>
#include <uapi/evl/clock-abi.h>
#include <uapi/evl/thread-abi.h>
#include <uapi/evl/sched-abi.h>
#include <evl/control.h>
#include "factory_internal.h"

#define EVL_ROFS_MAGIC		0x45564c52UL /* 'EVLR' */
#define EVL_ROFS_MAX_NODES	512
#define EVL_ROFS_MAX_DIRS	32
#define EVL_ROFS_MAX_POLL_PINS	128

#define EVL_ROFS_ROOT_INO	1UL
#define EVL_ROFS_DIR_INO_BASE	100UL
#define EVL_ROFS_NODE_INO_BASE	1000UL

struct evl_rofs_dir {
	bool live;
	u32 gen;
	unsigned int refcnt;
	char name[EVL_ELEMENT_NAME_MAX];
};

struct evl_rofs_node {
	bool live;
	u32 gen;
	u32 dir_idx; /* 0 = root /dev/evl, >=1 = 1-based index into rofs_dirs */
	char name[EVL_ELEMENT_NAME_MAX];
	enum evl_lkl_node_kind kind;
	struct evl_factory *fac;
	u32 export_id;
	u32 export_gen;
};

struct evl_rofs_inode_info {
	bool is_dir;
	u32 id;  /* 0 for root, 1-based dir_idx or node_idx */
	u32 gen;
};

/*
 * fbind MUST remain the first member so element_of(filp, ...) resolves
 * through filp->private_data cleanly without ever storing evl_element *.
 * Read and ioctl bind transiently per-call so idle host fds never pin
 * trusted elements or consume trusted bindings[] slots; poll pins lazily
 * under a strict cap (EVL_ROFS_MAX_POLL_PINS).
 */
struct evl_rofs_file_ctx {
	struct evl_file_binding fbind;
	struct mutex poll_lock;
	bool poll_pinned;
	enum evl_lkl_node_kind kind;
	struct evl_factory *fac;
	u32 export_id;
	u32 export_gen;
};

static struct evl_rofs_dir rofs_dirs[EVL_ROFS_MAX_DIRS];
static struct evl_rofs_node rofs_nodes[EVL_ROFS_MAX_NODES];
static DEFINE_SPINLOCK(rofs_lock);
static atomic_t rofs_poll_pins = ATOMIC_INIT(0);

static struct vfsmount *rofs_devtmpfs_mnt;
static struct dentry *rofs_devtmpfs_evl_dentry;
static bool rofs_registered;

static const struct inode_operations evl_rofs_dir_iops;
static const struct file_operations evl_rofs_dir_fops;
static const struct file_operations evl_rofs_node_fops;
static struct file_system_type evl_rofs_fs_type;

/* ------------------------------------------------ Mirror Table API */

static u32 rofs_get_or_add_dir_locked(const char *dirname)
{
	u32 i, free_slot = EVL_ROFS_MAX_DIRS;

	for (i = 0; i < EVL_ROFS_MAX_DIRS; i++) {
		if (rofs_dirs[i].live && !strcmp(rofs_dirs[i].name, dirname)) {
			rofs_dirs[i].refcnt++;
			return i + 1;
		}
		if (!rofs_dirs[i].live && free_slot == EVL_ROFS_MAX_DIRS)
			free_slot = i;
	}

	if (free_slot == EVL_ROFS_MAX_DIRS)
		return 0;

	rofs_dirs[free_slot].gen++;
	if (!rofs_dirs[free_slot].gen)
		rofs_dirs[free_slot].gen = 1;
	strscpy(rofs_dirs[free_slot].name, dirname,
		sizeof(rofs_dirs[free_slot].name));
	rofs_dirs[free_slot].refcnt = 1;
	rofs_dirs[free_slot].live = true;

	return free_slot + 1;
}

static void rofs_put_dir_locked(u32 dir_idx)
{
	struct evl_rofs_dir *d;

	if (!dir_idx || dir_idx > EVL_ROFS_MAX_DIRS)
		return;

	d = &rofs_dirs[dir_idx - 1];
	if (d->live && d->refcnt > 0) {
		d->refcnt--;
		if (d->refcnt == 0) {
			d->live = false;
			d->name[0] = '\0';
		}
	}
}

u32 evl_rofs_publish_node(const char *relpath, enum evl_lkl_node_kind kind,
			  struct evl_factory *fac, u32 export_id, u32 gen)
{
	char dirbuf[EVL_ELEMENT_NAME_MAX];
	const char *slash, *leaf;
	unsigned long flags;
	u32 dir_idx = 0;
	u32 i;

	if (!relpath || !relpath[0])
		return 0;

	slash = strchr(relpath, '/');
	if (slash) {
		size_t dlen = (size_t)(slash - relpath);

		if (dlen == 0 || dlen >= sizeof(dirbuf) || strchr(slash + 1, '/'))
			return 0;
		memcpy(dirbuf, relpath, dlen);
		dirbuf[dlen] = '\0';
		leaf = slash + 1;
	} else {
		dirbuf[0] = '\0';
		leaf = relpath;
	}

	if (!leaf[0] || strlen(leaf) >= EVL_ELEMENT_NAME_MAX)
		return 0;

	spin_lock_irqsave(&rofs_lock, flags);
	if (dirbuf[0]) {
		dir_idx = rofs_get_or_add_dir_locked(dirbuf);
		if (!dir_idx) {
			spin_unlock_irqrestore(&rofs_lock, flags);
			return 0;
		}
	}

	for (i = 0; i < EVL_ROFS_MAX_NODES; i++) {
		if (!rofs_nodes[i].live) {
			rofs_nodes[i].gen++;
			if (!rofs_nodes[i].gen)
				rofs_nodes[i].gen = 1;
			rofs_nodes[i].dir_idx = dir_idx;
			strscpy(rofs_nodes[i].name, leaf,
				sizeof(rofs_nodes[i].name));
			rofs_nodes[i].kind = kind;
			rofs_nodes[i].fac = fac;
			rofs_nodes[i].export_id = export_id;
			rofs_nodes[i].export_gen = gen;
			rofs_nodes[i].live = true;
			spin_unlock_irqrestore(&rofs_lock, flags);
			return i + 1;
		}
	}

	if (dir_idx)
		rofs_put_dir_locked(dir_idx);
	spin_unlock_irqrestore(&rofs_lock, flags);
	return 0;
}

void evl_rofs_unpublish_node(u32 rofs_id)
{
	unsigned long flags;

	if (!rofs_id || rofs_id > EVL_ROFS_MAX_NODES)
		return;

	spin_lock_irqsave(&rofs_lock, flags);
	if (rofs_nodes[rofs_id - 1].live) {
		u32 dir_idx = rofs_nodes[rofs_id - 1].dir_idx;

		rofs_nodes[rofs_id - 1].live = false;
		rofs_nodes[rofs_id - 1].fac = NULL;
		rofs_nodes[rofs_id - 1].export_id = 0;
		rofs_nodes[rofs_id - 1].name[0] = '\0';
		if (dir_idx)
			rofs_put_dir_locked(dir_idx);
	}
	spin_unlock_irqrestore(&rofs_lock, flags);
}

bool evl_rofs_node_exists(const char *relpath)
{
	char dirbuf[EVL_ELEMENT_NAME_MAX];
	const char *slash, *leaf;
	unsigned long flags;
	u32 dir_idx = 0, i;
	bool found = false;

	if (!relpath || !relpath[0])
		return false;

	slash = strchr(relpath, '/');
	if (slash) {
		size_t dlen = (size_t)(slash - relpath);

		if (dlen == 0 || dlen >= sizeof(dirbuf) || strchr(slash + 1, '/'))
			return false;
		memcpy(dirbuf, relpath, dlen);
		dirbuf[dlen] = '\0';
		leaf = slash + 1;
	} else {
		dirbuf[0] = '\0';
		leaf = relpath;
	}

	spin_lock_irqsave(&rofs_lock, flags);
	if (dirbuf[0]) {
		for (i = 0; i < EVL_ROFS_MAX_DIRS; i++) {
			if (rofs_dirs[i].live && !strcmp(rofs_dirs[i].name, dirbuf)) {
				dir_idx = i + 1;
				break;
			}
		}
		if (!dir_idx) {
			spin_unlock_irqrestore(&rofs_lock, flags);
			return false;
		}
	}

	for (i = 0; i < EVL_ROFS_MAX_NODES; i++) {
		if (rofs_nodes[i].live && rofs_nodes[i].dir_idx == dir_idx &&
		    !strcmp(rofs_nodes[i].name, leaf)) {
			found = true;
			break;
		}
	}
	spin_unlock_irqrestore(&rofs_lock, flags);

	return found;
}

/* ------------------------------------------------ Host Read-Only Node fops */

static bool rofs_is_allowed_ioctl(struct evl_rofs_file_ctx *ctx,
				  unsigned int cmd)
{
	if (!ctx->fac)
		return false;

	if (ctx->kind == EVL_NODE_CLONE)
		return false;

	if (ctx->kind == EVL_NODE_SINGLE && ctx->fac == &evl_control_factory) {
		switch (cmd) {
		case EVL_CTLIOC_GET_COREINFO:
		case EVL_CTLIOC_GET_CPUSTATE:
			return true;
		default:
			return false;
		}
	}

	if (ctx->kind == EVL_NODE_ELEMENT) {
		if (ctx->fac == &evl_clock_factory)
			return cmd == EVL_CLKIOC_GET_RES ||
			       cmd == EVL_CLKIOC_GET_TIME;
		if (ctx->fac == &evl_thread_factory)
			return cmd == EVL_THRIOC_GET_SCHEDPARAM ||
			       cmd == EVL_THRIOC_GET_STATE;
	}

	return false;
}

static int evl_rofs_open(struct inode *inode, struct file *filp)
{
	struct evl_rofs_inode_info *ii = inode->i_private;
	struct evl_rofs_node snap;
	struct evl_rofs_file_ctx *ctx;
	struct evl_element *e;
	unsigned long flags;
	bool valid = false;

	/* Strictly read-only, even for root with CAP_DAC_OVERRIDE. */
	if ((filp->f_mode & FMODE_WRITE) ||
	    (filp->f_flags & (O_WRONLY | O_RDWR | O_CREAT | O_TRUNC | O_APPEND)))
		return -EROFS;

	if (!ii || ii->is_dir || !ii->id || ii->id > EVL_ROFS_MAX_NODES)
		return -ENODEV;

	spin_lock_irqsave(&rofs_lock, flags);
	if (rofs_nodes[ii->id - 1].live && rofs_nodes[ii->id - 1].gen == ii->gen) {
		snap = rofs_nodes[ii->id - 1];
		valid = true;
	}
	spin_unlock_irqrestore(&rofs_lock, flags);

	if (!valid || !snap.fac)
		return -ESTALE;

	/*
	 * Verify element liveness at open time without holding a long-term
	 * element pin or trusted bindings[] slot while the host fd sits idle.
	 */
	if (snap.kind == EVL_NODE_ELEMENT) {
		e = evl_export_element(snap.export_id, snap.export_gen);
		if (!e)
			return -ESTALE;
		evl_put_element(e);
	}

	ctx = kzalloc(sizeof(*ctx), GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;

	mutex_init(&ctx->poll_lock);
	ctx->kind = snap.kind;
	ctx->fac = snap.fac;
	ctx->export_id = snap.export_id;
	ctx->export_gen = snap.export_gen;

	filp->private_data = ctx;
	stream_open(inode, filp);

	return 0;
}

static int evl_rofs_release(struct inode *inode, struct file *filp)
{
	struct evl_rofs_file_ctx *ctx = filp->private_data;

	if (!ctx)
		return 0;

	if (ctx->poll_pinned) {
		evl_unbind_embedded(&ctx->fbind);
		ctx->poll_pinned = false;
		atomic_dec(&rofs_poll_pins);
	}

	filp->private_data = NULL;
	kfree(ctx);
	return 0;
}

static ssize_t evl_rofs_read(struct file *filp, char __user *u_buf,
			     size_t count, loff_t *ppos)
{
	struct evl_rofs_file_ctx *ctx = filp->private_data;
	struct evl_file_binding tmp_bind;
	struct file tmp_filp;
	struct evl_element *e;
	ssize_t ret;

	if (!ctx || !ctx->fac || !ctx->fac->fops)
		return -ENODEV;
	if (ctx->kind == EVL_NODE_CLONE)
		return -EROFS;
	if (!ctx->fac->fops->read)
		return -EINVAL;

	if (ctx->kind != EVL_NODE_ELEMENT)
		return ctx->fac->fops->read(filp, u_buf, count, ppos);

	e = evl_export_element(ctx->export_id, ctx->export_gen);
	if (!e)
		return -ESTALE;

	ret = evl_bind_embedded(&tmp_bind, e, false);
	if (ret) {
		evl_put_element(e);
		return ret;
	}

	memset(&tmp_filp, 0, sizeof(tmp_filp));
	tmp_filp.f_op = ctx->fac->fops;
	tmp_filp.f_flags = filp->f_flags;
	tmp_filp.f_mode = filp->f_mode;
	tmp_filp.private_data = &tmp_bind;

	ret = ctx->fac->fops->read(&tmp_filp, u_buf, count, ppos);
	evl_unbind_embedded(&tmp_bind);
	return ret;
}

static __poll_t evl_rofs_poll(struct file *filp, poll_table *pt)
{
	struct evl_rofs_file_ctx *ctx = filp->private_data;
	__poll_t mask;

	if (!ctx || !ctx->fac || !ctx->fac->fops || !ctx->fac->fops->poll)
		return EPOLLERR;
	if (ctx->kind != EVL_NODE_ELEMENT)
		return EPOLLERR;

	/*
	 * poll_wait() registers waitqueues that must outlive evl_rofs_poll()
	 * until poll_freewait(). Acquire a bounded pin lazily once per fd.
	 */
	if (!READ_ONCE(ctx->poll_pinned)) {
		struct evl_element *e;
		int ret;

		mutex_lock(&ctx->poll_lock);
		if (!ctx->poll_pinned) {
			if (atomic_inc_return(&rofs_poll_pins) >
			    EVL_ROFS_MAX_POLL_PINS) {
				atomic_dec(&rofs_poll_pins);
				mutex_unlock(&ctx->poll_lock);
				return EPOLLERR;
			}
			e = evl_export_element(ctx->export_id, ctx->export_gen);
			if (!e) {
				atomic_dec(&rofs_poll_pins);
				mutex_unlock(&ctx->poll_lock);
				return EPOLLHUP | EPOLLERR;
			}
			ret = evl_bind_embedded(&ctx->fbind, e, false);
			if (ret) {
				evl_put_element(e);
				atomic_dec(&rofs_poll_pins);
				mutex_unlock(&ctx->poll_lock);
				return EPOLLERR;
			}
			WRITE_ONCE(ctx->poll_pinned, true);
		}
		mutex_unlock(&ctx->poll_lock);
	}

	if (!evl_resolve_binding(&ctx->fbind))
		return EPOLLHUP | EPOLLERR;

	mask = ctx->fac->fops->poll(filp, pt);
	return mask & ~(EPOLLOUT | EPOLLWRNORM | EPOLLWRBAND);
}

static long evl_rofs_ioctl(struct file *filp, unsigned int cmd,
			   unsigned long arg)
{
	struct evl_rofs_file_ctx *ctx = filp->private_data;
	struct evl_file_binding tmp_bind;
	struct file tmp_filp;
	struct evl_element *e;
	long ret;

	if (!ctx || !ctx->fac)
		return -ENODEV;

	/*
	 * Single-fetch read-only SCHEDCTL handler avoids user-memory TOCTOU
	 * double-fetch between whitelist inspection and control execution.
	 */
	if (ctx->kind == EVL_NODE_SINGLE &&
	    ctx->fac == &evl_control_factory &&
	    cmd == EVL_CTLIOC_SCHEDCTL)
		return evl_control_schedctl_ro(arg);

	if (!rofs_is_allowed_ioctl(ctx, cmd))
		return -EROFS;

	if (!ctx->fac->fops || !ctx->fac->fops->unlocked_ioctl)
		return -ENOTTY;

	if (ctx->kind != EVL_NODE_ELEMENT)
		return ctx->fac->fops->unlocked_ioctl(filp, cmd, arg);

	e = evl_export_element(ctx->export_id, ctx->export_gen);
	if (!e)
		return -ESTALE;

	ret = evl_bind_embedded(&tmp_bind, e, false);
	if (ret) {
		evl_put_element(e);
		return ret;
	}

	memset(&tmp_filp, 0, sizeof(tmp_filp));
	tmp_filp.f_op = ctx->fac->fops;
	tmp_filp.f_flags = filp->f_flags;
	tmp_filp.f_mode = filp->f_mode;
	tmp_filp.private_data = &tmp_bind;

	ret = ctx->fac->fops->unlocked_ioctl(&tmp_filp, cmd, arg);
	evl_unbind_embedded(&tmp_bind);
	return ret;
}

static const struct file_operations evl_rofs_node_fops = {
	.open		= evl_rofs_open,
	.release	= evl_rofs_release,
	.read		= evl_rofs_read,
	.poll		= evl_rofs_poll,
	.unlocked_ioctl	= evl_rofs_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl	= compat_ptr_ioctl,
#endif
};

/* ------------------------------------------------ VFS Inode / Dir / Super */

static struct inode *evl_rofs_make_inode(struct super_block *sb, bool is_dir,
					 u32 id, u32 gen)
{
	struct evl_rofs_inode_info *ii;
	struct inode *inode;

	inode = new_inode(sb);
	if (!inode)
		return NULL;

	ii = kmalloc(sizeof(*ii), GFP_KERNEL);
	if (!ii) {
		iput(inode);
		return NULL;
	}

	ii->is_dir = is_dir;
	ii->id = id;
	ii->gen = gen;

	inode->i_private = ii;
	simple_inode_init_ts(inode);

	if (is_dir) {
		inode->i_ino = id ? (EVL_ROFS_DIR_INO_BASE + id) : EVL_ROFS_ROOT_INO;
		inode->i_mode = S_IFDIR | 0555;
		set_nlink(inode, 2);
		inode->i_op = &evl_rofs_dir_iops;
		inode->i_fop = &evl_rofs_dir_fops;
	} else {
		inode->i_ino = EVL_ROFS_NODE_INO_BASE + id;
		inode->i_mode = S_IFCHR | 0444;
		set_nlink(inode, 1);
		inode->i_fop = &evl_rofs_node_fops;
	}

	return inode;
}

static void evl_rofs_evict_inode(struct inode *inode)
{
	clear_inode(inode);
	kfree(inode->i_private);
	inode->i_private = NULL;
}

static int evl_rofs_d_revalidate(struct dentry *dentry, unsigned int flags)
{
	struct inode *inode;
	struct evl_rofs_inode_info *ii;
	unsigned long irqflags;
	int valid = 0;

	if (flags & LOOKUP_RCU)
		return -ECHILD;

	inode = d_inode(dentry);
	if (!inode)
		return 0;

	ii = inode->i_private;
	if (!ii)
		return 0;

	if (ii->is_dir && ii->id == 0)
		return 1;

	spin_lock_irqsave(&rofs_lock, irqflags);
	if (ii->is_dir) {
		if (ii->id <= EVL_ROFS_MAX_DIRS &&
		    rofs_dirs[ii->id - 1].live &&
		    rofs_dirs[ii->id - 1].gen == ii->gen)
			valid = 1;
	} else {
		if (ii->id <= EVL_ROFS_MAX_NODES &&
		    rofs_nodes[ii->id - 1].live &&
		    rofs_nodes[ii->id - 1].gen == ii->gen)
			valid = 1;
	}
	spin_unlock_irqrestore(&rofs_lock, irqflags);

	return valid;
}

static const struct dentry_operations evl_rofs_dops = {
	.d_revalidate	= evl_rofs_d_revalidate,
	.d_delete	= always_delete_dentry,
};

static struct dentry *evl_rofs_lookup(struct inode *dir, struct dentry *dentry,
				      unsigned int flags)
{
	struct evl_rofs_inode_info *pii = dir->i_private;
	struct inode *inode = NULL;
	const char *name = dentry->d_name.name;
	unsigned long irqflags;
	bool found_dir = false, found_node = false;
	u32 id = 0, gen = 0, i;

	if (!pii || !pii->is_dir)
		return ERR_PTR(-ENOTDIR);

	spin_lock_irqsave(&rofs_lock, irqflags);
	if (pii->id == 0) {
		/* Root /dev/evl: search subdirectories first, then top-level singletons. */
		for (i = 0; i < EVL_ROFS_MAX_DIRS; i++) {
			if (rofs_dirs[i].live && !strcmp(rofs_dirs[i].name, name)) {
				found_dir = true;
				id = i + 1;
				gen = rofs_dirs[i].gen;
				break;
			}
		}
		if (!found_dir) {
			for (i = 0; i < EVL_ROFS_MAX_NODES; i++) {
				if (rofs_nodes[i].live &&
				    rofs_nodes[i].dir_idx == 0 &&
				    !strcmp(rofs_nodes[i].name, name)) {
					found_node = true;
					id = i + 1;
					gen = rofs_nodes[i].gen;
					break;
				}
			}
		}
	} else {
		/* Subdirectory /dev/evl/<type>: search matching child nodes. */
		for (i = 0; i < EVL_ROFS_MAX_NODES; i++) {
			if (rofs_nodes[i].live &&
			    rofs_nodes[i].dir_idx == pii->id &&
			    !strcmp(rofs_nodes[i].name, name)) {
				found_node = true;
				id = i + 1;
				gen = rofs_nodes[i].gen;
				break;
			}
		}
	}
	spin_unlock_irqrestore(&rofs_lock, irqflags);

	if (found_dir) {
		inode = evl_rofs_make_inode(dir->i_sb, true, id, gen);
		if (!inode)
			return ERR_PTR(-ENOMEM);
	} else if (found_node) {
		inode = evl_rofs_make_inode(dir->i_sb, false, id, gen);
		if (!inode)
			return ERR_PTR(-ENOMEM);
	}

	return d_splice_alias(inode, dentry);
}

static const struct inode_operations evl_rofs_dir_iops = {
	.lookup		= evl_rofs_lookup,
};

static int evl_rofs_iterate(struct file *file, struct dir_context *ctx)
{
	struct inode *dir = file_inode(file);
	struct evl_rofs_inode_info *pii = dir->i_private;
	unsigned long irqflags;
	loff_t pos = 2;
	u32 i;

	if (!pii || !pii->is_dir)
		return -ENOTDIR;

	if (!dir_emit_dots(file, ctx))
		return 0;

	if (pii->id == 0) {
		for (i = 0; i < EVL_ROFS_MAX_DIRS; i++) {
			char name[EVL_ELEMENT_NAME_MAX];
			bool live;

			spin_lock_irqsave(&rofs_lock, irqflags);
			live = rofs_dirs[i].live;
			if (live)
				strscpy(name, rofs_dirs[i].name, sizeof(name));
			spin_unlock_irqrestore(&rofs_lock, irqflags);

			if (!live)
				continue;
			if (ctx->pos <= pos) {
				if (!dir_emit(ctx, name, strlen(name),
					      EVL_ROFS_DIR_INO_BASE + i + 1,
					      DT_DIR))
					return 0;
				ctx->pos = pos + 1;
			}
			pos++;
		}
	}

	for (i = 0; i < EVL_ROFS_MAX_NODES; i++) {
		char name[EVL_ELEMENT_NAME_MAX];
		bool match;

		spin_lock_irqsave(&rofs_lock, irqflags);
		match = rofs_nodes[i].live && rofs_nodes[i].dir_idx == pii->id;
		if (match)
			strscpy(name, rofs_nodes[i].name, sizeof(name));
		spin_unlock_irqrestore(&rofs_lock, irqflags);

		if (!match)
			continue;
		if (ctx->pos <= pos) {
			if (!dir_emit(ctx, name, strlen(name),
				      EVL_ROFS_NODE_INO_BASE + i + 1,
				      DT_CHR))
				return 0;
			ctx->pos = pos + 1;
		}
		pos++;
	}

	return 0;
}

static const struct file_operations evl_rofs_dir_fops = {
	.llseek		= generic_file_llseek,
	.read		= generic_read_dir,
	.iterate_shared	= evl_rofs_iterate,
};

static const struct super_operations evl_rofs_sops = {
	.statfs		= simple_statfs,
	.drop_inode	= generic_delete_inode,
	.evict_inode	= evl_rofs_evict_inode,
};

static int evl_rofs_fill_super(struct super_block *sb, struct fs_context *fc)
{
	struct inode *root;

	sb->s_flags |= SB_RDONLY | SB_NOEXEC | SB_NOSUID;
	sb->s_magic = EVL_ROFS_MAGIC;
	sb->s_op = &evl_rofs_sops;
	sb->s_d_op = &evl_rofs_dops;
	sb->s_time_gran = 1;

	root = evl_rofs_make_inode(sb, true, 0, 1);
	if (!root)
		return -ENOMEM;

	sb->s_root = d_make_root(root);
	if (!sb->s_root)
		return -ENOMEM;

	return 0;
}

static int evl_rofs_get_tree(struct fs_context *fc)
{
	fc->sb_flags |= SB_RDONLY | SB_NOEXEC | SB_NOSUID;
	return get_tree_single(fc, evl_rofs_fill_super);
}

static const struct fs_context_operations evl_rofs_fc_ops = {
	.get_tree	= evl_rofs_get_tree,
};

static int evl_rofs_init_fs_context(struct fs_context *fc)
{
	fc->ops = &evl_rofs_fc_ops;
	fc->sb_flags |= SB_RDONLY | SB_NOEXEC | SB_NOSUID;
	return 0;
}

static struct file_system_type evl_rofs_fs_type = {
	.name			= "evl_rofs",
	.init_fs_context	= evl_rofs_init_fs_context,
	.kill_sb		= kill_litter_super,
};

/* ------------------------------------------------ devtmpfs S_AUTOMOUNT */

static struct vfsmount *evl_rofs_d_automount(struct path *path)
{
	struct vfsmount *mnt;

	mnt = vfs_kern_mount(&evl_rofs_fs_type,
			     SB_RDONLY | SB_NOEXEC | SB_NOSUID,
			     "evl_rofs", NULL);
	if (IS_ERR(mnt))
		return mnt;

	mnt->mnt_flags |= MNT_READONLY | MNT_NOEXEC | MNT_NOSUID;
	mntget(mnt); /* finish_automount() requires refcount >= 2 */
	return mnt;
}

/* Keep the /dev/evl mountpoint dentry cached (no always_delete_dentry). */
static const struct dentry_operations evl_rofs_automount_dops = {
	.d_automount	= evl_rofs_d_automount,
};

static int evl_rofs_install_devtmpfs_mountpoint(void)
{
	struct file_system_type *dev_fs;
	struct vfsmount *dev_mnt;
	struct dentry *root, *dentry;
	int ret = 0;

	dev_fs = get_fs_type("devtmpfs");
	if (!dev_fs)
		return 0; /* devtmpfs disabled; user can still mount evl_rofs manually. */

	dev_mnt = vfs_kern_mount(dev_fs, 0, "devtmpfs", NULL);
	put_filesystem(dev_fs);
	if (IS_ERR(dev_mnt))
		return PTR_ERR(dev_mnt);

	root = dev_mnt->mnt_root;
	inode_lock(d_inode(root));

	dentry = lookup_one_len("evl", root, 3);
	if (IS_ERR(dentry)) {
		ret = PTR_ERR(dentry);
		goto out_unlock;
	}

	if (d_really_is_negative(dentry)) {
		ret = vfs_mkdir(&nop_mnt_idmap, d_inode(root), dentry, 0555);
		if (ret) {
			dput(dentry);
			goto out_unlock;
		}
	}

	if (d_is_dir(dentry)) {
		d_inode(dentry)->i_flags |= S_AUTOMOUNT;
		spin_lock(&dentry->d_lock);
		dentry->d_op = &evl_rofs_automount_dops;
		dentry->d_flags &= ~DCACHE_OP_DELETE;
		dentry->d_flags |= DCACHE_NEED_AUTOMOUNT;
		spin_unlock(&dentry->d_lock);
		rofs_devtmpfs_evl_dentry = dget(dentry);
		rofs_devtmpfs_mnt = dev_mnt;
	}
	dput(dentry);

out_unlock:
	inode_unlock(d_inode(root));
	if (!rofs_devtmpfs_mnt)
		kern_unmount(dev_mnt);

	return ret;
}

int evl_rofs_init(void)
{
	int ret;

	ret = register_filesystem(&evl_rofs_fs_type);
	if (ret)
		return ret;
	rofs_registered = true;

	ret = evl_rofs_install_devtmpfs_mountpoint();
	if (ret)
		printk(EVL_WARNING
		       "evl_rofs devtmpfs automount setup failed (%d); manual mount still available\n",
		       ret);

	return 0;
}

void evl_rofs_cleanup(void)
{
	if (rofs_devtmpfs_evl_dentry) {
		struct dentry *d = rofs_devtmpfs_evl_dentry;

		if (d_really_is_positive(d))
			d_inode(d)->i_flags &= ~S_AUTOMOUNT;
		spin_lock(&d->d_lock);
		d->d_flags &= ~DCACHE_NEED_AUTOMOUNT;
		d->d_op = &simple_dentry_operations;
		d->d_flags |= DCACHE_OP_DELETE;
		spin_unlock(&d->d_lock);
		dput(d);
		rofs_devtmpfs_evl_dentry = NULL;
	}
	if (rofs_devtmpfs_mnt) {
		kern_unmount(rofs_devtmpfs_mnt);
		rofs_devtmpfs_mnt = NULL;
	}
	if (rofs_registered) {
		unregister_filesystem(&evl_rofs_fs_type);
		rofs_registered = false;
	}
}
