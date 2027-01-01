/*
 * SPDX-License-Identifier: GPL-2.0-only
 * Copyright (c) 2026 Liav A
 */

#include <linux/delay.h>
#include <linux/kthread.h>

#include <linux/math64.h>
#include <linux/mm.h>
#include <linux/vmalloc.h>

#include "eventfd.h"
#include "proxy_device.h"
#include "proxy_io.h"
#include "proxy_shm.h"

static const char *shm_queue_type_to_queue_name(enum proxy_queue_type type)
{
	BUG_ON(type >= __PROXY_QUEUE_TYPE_MAX);

	if (type == PROXY_QUEUE_TYPE_READ)
		return "read queue";

	return "write queue";
}

void copy_nand_pos_to_to_io_pos_params(
    const struct nand_pos *src, struct nand_io_position_params *pos_params)
{
	pos_params->target = src->target;
	pos_params->lun = src->lun;
	pos_params->plane = src->plane;
	pos_params->eraseblock = src->eraseblock;
	pos_params->page = src->page;
}

int proxy_device_fill_queue_info(
    struct ufedm_proxy_device *dev, struct proxy_shm_queue_info *info)
{
	if (info->idx >= dev->shm_info.queues_count)
		return -EINVAL;

	memcpy(info, &dev->queues[info->idx].info,
	    sizeof(struct proxy_shm_queue_info));
	return 0;
}

static void fill_shm_slot_packet_buffer(struct shared_mem_slot *shm_slot,
    size_t page_data_size, const struct simple_nand_page_io_req *req)
{
	u8 *shm_slot_buf = (u8 *)shm_slot->buf;

	/* If we have a NULL pointer in either databuf or
	 * oobbuf, it means the caller (in the upper MTD layer)
	 * never had such buffers in its initial request in the
	 * first place, so we shouldn't do memset(..., 0, len) or
	 * memset(..., 0xFF, len) here.
	 */

	if (req->databuf != NULL) {
		memcpy(shm_slot_buf, req->databuf, req->datalen);

		/* According to ChatGPT, there's a claim about partial page I/O:
		   1. Raw NAND (/dev/mtdX, using write()):
			  - MTD writes are generally subject to NAND page and
				alignment constraints.
			  - A write smaller than a page may be handled by the
				NAND driver using a partial-page program
				operation.
			  - The unwritten bytes are not necessarily guaranteed
				to have a particular value.

		   2. Writing through MEMWRITE / mtd_write() or NAND-specific
		   APIs:
			  - Behavior depends on the API and driver.
			  - NAND erased bytes normally have the value 0xFF.
			  - A driver may use 0xFF as padding for the unwritten
				portion of a page.

		   Therefore, we could just not care about the contents of
		   the last user of this slot. However, since this is facing the
		   slot is about to used by the user program, it is probably
		   more healthy to just zero that "unused" bytes.
	    */
		if (req->datalen < page_data_size) {
			memset(shm_slot_buf + req->datalen, 0,
			    page_data_size - req->datalen);
		}
	}

	if (req->oobbuf != NULL) {
		memcpy(shm_slot_buf + page_data_size, req->oobbuf, req->ooblen);
	}
}

static void __update_shm_slot_header(struct shm_slot_hdr *header,
    seq_num_t seq_num, u32 len, u32 ooblen,
    const struct nand_io_position_params *pos_params)
{
	header->datalen = len;
	header->ooblen = ooblen;

	/* Generate seq_num in the header at last.
	 * For the internal kernel state it doesn't matter.
	 * However, an unintelligent userspace **MIGHT** wait for
	 * the sequence number to appear as a "flag" to start doing processing
	 * instead of using a proper eventfd registration.
	 * In that case we should defer this to be the last transfer we do.
	 */
	header->seq_num = seq_num;

	if (pos_params) {
		memcpy(&header->pos_params, pos_params,
		    sizeof(struct nand_io_position_params));
	}
}

/*
 * This function is used within a proxy_requests_queue mutex "being locked"
 * scope. We don't verify that the NACK parameters are valid -
 * for this it's expected to call the upper function, which is used
 * within an ioctl handler context and not the watchdog kthread.
 */
