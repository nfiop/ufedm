/*
 * SPDX-License-Identifier: GPL-2.0-only
 * Copyright (c) 2026 Liav A
 */

#ifndef __PROXY_DEVICE_
#define __PROXY_DEVICE_

#include <linux/atomic.h>
#include <linux/cdev.h>
#include <linux/device.h>
#include <linux/file.h>
#include <linux/list.h>
#include <linux/mtd/mtd.h>
#include <linux/mutex.h>
#include <linux/types.h>

/* Imported from libufedm-dev */
#include "linux-proxy-mtd/proxy_ioctl.h"
#include "linux-proxy-mtd/shared_mem.h"
#include "linux-proxy-mtd/shm_slot.h"

#include "upper_mtd.h"

#define PROXY_DEVICE_NAME "ufedm_proxy"
#define MAX_PROXY_DEVICE_MINORS (1U << MINORBITS)

/* When initializing the struct, we don't have any eventfd
 * pointer being registered at all. Each pointer is protected
 * by its spinlock.
 *
 * It **SHOULD** be clear that the process does not have to register
 * any eventfd at all - the process volunteers and it can skip it
 * safely. The consequences are repeated polling for incoming events.
 * Whether it's bad or not, is up to a discussion and performance
 * testing & further evaluation.
 *
 * If the process exits, we still retain an eventfd context.
 * This is completely harmless in terms of system stability.
 * When a new process tries to register a new eventfd, it will just
 * replace the old one, regardless of whether anything actually used
 * it or not.
 *
 * Userspace **SHOULD** absolutely not write to eventfd counter if
 * it uses it for tracking the real amount of incoming events.
 * The kernel is not responsible for fixing the value, and will only
 * increment the counter per the incoming events' count.
 * In other words, an eventfd file is used ideally in poll/epoll and
 * the read syscall as well.
 */

struct protected_eventfd_ctx {
	spinlock_t lock;
	struct eventfd_ctx *efd;
};

enum proxy_io_slot_state {
	PROXY_IO_SLOT_STATE_UNALLOCATED = 0,
	PROXY_IO_SLOT_STATE_ALLOCATED,
	PROXY_IO_SLOT_STATE_PENDING_USER,
};

struct proxy_requests_queue;

/* This struct is our "source of truth" for everything related
 * to I/O requests.
 *
 * Each allocated slot represents an on-going I/O transaction (could be
 * multiple NAND pages) on the shared memory interface.
 * For that reason, we keep the flags, counters and any metadata
 * here as well, because the shared memory interface can get corrupted
 * or modified horribly wrong by userspace.
 *
 * In other words, we keep a way to sanitize input upon NACK/ACK for a
 * request. We **DO NOT** keep any data here - we trust userspace to do
 * its best in that regard, and pass it on to the backing MTD device
 * as-is.
 * A `struct shm_slot_hdr` is a duplicate of what is initially created
 * during the initialization of a new packet on an allocated slot.
 */
struct proxy_io_slot {
	/* This field is an optimization technique for the watchdog thread.
	 * It is supposed to be used by that thread to easily construct a
	 * a proxy_nack struct, as part of O(1) path instead of O(n) search
	 * path for the slot index in the actual array.
	 * We set this index once when creating the array, and never write to
	 * it again - it's supposed to be used in the watchdog kthread for
	 * reading purposes only.
	 */
	size_t slot_idx;
	struct proxy_requests_queue *parentq;

	enum proxy_io_slot_state state;
	struct completion done;
	int status;

	ktime_t started_time;

	/* "our source of truth" metadata structure - a duplicate of what
	 * is also copied into the shared memory interface.
	 */
	struct shm_slot_hdr header;

	/* This field is similar to the header - it's a shadow buffer that
	 * is allocated during a READ operation for the sake of RAW reading
	 * and sending that buffer directly to the actual shared memory
	 * buffer.
	 */
	size_t shadow_data_and_oob_buf_size;
	u8 *shadow_data_and_oob_buf;

	/* When we set up this I/O request, we add it to the allocated list
	 * so a watchdog kthread can NACK this if a timeout triggers while
	 * it's pending.
	 */
	struct list_head allocated_node;

	/* This will be used by the kernel to signal incoming packet */
	struct protected_eventfd_ctx efd;
};

struct ufedm_proxy_device;
struct proxy_requests_queue {
	unsigned long *allocated_bitmap;
	/* Each index in this array represents a slot on thw shared memory
	 * interface for a given packet.
	 */
	struct proxy_io_slot *req_pkt_slots;
	struct list_head allocated_requests;

