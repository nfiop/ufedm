/*
 * SPDX-License-Identifier: GPL-2.0-only
 * Copyright (c) 2026 Liav A
 */

#include <asm-generic/errno.h>
#include <linux/err.h>
#include <linux/kernel.h>
#include <linux/mm.h>
#include <linux/module.h>
#include <linux/mtd/nand.h>
#include <linux/vmalloc.h>

#include "ctl_aux.h"
#include "proxy_device.h"
#include "proxy_io.h"
#include "proxy_shm.h"
#include "upper_mtd.h"

static void upper_mtd_put_device(struct mtd_info *mtd)
{
	struct ufedm_proxy_device *dev = mtd->priv;
	refcount_dec(&dev->upper_mtd_dev.refs);
}

static int upper_mtd_get_device(struct mtd_info *mtd)
{
	int ret = 0;
	struct ufedm_proxy_device *dev = mtd->priv;
	mutex_lock(&dev->upper_mtd_dev.lock);

	if (dev->upper_mtd_dev.dying)
		ret = -ENODEV;
	else
		refcount_inc(&dev->upper_mtd_dev.refs);

	mutex_unlock(&dev->upper_mtd_dev.lock);
	return ret;
}

static int ensure_safe_environment(struct mtd_info *mtd,
    struct mtd_oob_ops *ops, struct ufedm_proxy_device **proxy_dev_ptr,
    struct upper_mtd **dev_ptr)
{
	WARN_ON_ONCE(mtd->priv == NULL);
	if (mtd->priv == NULL)
		return -EIO;

	/* RAW mode is dangerous and eliminates
	 * any safe guard of this module. Don't allow it, the
	 * user can just use the backing MTD device in RAW mode.
	 * This should prevent a disaster waiting from happening due
	 * malfunctioning filesystem or userspace program.
	 *
	 * And yes, I know this can be a read function we validate, but
	 * goddammit if someone wants to use this in RAW mode, this is still
	 * invalid.
	 *
	 * PLACE_OOB mode is dangerous as well. It is less dangerous than
	 * RAW mode, because the user still relies on our driver to put
	 * ECC & other important metadata on the NAND flash chip, but it
	 * can do quite a bit of damage if used improperly.
	 *
	 * Besides that, ChatGPT says that PLACE_OOB mode is used by
	 * bootloaders and raw flash writers to sometimes write a specific
	 * bad block markers or put boot metadata at specific OOB offsets.
	 * However, the entire point of this module is to give userspace
	 * the possibility of intervention with ECC & layout to essentially
	 * implement a raw flash writer/reader, based on a known & managed
	 * policy and not allowing random userspace programs to do whatever
	 * they want in that regard.
	 *
	 * If the user needs to do this anyway, they can probably just open
	 * the _original_ backing MTD device and invoke their program on it.
	 *
	 * It should be noted that some userspace program that does read(2) or
	 * write(2) might invoke a request with MTD_OPS_PLACE_OOB but with oob
	 * buffer equals to NULL - in such case we do allow such request to
	 * be processed.
	 */
	if (ops->ooblen != 0 && ops->oobbuf == NULL) {
		pr_warn_ratelimited(
		    "%s: ops->ooblen != 0 but ops->oobbuf == NULL, "
		    "Abort.\n",
		    mtd->name);
		return -EINVAL;
	}

	if (ops->ooblen != 0 && ops->mode != MTD_OPS_AUTO_OOB) {
		pr_warn_ratelimited("%s: Only MTD_OPS_AUTO_OOB mode access is "
				    "allowed by this device.\n",
		    mtd->name);
		return -EOPNOTSUPP;
	}

	*proxy_dev_ptr = mtd->priv;
	if (!*proxy_dev_ptr)
		return -EAGAIN;

	*dev_ptr = &(*proxy_dev_ptr)->upper_mtd_dev;
	return 0;
}