static void complete_request_locked(struct proxy_requests_queue *q,
    struct proxy_io_slot *slot, u16 positive_errno)
{
	/* This should be safe under any condition - the actual "free"
	 * of a slot (an actual request on the array) is done in the
	 * upper MTD device and not here.
	 */
	WARN_ON(slot->state != PROXY_IO_SLOT_STATE_PENDING_USER);

	/* The MTD layer only treats negative values as errors. The errno can
	 * come from userspace, so don't let a bogus value through.
	 */
	if (positive_errno > MAX_ERRNO)
		positive_errno = EIO;
	slot->status = -(int)positive_errno;
	slot->state = PROXY_IO_SLOT_STATE_ALLOCATED;
	complete(&slot->done);
}

static struct proxy_requests_queue *verify_answer_base(
    struct ufedm_proxy_device *dev, struct proxy_answer_base *base)
{
	struct proxy_requests_queue *q;
	if (base->queue_idx >= dev->shm_info.queues_count)
		return NULL;

	q = &dev->queues[base->queue_idx];

	if (base->slot_num >= q->info.slots_count)
		return NULL;

	return q;
}

static int reject_bogus_answer(
    struct proxy_requests_queue *q, struct proxy_answer_base *base)
{
	/* Just test the bit and **DO NOT** clear it - this is done in the
	 * proxy_device_put_slot function, when we finally return the slot
	 * back to non-allocated state, so it can be allocated again.
	 */

	if (q->req_pkt_slots[base->slot_num].state !=
		PROXY_IO_SLOT_STATE_PENDING_USER ||
	    !test_bit(base->slot_num, q->allocated_bitmap))
		return -EINVAL;

	if (q->req_pkt_slots[base->slot_num].header.seq_num != base->seq_num) {
		return -EINVAL;
	}

	return 0;
}

int proxy_device_ack_request(
    struct ufedm_proxy_device *dev, struct proxy_ack *ack)
{
	int ret = -EINVAL;
	struct proxy_requests_queue *q = verify_answer_base(dev, &ack->base);
	if (!q)
		return ret;

	mutex_lock(&q->lock);

	ret = reject_bogus_answer(q, &ack->base);
	if (ret < 0)
		goto exit;

	if (ack->retlen > dev->page_data_size) {
		pr_warn_ratelimited("ufedm: returned data len which "
				    "is higher than allowed "
				    "(tried %u, max %zu)\n",
		    ack->retlen, dev->page_data_size);
		ret = -EINVAL;
		goto exit;
	}

	if (ack->oob_retlen > dev->page_oob_size) {
		pr_warn_ratelimited("ufedm: returned ooblen which is "
				    "higher than allowed "
				    "(tried %u, max %zu)\n",
		    ack->oob_retlen, dev->page_oob_size);
		ret = -EINVAL;
		goto exit;
	}

	/* Using ack->base.seq_num is OK, we checked that it's not bogus.
	 * Pass NULL for pos_params - we don't need to update those upon an
	 * ACK ioctl.
	 */
	__update_shm_slot_header(&q->req_pkt_slots[ack->base.slot_num].header,
	    ack->base.seq_num, ack->retlen, ack->oob_retlen, NULL);

	complete_request_locked(q, &q->req_pkt_slots[ack->base.slot_num], 0);
exit:
	mutex_unlock(&q->lock);
	return ret;
}

int proxy_device_nack_request(
    struct ufedm_proxy_device *dev, struct proxy_nack *nack)
{
	int ret = -EINVAL;
	struct proxy_requests_queue *q = verify_answer_base(dev, &nack->base);
	if (!q)
		return ret;

	mutex_lock(&q->lock);

	ret = reject_bogus_answer(q, &nack->base);
	if (ret < 0)
		goto exit;

	/*
	 * We set a default to EIO if userspace did not have anything
	 * meaningful to set. This ensures the I/O loop in the upper
	 * MTD device waiting for completion exits properly.
	 */
	if (nack->positive_errno == 0)
		nack->positive_errno = EIO;

	complete_request_locked(
	    q, &q->req_pkt_slots[nack->base.slot_num], nack->positive_errno);

exit:
	mutex_unlock(&q->lock);
	return ret;
}

