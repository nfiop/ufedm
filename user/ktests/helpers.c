/*
 * SPDX-License-Identifier: GPL-2.0-only
 * Copyright (c) 2026 Liav A
 */

#include <fcntl.h>
#include <mtd/mtd-user.h>
#include <signal.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <sys/wait.h>

/* Imported from libufedm-dev */
#include "linux-proxy-mtd/proxy_ctl_aux.h"
#include "linux-proxy-mtd/proxy_ctl_ioctl.h"
#include "linux-proxy-mtd/proxy_ioctl.h"
#include "linux-proxy-mtd/shared_mem.h"

#include "ktest.h"

#define MAX_SLOTS 64

int load_module(const char *name, const char *params)
{
	int fd;
	int ret = 0;
	char path[128];

	snprintf(path, sizeof(path), "/modules/%s.ko", name);
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -errno;

	if (syscall(SYS_finit_module, fd, params, 0) < 0)
		ret = -errno;
	close(fd);
	return ret;
}

int unload_module(const char *name)
{
	if (syscall(SYS_delete_module, name, O_NONBLOCK) < 0)
		return -errno;
	return 0;
}

bool has_module(const char *name)
{
	char path[128];

	snprintf(path, sizeof(path), "/modules/%s.ko", name);
	return access(path, R_OK) == 0;
}

int load_nandsim(void)
{
	return load_module("nandsim",
	    "first_id_byte=0x20 second_id_byte=0xaa third_id_byte=0x00 "
	    "fourth_id_byte=0x15 badblocks=5");
}

int find_mtd(const char *name, int nth)
{
	FILE *f;
	char path[64];
	char line[128];

	for (int i = 0; i < 32; i++) {
		snprintf(path, sizeof(path), "/sys/class/mtd/mtd%d/name", i);
		f = fopen(path, "re");
		if (!f)
			continue;

		if (!fgets(line, sizeof(line), f))
			line[0] = '\0';
		fclose(f);

		line[strcspn(line, "\n")] = '\0';
		if (strcmp(line, name) == 0 && nth-- == 0)
			return i;
	}

	return -ENOENT;
}

static int ioctl_errno(int fd, unsigned long cmd, void *arg)
{
	int ret = ioctl(fd, cmd, arg);

	return ret < 0 ? -errno : ret;
}

static int open_errno(const char *path, int flags)
{
	int fd = open(path, flags | O_CLOEXEC);

	return fd < 0 ? -errno : fd;
}

int open_ctl(void)
{
	return open_errno("/dev/ufedm_proxyctl", O_RDWR);
}

int open_proxy(u32 proxy_index)
{
	char path[64];

	snprintf(path, sizeof(path), "/dev/ufedm_proxy%u", proxy_index);
	return open_errno(path, O_RDWR);
}

int open_mtd(int mtd_index, int flags)
{
	char path[64];

	snprintf(path, sizeof(path), "/dev/mtd%d", mtd_index);
	return open_errno(path, flags);
}

static int ctl_ioctl(unsigned long cmd, void *arg)
{
	int fd;
	int ret;

	fd = open_ctl();
	if (fd < 0)
		return fd;

	ret = ioctl_errno(fd, cmd, arg);
	close(fd);
	return ret;
}

int attach_mtd(int mtd_index, u32 *proxy_index)
{
	int ret;
	struct proxy_mtd_attach_desc desc = {.backing_mtd_index = mtd_index};

	ret = ctl_ioctl(PROXY_CTL_IOC_CREATE_MTD, &desc);
	if (ret == 0 && proxy_index)
		*proxy_index = desc.new_proxy_dev_index;
	return ret;
}

int attach_mtd_with_ctl(int ctl_fd, int mtd_index)
{
	struct proxy_mtd_attach_desc desc = {.backing_mtd_index = mtd_index};

	return ioctl_errno(ctl_fd, PROXY_CTL_IOC_CREATE_MTD, &desc);
}

int attach_virtual(u32 page_size, u32 oob_size, u32 pages_per_block, u32 blocks,
    u32 bits_per_cell, u32 *proxy_index)
{
	int ret;
	struct proxy_virtual_nand_device_desc desc = {
	    .memorg = {.bits_per_cell = bits_per_cell,
		.page_datasize = page_size,
		.page_oobsize = oob_size,
		.pages_per_eraseblock = pages_per_block,
		.eraseblocks_cnt = blocks,
		.max_bad_eraseblocks_cnt = 20}};

	ret = ctl_ioctl(PROXY_CTL_IOC_CREATE_VIRTUAL_MTD, &desc);
	if (ret == 0 && proxy_index)
		*proxy_index = desc.new_index.proxy_dev_index;
	return ret;
}

int detach_proxy(u32 proxy_index)
{
	struct proxy_mtd_index_desc desc = {.proxy_dev_index = proxy_index};

	return ctl_ioctl(PROXY_CTL_IOC_DESTROY_MTD, &desc);
}

