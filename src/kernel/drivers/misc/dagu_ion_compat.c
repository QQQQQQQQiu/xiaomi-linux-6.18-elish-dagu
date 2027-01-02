// SPDX-License-Identifier: GPL-2.0-only
/*
 * Legacy /dev/ion compatibility for the Android 12 dagu vendor TEE stack.
 *
 * The vendor libQSEEComAPI.so allocates its shared buffers with libion
 * (ION_IOC_ALLOC on /dev/ion, 4.19 msm ABI: fd returned in
 * ion_allocation_data.fd).  Mainline removed ION in favour of dma-buf
 * heaps, so this driver exposes the small subset that the TEE stack needs:
 *
 *   - ION_IOC_ALLOC  : physically contiguous dma_alloc_coherent() buffer,
 *                      exported as a dma-buf fd, mmap-able by userspace
 *   - ION_IOC_HEAP_QUERY : reports the emulated heaps
 *
 * Every buffer is registered with the TZ shared-memory bridge
 * (qcom_tzmem_shm_bridge_create()) so TrustZone can access it by physical
 * address, mirroring downstream qseecom's ION heap shmbridge registration.
 *
 * Heap ids follow the 4.19 msm ion ABI (drivers/staging/android/uapi/msm_ion.h).
 */

#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/fs.h>
#include <linux/miscdevice.h>
#include <linux/platform_device.h>
#include <linux/dma-mapping.h>
#include <linux/dma-buf.h>
#include <linux/iosys-map.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <linux/mm.h>
#include <linux/ioctl.h>
#include <linux/list.h>
#include <linux/mutex.h>
#include <linux/firmware/qcom/qcom_tzmem.h>
#include <linux/scatterlist.h>
#include <linux/string.h>

#include "dagu_ion_compat.h"

#define DAGU_ION_IOC_MAGIC	'I'

/* 4.19 msm ion uapi (drivers/staging/android/uapi/ion.h) */
struct dagu_ion_allocation_data {
	__u64 len;
	__u32 heap_id_mask;
	__u32 flags;
	__u32 fd;
	__u32 unused;
};

#define MAX_HEAP_NAME 32
struct dagu_ion_heap_data {
	char name[MAX_HEAP_NAME];
	__u32 type;
	__u32 heap_id;
	__u32 reserved0;
	__u32 reserved1;
	__u32 reserved2;
};

struct dagu_ion_heap_query {
	__u32 cnt;
	__u32 reserved0;
	__u64 heaps;
	__u32 reserved1;
	__u32 reserved2;
};

#define DAGU_ION_IOC_ALLOC \
	_IOWR(DAGU_ION_IOC_MAGIC, 0, struct dagu_ion_allocation_data)
#define DAGU_ION_IOC_HEAP_QUERY \
	_IOWR(DAGU_ION_IOC_MAGIC, 8, struct dagu_ion_heap_query)

/* msm heap ids (uapi/msm_ion.h) */
#define DAGU_ION_QSECOM_TA_HEAP_ID	19
#define DAGU_ION_SYSTEM_HEAP_ID		25
#define DAGU_ION_USER_CONTIG_HEAP_ID	26
#define DAGU_ION_QSECOM_HEAP_ID		27

struct dagu_ion_buffer {
	struct list_head list;
	struct device *dev;
	struct dma_buf *dmabuf;
	void *vaddr;
	phys_addr_t phys;
	size_t size;
	struct sg_table sg;
	u64 bridge_handle;
};

static LIST_HEAD(dagu_ion_buffers);
static DEFINE_MUTEX(dagu_ion_lock);
static struct device *dagu_ion_dev;

static struct sg_table *dagu_ion_map_dma_buf(struct dma_buf_attachment *attach,
					     enum dma_data_direction dir)
{
	struct dagu_ion_buffer *buf = attach->dmabuf->priv;
	struct scatterlist *sgl = buf->sg.sgl;

	sgl->offset = 0;
	sgl->length = buf->size;
	sg_dma_address(sgl) = buf->phys;
	sg_dma_len(sgl) = buf->size;
	return &buf->sg;
}

static void dagu_ion_unmap_dma_buf(struct dma_buf_attachment *attach,
				   struct sg_table *sgt,
				   enum dma_data_direction dir)
{
}

static void dagu_ion_dmabuf_release(struct dma_buf *dmabuf)
{
	struct dagu_ion_buffer *buf = dmabuf->priv;

	mutex_lock(&dagu_ion_lock);
	list_del(&buf->list);
	mutex_unlock(&dagu_ion_lock);

	if (buf->bridge_handle)
		qcom_tzmem_shm_bridge_delete(buf->bridge_handle);
	sg_free_table(&buf->sg);
	dma_free_coherent(buf->dev, buf->size, buf->vaddr, buf->phys);
	kfree(buf);
}

