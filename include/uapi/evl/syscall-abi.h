/*
 * SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note
 *
 * Copyright (C) 2018 Philippe Gerum <rpm@xenomai.org>
 */

#ifndef _EVL_UAPI_SYSCALL_ABI_H
#define _EVL_UAPI_SYSCALL_ABI_H

/*
 * High positive bit tagging file descriptors issued by the trusted
 * LKL VFS instance (distinct from host Linux fds and from negative
 * clock ids / 0 = EVL_CLOCK_REALTIME).
 */
#define EVL_LKL_FD_TAG		(1 << 29)
#define EVL_LKL_FD_MASK		(EVL_LKL_FD_TAG - 1)

#define sys_evl_read		0	/* oob_read() */
#define sys_evl_write		1	/* oob_write() */
#define sys_evl_ioctl		2	/* oob_ioctl() */
#define sys_evl_functl		3	/* oob_funcall() */
#define sys_evl_ifunctl		4	/* inband_funcall() */
#define sys_evl_lkl_open	5	/* lkl_open() */
#define sys_evl_lkl_close	6	/* lkl_close() */
#define sys_evl_lkl_ioctl	7	/* lkl_ioctl() */
#define sys_evl_lkl_read	8	/* lkl_read() */
#define sys_evl_lkl_write	9	/* lkl_write() */
#define sys_evl_lkl_fcntl	10	/* lkl_fcntl() */
#define sys_evl_lkl_dup		11	/* lkl_dup() / lkl_dup2() */
#define sys_evl_lkl_mmap	12	/* lkl_mmap_shm() */

#define NR_EVL_SYSCALLS		13

#endif /* !_EVL_UAPI_SYSCALL_ABI_H */
