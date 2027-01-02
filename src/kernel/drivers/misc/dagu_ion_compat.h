/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Shared helpers between the dagu legacy /dev/ion shim and the
 * /dev/qseecom compatibility driver.
 */
#ifndef _DAGU_ION_COMPAT_H
#define _DAGU_ION_COMPAT_H

#include <linux/dma-buf.h>
#include <linux/types.h>

struct dagu_ion_info {
	phys_addr_t phys;
	void *vaddr;
	size_t size;
};

/**
 * dagu_ion_get_info() - describe a buffer allocated by the ion shim.
 * @dmabuf: buffer obtained from dma_buf_get().
 * @info:   filled with physical base, kernel virtual base and size.
 *
 * Returns 0 on success or -ENOENT if the buffer was not exported by the
 * dagu ion shim.
 */
int dagu_ion_get_info(struct dma_buf *dmabuf, struct dagu_ion_info *info);

#endif /* _DAGU_ION_COMPAT_H */