static int dagu_ion_begin_cpu_access(struct dma_buf *dmabuf,
				     enum dma_data_direction dir)
{
	return 0;
}

static int dagu_ion_end_cpu_access(struct dma_buf *dmabuf,
				   enum dma_data_direction dir)
{
	return 0;
}

static int dagu_ion_mmap(struct dma_buf *dmabuf, struct vm_area_struct *vma)
{
	struct dagu_ion_buffer *buf = dmabuf->priv;
	unsigned long len = vma->vm_end - vma->vm_start;

	if (!buf->phys)
		return -ENODEV;
	if (len > buf->size)
		return -EINVAL;

	vm_flags_set(vma, VM_DONTEXPAND | VM_DONTDUMP);
	vma->vm_page_prot = pgprot_writecombine(vma->vm_page_prot);
	return remap_pfn_range(vma, vma->vm_start, buf->phys >> PAGE_SHIFT,
			       len, vma->vm_page_prot);
}

static int dagu_ion_vmap(struct dma_buf *dmabuf, struct iosys_map *map)
{
	struct dagu_ion_buffer *buf = dmabuf->priv;

	iosys_map_set_vaddr(map, buf->vaddr);
	return 0;
}

static void dagu_ion_vunmap(struct dma_buf *dmabuf, struct iosys_map *map)
{
	iosys_map_clear(map);
}

static const struct dma_buf_ops dagu_ion_dmabuf_ops = {
	.map_dma_buf = dagu_ion_map_dma_buf,
	.unmap_dma_buf = dagu_ion_unmap_dma_buf,
	.release = dagu_ion_dmabuf_release,
	.begin_cpu_access = dagu_ion_begin_cpu_access,
	.end_cpu_access = dagu_ion_end_cpu_access,
	.mmap = dagu_ion_mmap,
	.vmap = dagu_ion_vmap,
	.vunmap = dagu_ion_vunmap,
};

static int dagu_ion_alloc(size_t len, u32 heap_mask, u32 flags, int *out_fd)
{
	struct dagu_ion_buffer *buf;
	DEFINE_DMA_BUF_EXPORT_INFO(exp_info);
	size_t size;
	int ret, fd;
	u32 heap;

	if (!len || len > SZ_64M)
		return -EINVAL;
	heap = heap_mask & (BIT(DAGU_ION_QSECOM_HEAP_ID) |
			    BIT(DAGU_ION_QSECOM_TA_HEAP_ID) |
			    BIT(DAGU_ION_USER_CONTIG_HEAP_ID) |
			    BIT(DAGU_ION_SYSTEM_HEAP_ID));
	if (!heap)
		return -EINVAL;

	if (!dagu_ion_dev)
		return -ENODEV;

	size = PAGE_ALIGN(len);
	buf = kzalloc(sizeof(*buf), GFP_KERNEL);
	if (!buf)
		return -ENOMEM;

	buf->dev = dagu_ion_dev;
	buf->size = size;
	buf->vaddr = dma_alloc_coherent(buf->dev, size, &buf->phys,
					GFP_KERNEL | __GFP_ZERO);
	if (!buf->vaddr) {
		ret = -ENOMEM;
		goto err_free;
	}

	ret = sg_alloc_table(&buf->sg, 1, GFP_KERNEL);
	if (ret)
		goto err_dma;
	sg_dma_address(buf->sg.sgl) = buf->phys;
	sg_dma_len(buf->sg.sgl) = size;

	ret = qcom_tzmem_shm_bridge_create(buf->phys, size,
					   &buf->bridge_handle);
	if (ret) {
		pr_err("dagu-ion: shmbridge create failed (%d) for %zu bytes\n",
		       ret, size);
		goto err_sg;
	}

	exp_info.ops = &dagu_ion_dmabuf_ops;
	exp_info.size = size;
	exp_info.flags = O_RDWR | O_CLOEXEC;
	exp_info.priv = buf;
	buf->dmabuf = dma_buf_export(&exp_info);
	if (IS_ERR(buf->dmabuf)) {
		ret = PTR_ERR(buf->dmabuf);
		goto err_bridge;
	}

	fd = dma_buf_fd(buf->dmabuf, O_CLOEXEC);
	if (fd < 0) {
		/* dma_buf_fd() does not consume the reference on failure */
		dma_buf_put(buf->dmabuf);
		ret = fd;
		goto err_bridge;
	}

	mutex_lock(&dagu_ion_lock);
	list_add(&buf->list, &dagu_ion_buffers);
	mutex_unlock(&dagu_ion_lock);

	*out_fd = fd;
	pr_debug("dagu-ion: alloc len=%zu heap=0x%x flags=0x%x phys=%pa fd=%d\n",
		 len, heap_mask, flags, &buf->phys, fd);
	return 0;

err_bridge:
	if (buf->bridge_handle)
		qcom_tzmem_shm_bridge_delete(buf->bridge_handle);
err_sg:
	sg_free_table(&buf->sg);
err_dma:
	dma_free_coherent(buf->dev, buf->size, buf->vaddr, buf->phys);
err_free:
	kfree(buf);
	return ret;
}