static int watchdog_thread(void *arg)
{
	struct proxy_requests_queue *q = arg;

	struct proxy_io_slot *slot;

	BUG_ON(q->watchdog_sleep_duration_ms == 0);
	BUG_ON(q->slot_timeout_ms == 0);

	const char *queue_name = shm_queue_type_to_queue_name(q->info.type);

	pr_info("ufedm: watchdog thread (%s) started\n", queue_name);

	while (!kthread_should_stop()) {

		ktime_t now = ktime_get();
		mutex_lock(&q->lock);

		list_for_each_entry(
		    slot, &q->allocated_requests, allocated_node)
		{
			WARN_ON(slot->state == PROXY_IO_SLOT_STATE_UNALLOCATED);

			if (slot->state != PROXY_IO_SLOT_STATE_PENDING_USER)
				continue;

			if (ktime_compare(ktime_sub(now, slot->started_time),
				ms_to_ktime(q->slot_timeout_ms)) < 0)
				continue;

			pr_info(
			    "ufedm: request %llu (%s, slot %zu) timed out\n",
			    slot->header.seq_num, queue_name, slot->slot_idx);
			complete_request_locked(q, slot, ETIMEDOUT);
		}

		mutex_unlock(&q->lock);
		msleep(q->watchdog_sleep_duration_ms);
	}

	pr_info("ufedm: watchdog thread (%s) stopped\n", queue_name);

	return 0;
}

static void destroy_queue_slots(
    struct proxy_requests_queue *q, size_t max_slot_idx)
{
	for (size_t idx = 0; idx < max_slot_idx; idx++) {
		/* Userspace might have exited without unregistering its
		 * eventfd, so drop our reference to it, if there's any.
		 */
		proxy_eventfd_ctx_unregister(&q->req_pkt_slots[idx].efd);
		kvfree(q->req_pkt_slots[idx].shadow_data_and_oob_buf);
		q->req_pkt_slots[idx].parentq = NULL;
	}
}

static int initalize_queue_slots(
    struct proxy_requests_queue *q, size_t shadow_buf_size)
{
	int ret;
	size_t idx;
	struct proxy_io_slot *slot;

	/* Set slot indices so they can be used by the watchdog kthread
	 * later on.
	 * Also, init any completion struct as well and point slots to their
	 * parent queue.
	 * Lastly, allocate a shadow buffer for READ operations.
	 */

	for (idx = 0; idx < q->info.slots_count; idx++) {
		slot = &q->req_pkt_slots[idx];

		slot->shadow_data_and_oob_buf =
		    kvzalloc(shadow_buf_size, GFP_KERNEL);
		if (!slot->shadow_data_and_oob_buf) {
			ret = -ENOMEM;
			goto error_allocating_shadow_buf;
		}

		slot->shadow_data_and_oob_buf_size = shadow_buf_size;
		INIT_LIST_HEAD(&slot->allocated_node);
		slot->slot_idx = idx;
		init_completion(&slot->done);
		spin_lock_init(&slot->efd.lock);
		slot->parentq = q;
	}

	return 0;

error_allocating_shadow_buf:
	destroy_queue_slots(q, idx);
	return ret;
}

static void __stop_io_watchdog_threads(
    struct ufedm_proxy_device *dev, size_t max_idx)
{
	size_t idx;
	BUG_ON(max_idx > 2);
	for (idx = 0; idx < max_idx; idx++) {
		kthread_stop(dev->queues[idx].watchdog);
	}
}

void stop_io_watchdog_threads(struct ufedm_proxy_device *dev)
{
	__stop_io_watchdog_threads(dev, 2);
}

static int start_io_watchdog_thread(struct proxy_requests_queue *q)
{
	q->watchdog = kthread_run(watchdog_thread, q, "ufedm-proxy-watchdog");
	if (IS_ERR(q->watchdog)) {
		return PTR_ERR(q->watchdog);
	}
	return 0;
}

int start_io_watchdog_threads(struct ufedm_proxy_device *dev)
{
	int ret;
	int idx;

	for (idx = 0; idx < 2; idx++) {
		ret = start_io_watchdog_thread(&dev->queues[idx]);
		if (ret != 0)
			goto stop_threads;
	}

	return 0;

stop_threads:
	__stop_io_watchdog_threads(dev, idx);
	return ret;
}

static int init_proxy_requests_queue(
    struct ufedm_proxy_device *dev, struct proxy_requests_queue *q)
{
	int ret;

