// SPDX-License-Identifier: GPL-2.0-only

#define pr_fmt(fmt) "DS414j HIF Copy RX: " fmt

#include <linux/capability.h>
#include <linux/debugfs.h>
#include <linux/fs.h>
#include <linux/io.h>
#include <linux/memblock.h>
#include <linux/slab.h>
#include <linux/timekeeping.h>

#include "ds414j-hif-rx.h"

#define DS414J_RX_RING_BASE	0x03e80000
#define DS414J_RX_RING_SIZE	(64 * 16)
#define DS414J_RX_BUFFERS_BASE	0x03e40000
#define DS414J_RX_BUFFERS_SIZE	(64 * 2048)

struct ds414j_hif_rx_snapshot {
	__le64 start_ns;
	__le64 end_ns;
	u8 ring_before[DS414J_RX_RING_SIZE];
	u8 buffers[DS414J_RX_BUFFERS_SIZE];
	u8 ring_after[DS414J_RX_RING_SIZE];
};

static_assert(sizeof(struct ds414j_hif_rx_snapshot) == 133136);

static bool ds414j_hif_rx_available __initdata;

static bool __init ds414j_hif_rx_is_nomap(phys_addr_t start, size_t size)
{
	phys_addr_t addr;

	for (addr = start; addr < start + size; addr += PAGE_SIZE) {
		if (!memblock_is_region_memory(addr, PAGE_SIZE) ||
		    memblock_is_map_memory(addr)) {
			pr_warn("page at %pa is not entirely no-map RAM\n", &addr);
			return false;
		}
	}
	return true;
}

void __init ds414j_hif_rx_validate(void)
{
	/* The fixed spans start on page boundaries. Validate whole pages. */
	ds414j_hif_rx_available =
		ds414j_hif_rx_is_nomap(DS414J_RX_RING_BASE, DS414J_RX_RING_SIZE) &&
		ds414j_hif_rx_is_nomap(DS414J_RX_BUFFERS_BASE, DS414J_RX_BUFFERS_SIZE);
}

static int ds414j_hif_rx_open(struct inode *inode, struct file *file)
{
	struct ds414j_hif_rx_snapshot *snapshot;
	void __iomem *ring, *buffers;

	if (!(file->f_mode & FMODE_READ) || (file->f_mode & FMODE_WRITE) ||
	    !capable(CAP_SYS_RAWIO))
		return -EACCES;

	snapshot = kvmalloc_obj(*snapshot, GFP_KERNEL_ACCOUNT);
	if (!snapshot)
		return -ENOMEM;

	ring = ioremap(DS414J_RX_RING_BASE, DS414J_RX_RING_SIZE);
	if (!ring)
		goto free_snapshot;
	buffers = ioremap(DS414J_RX_BUFFERS_BASE, DS414J_RX_BUFFERS_SIZE);
	if (!buffers)
		goto unmap_ring;

	snapshot->start_ns = cpu_to_le64(ktime_get_ns());
	/* Read the start timestamp before sampling DDR. */
	rmb();
	memcpy_fromio(snapshot->ring_before, ring, DS414J_RX_RING_SIZE);
	/* Finish the first ring sample before reading a different mapping. */
	rmb();
	memcpy_fromio(snapshot->buffers, buffers, DS414J_RX_BUFFERS_SIZE);
	/* Finish reading the buffers before returning to the ring mapping. */
	rmb();
	memcpy_fromio(snapshot->ring_after, ring, DS414J_RX_RING_SIZE);
	/* Read the end timestamp after sampling DDR. */
	rmb();
	snapshot->end_ns = cpu_to_le64(ktime_get_ns());
	iounmap(buffers);
	iounmap(ring);
	file->private_data = snapshot;
	return nonseekable_open(inode, file);

unmap_ring:
	iounmap(ring);
free_snapshot:
	kvfree(snapshot);
	return -ENOMEM;
}

static ssize_t ds414j_hif_rx_read(struct file *file, char __user *buf,
				  size_t size, loff_t *pos)
{
	return simple_read_from_buffer(buf, size, pos, file->private_data,
				       sizeof(struct ds414j_hif_rx_snapshot));
}

static int ds414j_hif_rx_release(struct inode *inode, struct file *file)
{
	kvfree(file->private_data);
	return 0;
}

static const struct file_operations ds414j_hif_rx_fops = {
	.open = ds414j_hif_rx_open,
	.read = ds414j_hif_rx_read,
	.release = ds414j_hif_rx_release,
};

static int __init ds414j_hif_rx_init(void)
{
	struct dentry *file;

	if (!ds414j_hif_rx_available)
		return 0;

	file = debugfs_create_file("ds414j_hif_copy_rx", 0400, NULL, NULL,
				   &ds414j_hif_rx_fops);
	return PTR_ERR_OR_ZERO(file);
}
late_initcall(ds414j_hif_rx_init);