int dagu_ion_get_info(struct dma_buf *dmabuf, struct dagu_ion_info *info)
{
	struct dagu_ion_buffer *buf;
	int ret = -ENOENT;

	mutex_lock(&dagu_ion_lock);
	list_for_each_entry(buf, &dagu_ion_buffers, list) {
		if (buf->dmabuf == dmabuf) {
			info->phys = buf->phys;
			info->vaddr = buf->vaddr;
			info->size = buf->size;
			ret = 0;
			break;
		}
	}
	mutex_unlock(&dagu_ion_lock);
	return ret;
}

static long dagu_ion_ioctl(struct file *filp, unsigned int cmd,
			   unsigned long arg)
{
	struct dagu_ion_allocation_data data;
	struct dagu_ion_heap_query query;
	int ret;

	switch (cmd) {
	case DAGU_ION_IOC_ALLOC:
		if (copy_from_user(&data, (void __user *)arg, sizeof(data)))
			return -EFAULT;
		{
			int fd;

			ret = dagu_ion_alloc(data.len, data.heap_id_mask,
					     data.flags, &fd);
			if (ret < 0)
				return ret;
			data.fd = fd;
		}
		if (copy_to_user((void __user *)arg, &data, sizeof(data)))
			return -EFAULT;
		return 0;
	case DAGU_ION_IOC_HEAP_QUERY:
		if (copy_from_user(&query, (void __user *)arg, sizeof(query)))
			return -EFAULT;
		/* No dma-buf heaps exposed through the legacy interface. */
		query.cnt = 0;
		if (copy_to_user((void __user *)arg, &query, sizeof(query)))
			return -EFAULT;
		return 0;
	default:
		pr_debug("dagu-ion: unsupported ioctl 0x%x\n", cmd);
		return -ENOTTY;
	}
}

static int dagu_ion_open(struct inode *inode, struct file *filp)
{
	return 0;
}

static int dagu_ion_release(struct inode *inode, struct file *filp)
{
	return 0;
}

static const struct file_operations dagu_ion_fops = {
	.owner = THIS_MODULE,
	.open = dagu_ion_open,
	.release = dagu_ion_release,
	.unlocked_ioctl = dagu_ion_ioctl,
#ifdef CONFIG_COMPAT
	.compat_ioctl = dagu_ion_ioctl,
#endif
};

static struct miscdevice dagu_ion_misc = {
	.minor = MISC_DYNAMIC_MINOR,
	.name = "ion",
	.fops = &dagu_ion_fops,
	.mode = 0666,
};

static int dagu_ion_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	int ret;

	dev->dma_mask = &dev->coherent_dma_mask;
	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(64));
	if (ret) {
		dev_err(dev, "dma_set_mask_and_coherent failed: %d\n", ret);
		return ret;
	}
	dagu_ion_dev = dev;
	ret = misc_register(&dagu_ion_misc);
	if (ret) {
		dev_err(dev, "misc_register(/dev/ion) failed: %d\n", ret);
		dagu_ion_dev = NULL;
		return ret;
	}
	dev_info(dev, "dagu legacy /dev/ion compatibility ready\n");
	return 0;
}

static void dagu_ion_remove(struct platform_device *pdev)
{
	misc_deregister(&dagu_ion_misc);
	dagu_ion_dev = NULL;
}

static struct platform_driver dagu_ion_driver = {
	.probe = dagu_ion_probe,
	.remove = dagu_ion_remove,
	.driver = {
		.name = "dagu-ion-compat",
	},
};

static int __init dagu_ion_init(void)
{
	int ret;

	ret = platform_driver_register(&dagu_ion_driver);
	if (ret)
		return ret;
	platform_device_register_simple("dagu-ion-compat", -1, NULL, 0);
	return 0;
}

static void __exit dagu_ion_exit(void)
{
	platform_driver_unregister(&dagu_ion_driver);
}

module_init(dagu_ion_init);
module_exit(dagu_ion_exit);

MODULE_DESCRIPTION("dagu legacy /dev/ion shim for Android vendor TEE");
MODULE_LICENSE("GPL");