	/* ID number 0 is not a valid number, set to 1 instead */
	atomic64_set(&q->next_seq_id, 1);

	/* Put a duration of 20ms for the watchdog sleep and 300ms
	 * slot timeout.
	 * We might need to adjust this if benchmarks show better values.
	 */
	q->watchdog_sleep_duration_ms = 20;
	q->slot_timeout_ms = 300;

	q->parent_dev = dev;

	q->allocated_bitmap = bitmap_zalloc(q->info.slots_count, GFP_KERNEL);
	if (!q->allocated_bitmap) {
		ret = -ENOMEM;
		goto exit;
	}

	q->req_pkt_slots = kvzalloc(
	    q->info.slots_count * sizeof(struct proxy_io_slot), GFP_KERNEL);
	if (!q->req_pkt_slots) {
		ret = -ENOMEM;
		goto error_allocating_array;
	}

	ret =
	    initalize_queue_slots(q, dev->page_data_size + dev->page_oob_size);
	if (ret != 0)
		goto error_initializing_queue_slots;

	/* Do this at last - if we managed to create everything, then
	 * we are ready to serve for this queue.
	 */
	INIT_LIST_HEAD(&q->allocated_requests);
	mutex_init(&q->lock);

	return 0;

error_initializing_queue_slots:
	kvfree(q->req_pkt_slots);

error_allocating_array:
	bitmap_free(q->allocated_bitmap);

exit:
	return ret;
}

static void destroy_proxy_requests_queue(struct proxy_requests_queue *q)
{
	destroy_queue_slots(q, q->info.slots_count);
	kvfree(q->req_pkt_slots);
	bitmap_free(q->allocated_bitmap);
}

int init_io_queues(struct ufedm_proxy_device *dev)
{
	int ret;
	dev->writeq = &dev->queues[0];
	dev->writeq->info.idx = 0;
	dev->writeq->info.type = PROXY_QUEUE_TYPE_WRITE;
	dev->writeq->info.slots_count = PROXY_SLOTS_COUNT_PER_QUEUE;

	// FIXME: This is hardcoded. Find a way to not do this.
	dev->writeq->info.mem_offset = 0;
	dev->writeq->info.mem_len =
	    dev->writeq->info.slots_count * dev->shm_info.slot_size;

	dev->readq = &dev->queues[1];
	dev->readq->info.idx = 1;
	dev->readq->info.type = PROXY_QUEUE_TYPE_READ;
	dev->readq->info.slots_count = PROXY_SLOTS_COUNT_PER_QUEUE;

	// FIXME: This is hardcoded. Find a way to not do this.
	dev->readq->info.mem_offset = dev->writeq->info.mem_len;
	dev->readq->info.mem_len =
	    dev->readq->info.slots_count * dev->shm_info.slot_size;

	ret = init_proxy_requests_queue(dev, dev->writeq);
	if (ret != 0)
		goto exit;

	ret = init_proxy_requests_queue(dev, dev->readq);
	if (ret != 0) {
		goto error_init_proxy_requests_read_queue;
	}

	return 0;

error_init_proxy_requests_read_queue:
	destroy_proxy_requests_queue(dev->writeq);

exit:
	return ret;
}

void destroy_io_queues(struct ufedm_proxy_device *dev)
{
	destroy_proxy_requests_queue(dev->readq);
	destroy_proxy_requests_queue(dev->writeq);
}

int proxy_device_get_slot(struct ufedm_proxy_device *dev,
    enum nand_page_io_req_type type, struct proxy_io_slot **slotp)
{
	BUG_ON(type != NAND_PAGE_READ && type != NAND_PAGE_WRITE);

	int slot_num;
	struct proxy_requests_queue *q;

	if (type == NAND_PAGE_READ)
		q = dev->readq;
	else
		q = dev->writeq;

	mutex_lock(&q->lock);

	slot_num = bitmap_find_free_region(
	    q->allocated_bitmap, q->info.slots_count, 0);
	if (slot_num < 0) {
		mutex_unlock(&q->lock);
		return -ENOSPC;
	}

	q->req_pkt_slots[slot_num].state = PROXY_IO_SLOT_STATE_ALLOCATED;
	list_add(
	    &q->req_pkt_slots[slot_num].allocated_node, &q->allocated_requests);

	mutex_unlock(&q->lock);