int proxy_get_info(int proxy_fd, struct proxy_mtd_info *info)
{
	return ioctl_errno(proxy_fd, PROXY_IOC_GET_MTD_INFO, info);
}

int proxy_erase(int proxy_fd, u64 offset, u64 length)
{
	struct proxy_mtd_erase_req req = {.offset = offset, .length = length};

	return ioctl_errno(proxy_fd, PROXY_IOC_MTD_ERASE, &req);
}

int proxy_write(int proxy_fd, u64 offset, const void *buf, u32 len)
{
	int ret;
	struct proxy_upper_mtd_write_req req = {
	    .offset = offset, .buffer = (uintptr_t)buf, .length = len};

	ret = ioctl_errno(proxy_fd, PROXY_IOC_UPPER_MTD_WRITE, &req);
	if (ret < 0)
		return ret;
	return req.retlen == len ? 0 : -EIO;
}

int proxy_read(int proxy_fd, u64 offset, void *buf, u32 len)
{
	int ret;
	struct proxy_upper_mtd_read_req req = {
	    .offset = offset, .buffer = (uintptr_t)buf, .length = len};

	ret = ioctl_errno(proxy_fd, PROXY_IOC_UPPER_MTD_READ, &req);
	if (ret < 0)
		return ret;
	return req.retlen == len ? 0 : -EIO;
}

int mtd_read_at(int fd, off_t offset, void *buf, size_t len)
{
	ssize_t ret = pread(fd, buf, len, offset);

	if (ret < 0)
		return -errno;
	return (size_t)ret == len ? 0 : -EIO;
}

int mtd_write_at(int fd, off_t offset, const void *buf, size_t len)
{
	ssize_t ret = pwrite(fd, buf, len, offset);

	if (ret < 0)
		return -errno;
	return (size_t)ret == len ? 0 : -EIO;
}

int mtd_erase_blocks(int fd, u32 block, u32 count)
{
	struct erase_info_user req = {.start = block * CHIP_BLOCK_SIZE,
	    .length = count * CHIP_BLOCK_SIZE};

	return ioctl_errno(fd, MEMERASE, &req);
}

int mtd_is_bad(int fd, u32 block)
{
	loff_t offset = (loff_t)block * CHIP_BLOCK_SIZE;

	return ioctl_errno(fd, MEMGETBADBLOCK, &offset);
}

int mtd_mark_bad(int fd, u32 block)
{
	loff_t offset = (loff_t)block * CHIP_BLOCK_SIZE;

	return ioctl_errno(fd, MEMSETBADBLOCK, &offset);
}

static void answer_page_io(int proxy_fd, struct shared_mem_slot *slot,
    const struct proxy_shm_queue_info *queue, u32 slot_idx, u64 seq_num,
    const struct proxy_mtd_info *info, int io_errno)
{
	int ret;
	u32 data_size = info->flash_page_size - info->flash_oob_size;
	struct proxy_answer_base base = {
	    .queue_idx = queue->idx, .seq_num = seq_num, .slot_num = slot_idx};

	if (io_errno != 0) {
		struct proxy_nack nack = {
		    .base = base, .positive_errno = io_errno};

		ret = ioctl_errno(proxy_fd, PROXY_IOC_NACK, &nack);
	} else {
		struct proxy_ack ack = {.base = base,
		    .retlen = slot->header.datalen,
		    .oob_retlen = slot->header.ooblen};

		/* Writes are always done in whole pages */
		if (queue->type == PROXY_QUEUE_TYPE_WRITE) {
			ack.retlen = data_size;
			ack.oob_retlen = info->flash_oob_size;
			memset(
			    slot->buf + data_size, 0xff, info->flash_oob_size);
		}

		ret = ioctl_errno(proxy_fd, PROXY_IOC_ACK, &ack);
	}

	if (ret < 0)
		printf("  fake daemon: failed to answer: %s\n", strerror(-ret));
}

static void answer_aux_event(
    int ctl_fd, const struct fake_daemon_options *opts, bool *bad_blocks)
{
	struct proxy_ctl_event event;
	struct proxy_ctl_user_reply reply;

	if (read(ctl_fd, &event, sizeof(event)) != sizeof(event))
		return;

	memset(&reply, 0, sizeof(reply));
	reply.seq_num = event.seq_num;
	reply.proxy_index = event.proxy_index;
	reply.positive_errno = opts->aux_errno;

	if (event.arg >= CHIP_BLOCKS) {
		reply.positive_errno = EINVAL;
	} else if (opts->aux_errno == 0) {
		switch (event.type) {
		case PROXY_CTL_EVENT_TYPE_ERASE_BLOCK:
			if ((int)event.arg == opts->refused_block)
				reply.result =
				    PROXY_CTL_BLOCK_ERASURE_RESULT_FAILED;
			break;
		case PROXY_CTL_EVENT_TYPE_MARK_BLOCK_BAD:
			bad_blocks[event.arg] = true;
			break;
		case PROXY_CTL_EVENT_TYPE_IS_BLOCK_BAD:
			reply.result = bad_blocks[event.arg];
			break;
		default:
			reply.positive_errno = EOPNOTSUPP;
			break;
		}
	}

	if (write(ctl_fd, &reply, sizeof(reply)) < 0)
		printf("  fake daemon: failed to reply: %s\n", strerror(errno));
}