static int upper_read_oob(
    struct mtd_info *mtd, loff_t to, struct mtd_oob_ops *ops)
{
	int ret;
	struct upper_mtd *dev;
	struct proxy_io_slot *slot;
	struct shared_mem_slot *shm_slot;
	struct ufedm_proxy_device *proxy_dev;
	struct nand_io_iter iter;
	struct nand_device *nand;
	struct mtd_info *backing;
	struct mtd_oob_ops raw_ops;

	ret = ensure_safe_environment(mtd, ops, &proxy_dev, &dev);
	if (ret < 0)
		return ret;

	BUG_ON(proxy_dev->page_data_size == 0);
	BUG_ON(proxy_dev->page_oob_size == 0);

	/* For virtual proxy MTDs, backing can be NULL, but the
	 * nand pointer can't be, because we need it for the iterator,
	 * so it might be a fake backing device.
	 */
	nand = &proxy_dev->upper_mtd_dev.base;
	BUG_ON(nand == NULL);
	backing = dev->backing;

	ret = proxy_device_get_slot(proxy_dev, NAND_PAGE_READ, &slot);
	if (ret < 0)
		return ret;

	shm_slot = proxy_device_queue_and_slot_to_buf(
	    proxy_dev, slot->parentq->info.idx, slot->slot_idx);

	/* Reading is **SIGNIFICANTLY HARDER** than writing. We should read
	 * a whole raw page - the data and OOB together, and immediately memcpy
	 * it to the shared memory interface, and wait for userspace to apply
	 * the changes based on that.
	 *
	 * And only then we can copy it back to the original request buffer.
	 *
	 * It happens to be harder and more I/O intensive, because when the
	 * user wants to write, what is given is what we must respect to write,
	 * but when reading, userspace might need to check info in the OOB
	 * section (especially for metadata or ECC) before it can apply
	 * correction on the **WHOLE** data buffer and only then we can send the
	 * requested chunk back.
	 *
	 * In some way it's expected to be this way, as NAND chips don't really
	 * allow partially reading pages in terms of byte granularity.
	 * So for, sadly, it seems like there's no real way around this
	 * behavior...
	 */

	struct simple_nand_page_io_req simple_req = {
	    .datalen = proxy_dev->page_data_size,
	    .ooblen = proxy_dev->page_oob_size,
	    .databuf = slot->shadow_data_and_oob_buf,
	    .oobbuf = ((u8 *)slot->shadow_data_and_oob_buf) +
		      proxy_dev->page_data_size,
	};

	BUG_ON(slot->shadow_data_and_oob_buf_size !=
	       (proxy_dev->page_data_size + proxy_dev->page_oob_size));