	struct ufedm_proxy_device *parent_dev;
	struct proxy_shm_queue_info info;

	size_t slot_timeout_ms;
	size_t watchdog_sleep_duration_ms;

	struct task_struct *watchdog;

	atomic64_t next_seq_id;

	/* This lock is used for:
	 * 1. Setting up a new proxy_io_slot struct up and adding it to the
	 * pending list.
	 * 2. When the watchdog kthread checks for which pending I/O requests
	 *    have timed out. In such case it behaves like a NACK from
	 * userspace.
	 * 3. When userspace NACK/ACKs an I/O request, so the I/O request is
	 * removed from the pending list.
	 *
	 * As for using a mutex - it's almost 100% guaranteed that we're allowed
	 * to sleep. I looked around the MTD subsystem and spinand_mtd_read
	 * function uses a mutex, so we do so too as an MTD device.
	 */
	struct mutex lock;
};

struct ufedm_shm_mapping {
	/* We allocate a shmem file to get a concise address_space mapping,
	 * which would be used when doing mmap() on this device for the
	 * shared memory buffer operation.
	 * This allows us to immediately revoke the mapping upon unloading
	 * of the module.
	 * A user program in such case would SEGFAULT due to a non-backing page
	 * fault.
	 */
	struct mutex lock;
	struct file *filp;
	bool revoked;

	/* This part of the struct is used as metadata for keeping a memory
	 * window for the kernel to submit the workload via the shm interface.
	 * It has nothing to do with userspace, so it's essentially a
	 * book-keeping for something already _initialized_ with the struct file
	 * pointer.
	 */
	struct page **pages;
	unsigned int nr_pages;
	void *kaddr;
};

struct backing_chip {
	struct nand_device *master_nand;
	/* A ref'd MTD can be a partition that spans the whole master MTD
	 * or just the master MTD.
	 */
	struct mtd_info *ref_mtd;
};

static inline void put_backing_chip(struct backing_chip *chip)
{
	/* Virtual devices should not have a backing */
	if (chip->ref_mtd)
		put_mtd_device(chip->ref_mtd);
}

struct ufedm_proxy_device {
	/* This holds the reference count for the memory of this struct. The
	 * cdev below keeps a reference to it, because the kernel still uses
	 * the cdev after our open and release callbacks return.
	 * Never kfree() this struct directly, use put_device() instead.
	 */
	struct device device;

	struct cdev proxy_cdev;
	dev_t devno;
	unsigned long id;

	atomic_t already_open;

	/* This is a pointer to the backing MTD device
	 * and not our own made-up device. This was protected by a mutex
	 * but after some architectural changes, we ensure we have a valid
	 * pointer upon creation of this device so we don't need it anymore.
	 *
	 * A virtual proxy MTD doesn't have a backing, and instead it just
	 * forwards requests to userspace.
	 */
	struct backing_chip backing_dev;
	/* We cache the sizes for I/O operations. This is a small optimization
	 * that might not be necessary.
	 * We also assume no hotplug capabilities whatsoever.
	 * These values DO NOT (and should really not!) change until reloading
	 * of the module again.
	 */
	size_t page_oob_size;
	size_t page_data_size;

	struct proxy_stats stats;

	struct ufedm_shm_mapping shm_mapping;

	/* Used for ioctls and I/O requests - should not change once was
	 * set by the init path.
	 */
	struct proxy_shm_info shm_info;

	/* Used for the PROXY_IOC_GET_MTD_INFO ioctl, as an invariant after
	 * init path is completed.
	 */
	struct proxy_mtd_info mtd_info;

	struct proxy_requests_queue queues[PROXY_MAX_QUEUES_COUNT];

	struct proxy_requests_queue *readq;
	struct proxy_requests_queue *writeq;

	struct upper_mtd upper_mtd_dev;
	bool ready;
};

/* Takes over the caller's reference to the backing MTD, also on failure. */
int proxy_device_add_new_non_virtual_device(u32 *id, struct backing_chip *chip);

int proxy_device_add_new_virtual_device(
    u32 *id, const struct uapi_nand_memory_organization *src_memorg);

int proxy_device_class_init(void);
void proxy_device_class_exit(void);

/* This function tries to find a ufedm_proxy_device and donate
 * a ref if found.
 */
struct ufedm_proxy_device *proxy_device_get(unsigned long minor);
void proxy_device_put(struct ufedm_proxy_device *);

/* To be called from the proxy ctl device */
int proxy_device_try_put_last(unsigned long minor);

#endif