static void run_fake_daemon(
    int proxy_fd, int ready_fd, const struct fake_daemon_options *opts)
{
	int ctl_fd;
	u64 seq_num;
	u8 *shm;
	struct shared_mem_slot *slot;
	struct proxy_shm_info shm_info;
	struct proxy_mtd_info mtd_info;
	struct proxy_shm_queue_info queues[__PROXY_QUEUE_TYPE_MAX];
	static bool bad_blocks[CHIP_BLOCKS];
	static u64 seen[__PROXY_QUEUE_TYPE_MAX][MAX_SLOTS];

	ctl_fd = open("/dev/ufedm_proxyctl", O_RDWR | O_NONBLOCK | O_CLOEXEC);
	if (ctl_fd < 0)
		FAIL("fake daemon: can't open the ctl device: %s",
		    strerror(errno));

	CHECK_OK(proxy_get_info(proxy_fd, &mtd_info));
	CHECK_OK(ioctl_errno(proxy_fd, PROXY_IOC_GET_SHM_INFO, &shm_info));
	CHECK_EQ(shm_info.queues_count, __PROXY_QUEUE_TYPE_MAX);
	for (u32 i = 0; i < shm_info.queues_count; i++) {
		queues[i] = (struct proxy_shm_queue_info){.idx = i};
		CHECK_OK(ioctl_errno(
		    proxy_fd, PROXY_IOC_GET_QUEUE_INFO, &queues[i]));
		CHECK(queues[i].slots_count <= MAX_SLOTS);
	}

	shm = mmap(NULL, shm_info.total_buf_size, PROT_READ | PROT_WRITE,
	    MAP_SHARED, proxy_fd, 0);
	CHECK(shm != MAP_FAILED);

	/* Don't answer requests of a previous daemon */
	for (u32 i = 0; i < shm_info.queues_count; i++)
		for (u32 j = 0; j < queues[i].slots_count; j++) {
			slot = (void *)(shm + queues[i].mem_offset +
					j * shm_info.slot_size);
			seen[i][j] = slot->header.seq_num;
		}

	CHECK_EQ(write(ready_fd, "", 1), 1);
	close(ready_fd);

	/* Polling is slower than using eventfds, but it's simple */
	while (true) {
		answer_aux_event(ctl_fd, opts, bad_blocks);

		for (u32 i = 0; i < shm_info.queues_count; i++)
			for (u32 j = 0; j < queues[i].slots_count; j++) {
				slot = (void *)(shm + queues[i].mem_offset +
						j * shm_info.slot_size);
				seq_num = __atomic_load_n(
				    &slot->header.seq_num, __ATOMIC_ACQUIRE);
				if (seq_num == seen[i][j])
					continue;

				/* The number could be set before the rest of
				 * the slot.
				 */
				usleep(2000);
				seen[i][j] = seq_num;
				answer_page_io(proxy_fd, slot, &queues[i], j,
				    seq_num, &mtd_info, opts->io_errno);
			}
		usleep(500);
	}
}

pid_t start_fake_daemon(int proxy_fd, const struct fake_daemon_options *opts)
{
	char c;
	pid_t pid;
	int ready[2];

	CHECK_EQ(pipe(ready), 0);
	pid = fork();
	CHECK(pid >= 0);
	if (pid == 0) {
		close(ready[0]);
		run_fake_daemon(proxy_fd, ready[1], opts);
	}

	close(ready[1]);
	if (read(ready[0], &c, 1) != 1)
		FAIL("the fake daemon didn't start");
	close(ready[0]);
	return pid;
}

void stop_process(pid_t pid, int signal)
{
	kill(pid, signal);
	waitpid(pid, NULL, 0);
}

long available_memory(void)
{
	int fd;
	FILE *f;
	long kib = -1;
	char line[128];

	sync();
	fd = open("/proc/sys/vm/drop_caches", O_WRONLY | O_CLOEXEC);
	if (fd >= 0) {
		CHECK_EQ(write(fd, "3", 1), 1);
		close(fd);
	}

	/* Some of the memory is freed after a grace period of RCU */
	usleep(500000);

	f = fopen("/proc/meminfo", "re");
	CHECK(f != NULL);
	while (fgets(line, sizeof(line), f))
		if (sscanf(line, "MemAvailable: %ld", &kib) == 1)
			break;
	fclose(f);
	CHECK(kib > 0);
	return kib;
}