	nanddev_io_for_each_page(nand, NAND_PAGE_READ, to, ops, &iter)
	{
		BUG_ON(iter.req.datalen > proxy_dev->page_data_size);
		BUG_ON(iter.req.ooblen > proxy_dev->page_oob_size);

		/* The iterator advances the position for each page, while `to`
		 * always points to the start of the whole request.
		 */
		loff_t page_offs = nanddev_pos_to_offs(nand, &iter.req.pos);

		// Start with a "cleaned-up" NAND shadow page buffer.
		memset(slot->shadow_data_and_oob_buf, 0xFF,
		    proxy_dev->page_data_size + proxy_dev->page_oob_size);

		if (backing) {
			raw_ops.mode = MTD_OPS_RAW;
			raw_ops.len = proxy_dev->page_data_size;
			raw_ops.ooblen = proxy_dev->page_oob_size;
			raw_ops.ooboffs = 0;
			raw_ops.datbuf = simple_req.databuf;
			raw_ops.oobbuf = simple_req.oobbuf;

			/* We can also fail right here as well.
			 * Common reasons are I/O issues in hardware, etc.
			 */
			ret = backing->_read_oob(backing, page_offs, &raw_ops);
			if (ret < 0)
				goto exit;
		}

		// FIXME: Can we integrate copy_nand_pos_to_to_io_pos_params
		// with proxy_device_io_slot_pub_new_packet tightly together?
		copy_nand_pos_to_to_io_pos_params(
		    &iter.req.pos, &simple_req.pos_params);
		proxy_device_io_slot_publish_new_packet(
		    slot, &simple_req, &iter);

		wait_for_completion(&slot->done);

		/* We might have a failure - exit now if that's the case
		 * This might be NACK from userspace, or a timeout!
		 * If that's the case we fail right here and don't proceed.
		 * There might be other reasons than timeout, which are equally
		 * treated.
		 */
		if (slot->status != 0) {
			ret = slot->status;
			goto exit;
		}

		/* It's completely legal for userspace to provide back **less**
		 * OOB bytes than actually requested. In such case, we might
		 * just adjust the ooblen of the current request and be done
		 * with it. This is equivalent to changing the mtd_oobavail
		 * parameter in runtime, just so it's done by userspace during
		 * an I/O request in correlation to a known policy.
		 */
		if (slot->header.ooblen < iter.req.ooblen)
			iter.req.ooblen = slot->header.ooblen;

		/* There's no sane way to handle more OOB bytes and insert them
		 * into a buffer range that doesn't exist. Reject it now.
		 */
		if (slot->header.ooblen > iter.req.ooblen) {
			pr_warn_ratelimited(
			    "ufedm: OOB bytes count exceeding for read request "
			    "(ACKed %zu OOB bytes, should be up to %zu "
			    "bytes)\n",
			    (size_t)slot->header.ooblen,
			    (size_t)iter.req.ooblen);
			ret = -EOPNOTSUPP;
			goto exit;
		}

		/* Returning less data (or more) than what is requested is kinda
		 * odd and should be normally rejected, because there's no way
		 * to handle it properly against the original request.
		 *
		 * We could technically allow userspace to ACK less data bytes,
		 * but there's no real reason to allow this, for example - a
		 * NAND page of 2048 bytes should have that exact amount of
		 * (2048) data bytes.
		 * This stands in contrast to OOB bytes, which have a concept of
		 * user, free or reserved ranges.
		 *
		 * This check still works for partial reads (where we read less
		 * than a whole range of the data bytes in a page), whether
		 * because there's an origianl request to read less than that,
		 * or just because the last iteration has left us with less than
		 * a "full" size of data bytes to be read.
		 */
		if (slot->header.datalen != iter.req.datalen) {
			pr_warn_ratelimited(
			    "ufedm: incomplete read attempted "
			    "(ACKed %zu data bytes, should be %zu bytes)\n",
			    (size_t)slot->header.datalen,
			    (size_t)iter.req.datalen);
			ret = -EOPNOTSUPP;
			goto exit;
		}

		/* The slot holds the whole page, so a read that doesn't start
		 * on a page boundary has to skip the bytes before it.
		 */
		memcpy(iter.req.databuf.in,
		    (const u8 *)shm_slot->buf + iter.req.dataoffs,
		    iter.req.datalen);
		memcpy(iter.req.oobbuf.in,
		    (const u8 *)shm_slot->buf + proxy_dev->page_data_size,
		    iter.req.ooblen);

		ops->retlen += iter.req.datalen;
		ops->oobretlen += iter.req.ooblen;
	}

exit:
	proxy_device_put_slot(slot);
	return ret;
}

static int upper_write_oob(
    struct mtd_info *mtd, loff_t to, struct mtd_oob_ops *ops)
{
	int ret;
	struct upper_mtd *dev;
	struct proxy_io_slot *slot;
	struct shared_mem_slot *shm_slot;
	struct ufedm_proxy_device *proxy_dev;
	struct nand_io_iter iter;
	struct nand_device *nand;
	struct mtd_info *backing;
	struct mtd_oob_ops per_page_raw_ops;
	size_t page_oob_size;
	size_t page_data_size;