	/* This will be used by the actual upper MTD {_write,_read}_oob callback
	 * to wait for completion, etc, either by the user or the watchdog
	 * kthread.
	 */
	*slotp = &q->req_pkt_slots[slot_num];

	return 0;
}

static void __proxy_device_io_slot_publish_new_packet(
    struct proxy_io_slot *slot, size_t iter_datalen, size_t iter_ooblen,
    const struct simple_nand_page_io_req *req)
{
	seq_num_t seq_num;
	struct proxy_requests_queue *q = slot->parentq;
	struct ufedm_proxy_device *dev = q->parent_dev;
	struct shared_mem_slot *shm_slot;

	BUG_ON(iter_ooblen > dev->page_oob_size);
	BUG_ON(iter_datalen > dev->page_data_size);

	mutex_lock(&q->lock);
	seq_num = (u64)atomic64_inc_return(&q->next_seq_id);

	/* We create a duplicate packet header to keep the state of the slot
	 * away from userspace. In other words, we manage the slots, userspace
	 * just does the processing and either ACK/NACK after it examines (and
	 * done processing if it can).
	 */
	__update_shm_slot_header(&q->req_pkt_slots[slot->slot_idx].header,
	    seq_num, iter_datalen, iter_ooblen, &req->pos_params);

	reinit_completion(&q->req_pkt_slots[slot->slot_idx].done);
	q->req_pkt_slots[slot->slot_idx].status = 0;

	slot->state = PROXY_IO_SLOT_STATE_PENDING_USER;
	q->req_pkt_slots[slot->slot_idx].started_time = ktime_get();

	/* This is where we copy the data + OOB + packet header
	 * to the shared memory interface. From this point onwards, it
	 * is visible to userspace that there's a new packet to process.
	 */
	shm_slot = proxy_device_queue_and_slot_to_buf(
	    slot->parentq->parent_dev, q->info.idx, slot->slot_idx);

	fill_shm_slot_packet_buffer(shm_slot, dev->page_data_size, req);
	__update_shm_slot_header(&shm_slot->header, seq_num, iter_datalen,
	    iter_ooblen, &req->pos_params);

	mutex_unlock(&q->lock);

	proxy_eventfd_ctx_notify(&slot->efd);
}

void proxy_device_io_slot_publish_new_packet(struct proxy_io_slot *slot,
    const struct simple_nand_page_io_req *req, const struct nand_io_iter *iter)
{
	/* The idea behind giving datalen & ooblen from the iterator is the
	 * fact that we might post an entire raw page when reading from the
	 * NAND chip, but MTD client was only interested in portion of it.
	 *
	 * Same goes for writing - we might receive only a portion of data
	 * and OOB bytes to write, and we should let blend them into the
	 * the full raw page write after an ACK.
	 */
	__proxy_device_io_slot_publish_new_packet(
	    slot, iter->req.datalen, iter->req.ooblen, req);
}

void proxy_device_put_slot(struct proxy_io_slot *slot)
{
	struct proxy_requests_queue *q = slot->parentq;

	mutex_lock(&q->lock);

	WARN_ON(!test_bit(slot->slot_idx, q->allocated_bitmap));

	list_del(&q->req_pkt_slots[slot->slot_idx].allocated_node);
	q->req_pkt_slots[slot->slot_idx].state =
	    PROXY_IO_SLOT_STATE_UNALLOCATED;
	clear_bit(slot->slot_idx, q->allocated_bitmap);

	mutex_unlock(&q->lock);
}

int proxy_device_upper_write(
    struct ufedm_proxy_device *dev, struct proxy_upper_mtd_write_req *req)
{
	size_t retlen;
	size_t total_retlen = 0;
	int ret = 0;
	int io_len;
	char *kbuf;
	struct mtd_info *upper_mtd;
	size_t offset = req->offset;
	size_t length = req->length;
	size_t size = length;
	const char __user *buf;

	if (!dev->ready) {
		ret = -EAGAIN;
		goto exit;
	}

	upper_mtd = nanddev_to_mtd(&dev->upper_mtd_dev.base);

	if (offset >= upper_mtd->size)
		return -ENOSPC;

	if (offset + length > upper_mtd->size)
		length = upper_mtd->size - offset;

	if (!length) {
		ret = 0;
		goto exit;
	}

