/* SPDX-License-Identifier: GPL-2.0 WITH Linux-syscall-note */
#ifndef _UAPI_LINUX_CLOSE_RANGE_H
#define _UAPI_LINUX_CLOSE_RANGE_H

/* Unshare the file descriptor table before closing descriptors. */
#define CLOSE_RANGE_UNSHARE	(1U << 1)
/* Set close-on-exec instead of closing descriptors immediately. */
#define CLOSE_RANGE_CLOEXEC	(1U << 2)

#endif /* _UAPI_LINUX_CLOSE_RANGE_H */