	ret = ensure_safe_environment(mtd, ops, &proxy_dev, &dev);
	if (ret < 0)
		return ret;

	/* We only program whole pages, so a write has to start on a page
	 * boundary.
	 */
	if (mtd_mod_by_ws(to, mtd) != 0)
		return -EINVAL;

	page_oob_size = proxy_dev->page_oob_size;
	page_data_size = proxy_dev->page_data_size;

	BUG_ON(page_data_size == 0);
	BUG_ON(page_oob_size == 0);

	/* For virtual proxy MTDs, backing can be NULL, but the
	 * nand pointer can't be, because we need it for the iterator,
	 * so it might be a fake backing device.
	 */
	nand = &proxy_dev->upper_mtd_dev.base;
	backing = dev->backing;
	BUG_ON(nand == NULL);

	ret = proxy_device_get_slot(proxy_dev, NAND_PAGE_WRITE, &slot);
	if (ret < 0)
		return ret;

	shm_slot = proxy_device_queue_and_slot_to_buf(
	    proxy_dev, slot->parentq->info.idx, slot->slot_idx);

	struct simple_nand_page_io_req simple_req;

	nanddev_io_for_each_page(nand, NAND_PAGE_WRITE, to, ops, &iter)
	{
		simple_req.datalen = iter.req.datalen;
		simple_req.ooblen = iter.req.ooblen;
		simple_req.databuf = iter.req.databuf.in;
		simple_req.oobbuf = iter.req.oobbuf.in;

		// FIXME: Can we integrate copy_nand_pos_to_to_io_pos_params
		// with proxy_device_io_slot_pub_new_packet tightly together?
		copy_nand_pos_to_to_io_pos_params(
		    &iter.req.pos, &simple_req.pos_params);
		proxy_device_io_slot_publish_new_packet(
		    slot, &simple_req, &iter);

		wait_for_completion(&slot->done);

		/* We might have a failure - exit now if that's the case
		 * This might be NACK from userspace, or a timeout!
		 * If that's the case we fail right here and don't proceed.
		 * There might be other reasons than timeout, which are equally
		 * treated.
		 */
		if (slot->status != 0) {
			ret = slot->status;
			goto exit;
		}

		/*
		 * An ACK was received, so we now process according to user
		 * returned lengths. We don't read the lengths from the shared
		 * memory buffer, although it is possible, but we validate the
		 * lengths upon the ACK ioctl.
		 *
		 * IMPORTANT NOTE:
		 * We DO NOT want to support partial page writes - this kind of
		 * behavior is not consistent across all NAND controllers, so we
		 * can't rely on it safely.
		 * Because of this, we must reject partial writes - i.e. any RAW
		 * write request that doesn't write the whole page + OOB
		 * together.
		 */
		if (slot->header.datalen != page_data_size ||
		    slot->header.ooblen != page_oob_size) {
			pr_warn_ratelimited(
			    "ufedm: incomplete write request attempted "
			    "(tried data: %zu bytes,oob: %zu bytes, should "
			    "be data: %zu bytes,oob: %zu bytes)\n",
			    (size_t)slot->header.datalen,
			    (size_t)slot->header.ooblen, page_data_size,
			    page_oob_size);
			ret = -EOPNOTSUPP;
			goto exit;
		}

		/* Virtual proxy MTDs don't have backing MTD */
		if (backing) {
			per_page_raw_ops.mode = MTD_OPS_RAW;
			per_page_raw_ops.len = page_data_size;
			per_page_raw_ops.ooblen = page_oob_size;
			per_page_raw_ops.ooboffs = 0;
			per_page_raw_ops.datbuf = shm_slot->buf;
			per_page_raw_ops.oobbuf =
			    shm_slot->buf + page_data_size;

			/* We can also fail right here as well.
			 * Common reasons are I/O issues in hardware, etc.
			 */
			ret = backing->_write_oob(backing,
			    nanddev_pos_to_offs(nand, &iter.req.pos),
			    &per_page_raw_ops);
			if (ret < 0)
				goto exit;
		}

		/* It's tempting to do this:
		 * ```
		 * ops->retlen += slot->header.datalen;
		 * ops->oobretlen += slot->header.ooblen;
		 * ```
		 * However, that could severely confuse the MTD client as it
		 * thought it sent a known set of bytes (for example, only
		 * data buffer, and we applied our own OOB during the
		 * transaction) and got a result of "more" bytes than it
		 * expected. So just tell the MTD client that everything is
		 * "fine" and hide the _ugly_ truth.
		 */
		ops->retlen += iter.req.datalen;
		ops->oobretlen += iter.req.ooblen;
	}

exit:
	proxy_device_put_slot(slot);
	return ret;
}