	kbuf = mtd_kmalloc_up_to(upper_mtd, &size);
	if (!kbuf) {
		ret = -ENOMEM;
		goto exit;
	}

	buf = u64_to_user_ptr(req->buffer);

	while (length) {
		io_len = min_t(size_t, length, size);

		if (copy_from_user(kbuf, buf, io_len)) {
			ret = -EFAULT;
			goto exit_free_buffer;
		}

		ret = mtd_write(upper_mtd, offset, io_len, &retlen, kbuf);

		/*
		 * Return -ENOSPC only if no data could be written at all.
		 * Otherwise just return the number of bytes that actually
		 * have been written.
		 */
		if ((ret == -ENOSPC) && (total_retlen))
			break;

		if (!ret) {
			offset += retlen;
			total_retlen += retlen;
			length -= retlen;
			buf += retlen;
		} else {
			goto exit_free_buffer;
		}
	}

	ret = total_retlen;
exit_free_buffer:
	kfree(kbuf);
exit:
	return ret;
}

int proxy_device_upper_read(
    struct ufedm_proxy_device *dev, struct proxy_upper_mtd_read_req *req)
{
	size_t retlen;
	size_t total_retlen = 0;
	int ret = 0;
	int io_len;
	char *kbuf;
	struct mtd_info *upper_mtd;
	size_t offset = req->offset;
	size_t length = req->length;
	size_t size = length;
	char __user *buf;

	if (!dev->ready) {
		ret = -EAGAIN;
		goto exit;
	}

	upper_mtd = nanddev_to_mtd(&dev->upper_mtd_dev.base);

	if (offset + length > upper_mtd->size) {
		if (offset < upper_mtd->size)
			length = upper_mtd->size - offset;
		else
			length = 0;
	}

	if (!length) {
		ret = 0;
		goto exit;
	}

	kbuf = mtd_kmalloc_up_to(upper_mtd, &size);
	if (!kbuf) {
		ret = -ENOMEM;
		goto exit;
	}

	buf = u64_to_user_ptr(req->buffer);

	while (length) {
		io_len = min_t(size_t, length, size);

		ret = mtd_read(upper_mtd, offset, io_len, &retlen, kbuf);
		/* Nand returns -EBADMSG on ECC errors, but it returns
		 * the data. For our userspace tools it is important
		 * to dump areas with ECC errors!
		 * For kernel internal usage it also might return -EUCLEAN
		 * to signal the caller that a bitflip has occurred and has
		 * been corrected by the ECC algorithm.
		 * Userspace software which accesses NAND this way
		 * must be aware of the fact that it deals with NAND
		 */
		if (!ret || mtd_is_bitflip_or_eccerr(ret)) {
			offset += retlen;
			if (copy_to_user(buf, kbuf, retlen)) {
				ret = -EFAULT;
				goto exit_free_buffer;
			} else {
				total_retlen += retlen;
			}

			length -= retlen;
			buf += retlen;
			if (retlen == 0)
				length = 0;
		} else {
			goto exit_free_buffer;
		}
	}

	ret = total_retlen;
exit_free_buffer:
	kfree(kbuf);
exit:
	return ret;
}

int proxy_device_erase_backing_mtd(
    struct ufedm_proxy_device *dev, const struct proxy_mtd_erase_req *req)
{
	int ret;
	u32 remainder;
	u64 quotient;
	struct erase_info *erase;
	struct mtd_info *backing;

	/* Virtual devices don't have backing, and virtual devices are
	 * controlled by userspace anyway, so let's not pretend that we need
	 * this kind of ioctl in such configuration anyway.
	 */
	backing = nanddev_to_mtd(dev->backing_dev.master_nand);
	if (!backing)
		return -EINVAL;

	quotient = div_u64_rem(req->offset, backing->erasesize, &remainder);
	if (remainder != 0)
		return -EINVAL;

	quotient = div_u64_rem(req->length, backing->erasesize, &remainder);
	if (remainder != 0)
		return -EINVAL;

	erase = kvzalloc(sizeof(struct erase_info), GFP_KERNEL);
	if (!erase) {
		ret = -ENOMEM;
		goto exit;
	}

	erase->addr = req->offset;
	erase->len = req->length;

	ret = mtd_erase(backing, erase);
	kvfree(erase);
exit:
	return ret;
}