static int upper_nand_erase(
    struct nand_device *nand, const struct nand_pos *pos)
{
	WARN_ON_ONCE(1);
	return -EOPNOTSUPP;
}

static int upper_nand_markbad(
    struct nand_device *nand, const struct nand_pos *pos)
{
	WARN_ON_ONCE(1);
	return -EOPNOTSUPP;
}

static bool upper_nand_isbad(
    struct nand_device *nand, const struct nand_pos *pos)
{
	WARN_ON_ONCE(1);
	return true;
}

static const struct nand_ops upper_nand_ops = {
    .erase = upper_nand_erase,
    .markbad = upper_nand_markbad,
    .isbad = upper_nand_isbad,
};

static int upper_mtd_nand_dev_init(
    struct upper_mtd *dev, const struct nand_memory_organization *src_memorg)
{
	struct nand_memory_organization *dest_memorg;

	dest_memorg = nanddev_get_memorg(&dev->base);
	memcpy(
	    dest_memorg, src_memorg, sizeof(struct nand_memory_organization));

	return nanddev_init(&dev->base, &upper_nand_ops, THIS_MODULE);
}

static int upper_mtd_nand_dev_init_with_uapi_source(struct upper_mtd *dev,
    const struct uapi_nand_memory_organization *src_memorg)
{
	struct nand_memory_organization *dest_memorg;

	/* At this point, we have checked the source memorg
	 * (with verify_nand_memory_organization) so just apply it here.
	 */
	dest_memorg = nanddev_get_memorg(&dev->base);
	*dest_memorg = (struct nand_memory_organization){
	    .bits_per_cell = src_memorg->bits_per_cell,
	    .pagesize = src_memorg->page_datasize,
	    .oobsize = src_memorg->page_oobsize,
	    .pages_per_eraseblock = src_memorg->pages_per_eraseblock,
	    .eraseblocks_per_lun = src_memorg->eraseblocks_cnt,
	    .max_bad_eraseblocks_per_lun = src_memorg->max_bad_eraseblocks_cnt,
	    .planes_per_lun = 1,
	    .luns_per_target = 1,
	    .ntargets = 1,
	};

	return nanddev_init(&dev->base, &upper_nand_ops, THIS_MODULE);
}

int upper_mtd_non_virtual_nand_dev_init(
    struct upper_mtd *dev, struct nand_device *backing)
{
	int ret;
	struct nand_memory_organization *src_memorg =
	    nanddev_get_memorg((struct nand_device *)backing);

	ret = upper_mtd_nand_dev_init(dev, src_memorg);
	if (ret != 0) {
		pr_err("ufedm: failed to init non virtual upper MTD "
		       "with error %d (%pe)\n",
		    ret, ERR_PTR(-ret));
		return ret;
	}
	return ret;
}

int upper_mtd_virtual_nand_dev_init(
    struct upper_mtd *dev, const struct uapi_nand_memory_organization *memorg)
{
	int ret;
	ret = upper_mtd_nand_dev_init_with_uapi_source(dev, memorg);
	if (ret != 0) {
		pr_err("ufedm: failed to init virtual upper MTD "
		       "with error %d (%pe)\n",
		    ret, ERR_PTR(-ret));
		return ret;
	}

	return 0;
}

static int upper_erase(struct mtd_info *mtd, struct erase_info *instr)
{
	int ret;
	u64 end;
	u64 cur;
	u32 block;
	u64 result;
	struct erase_info cur_instr;
	struct ufedm_proxy_device *dev = mtd->priv;
	struct upper_mtd *upper_mtd_dev = &dev->upper_mtd_dev;

	if (check_add_overflow(instr->addr, instr->len, &end))
		return -EINVAL;

	/* Reject an attempt to erase a non-aligned address or length */
	if (mtd_mod_by_eb(instr->addr, mtd) || mtd_mod_by_eb(instr->len, mtd))
		return -EINVAL;

	cur_instr.len = mtd->erasesize;
	cur_instr.fail_addr = MTD_FAIL_ADDR_UNKNOWN;

	for (cur = instr->addr; cur < end; cur += mtd->erasesize) {
		block = mtd_div_by_eb(cur, mtd);
		ret = proxy_ctl_aux_request(
		    dev->id, PROXY_CTL_EVENT_TYPE_ERASE_BLOCK, block, &result);
		if (ret < 0) {
			instr->fail_addr = cur;
			return ret;
		}

		if (result > 1) {
			pr_warn_ratelimited(
			    "ufedm: invalid result for a block erase "
			    "request (%llu, should be 0 or 1)\n",
			    result);
			instr->fail_addr = cur;
			return -EINVAL;
		}

		/* 1 = failure/not approved, 0 = success/approved */
		if (result != PROXY_CTL_BLOCK_ERASURE_RESULT_OK) {
			instr->fail_addr = cur_instr.fail_addr;
			return -EIO;
		}

		if (!upper_mtd_dev->backing)
			continue;
		cur_instr.addr = cur;
		ret = mtd_erase(upper_mtd_dev->backing, &cur_instr);
		if (ret < 0) {
			instr->fail_addr = cur_instr.fail_addr;
			return ret;
		}
	}

	return 0;
}

/* The bad block table is managed by userspace, so the backing MTD is never
 * involved here.
 */
static int upper_block_isbad(struct mtd_info *mtd, loff_t offs)
{
	int ret;
	u32 block;
	u64 result;
	struct ufedm_proxy_device *dev = mtd->priv;

	if (mtd_mod_by_eb(offs, mtd))
		return -EINVAL;

	block = mtd_div_by_eb(offs, mtd);
	ret = proxy_ctl_aux_request(
	    dev->id, PROXY_CTL_EVENT_TYPE_IS_BLOCK_BAD, block, &result);
	if (ret < 0)
		return ret;

	if (result > 1) {
		pr_warn_ratelimited("ufedm: invalid result for a bad block "
				    "check (%llu, should be 0 or 1)\n",
		    result);
		return -EINVAL;
	}

	return result;
}

static int upper_block_markbad(struct mtd_info *mtd, loff_t offs)
{
	u32 block;
	u64 result;
	struct ufedm_proxy_device *dev = mtd->priv;

	if (mtd_mod_by_eb(offs, mtd))
		return -EINVAL;

	block = mtd_div_by_eb(offs, mtd);
	return proxy_ctl_aux_request(
	    dev->id, PROXY_CTL_EVENT_TYPE_MARK_BLOCK_BAD, block, &result);
}

void upper_mtd_set_callbacks(struct upper_mtd *dev)
{
	struct mtd_info *mtd;
	mtd = nanddev_to_mtd(&dev->base);
	mtd->_write_oob = upper_write_oob;
	mtd->_read_oob = upper_read_oob;
	mtd->_get_device = upper_mtd_get_device;
	mtd->_put_device = upper_mtd_put_device;
	mtd->_erase = upper_erase;
	mtd->_block_isbad = upper_block_isbad;
	mtd->_block_markbad = upper_block_markbad;
}
