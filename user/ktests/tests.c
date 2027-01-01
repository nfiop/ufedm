/*
 * SPDX-License-Identifier: GPL-2.0-only
 * Copyright (c) 2026 Liav A
 */

#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/wait.h>

/* Imported from libufedm-dev */
#include "linux-proxy-mtd/proxy_ioctl.h"

#include "ktest.h"

static const struct fake_daemon_options default_daemon = {.refused_block = -1};

/* These 3 end the test if something failed */

static int chip_mtd(void)
{
	int mtd = find_mtd(NANDSIM_PARTITION_NAME, 0);

	CHECK_OK(mtd);
	return mtd;
}

static int upper_mtd(void)
{
	int mtd = find_mtd(UPPER_MTD_NAME, 0);

	CHECK_OK(mtd);
	return mtd;
}

static u32 attach_chip(void)
{
	u32 proxy;

	CHECK_OK(attach_mtd(chip_mtd(), &proxy));
	return proxy;
}

static bool buffer_is(const void *buf, int c, size_t len)
{
	const unsigned char *p = buf;

	for (size_t i = 0; i < len; i++)
		if (p[i] != (unsigned char)c)
			return false;
	return true;
}

/* Fill the first page of each block */
static void fill_blocks(int fd, u32 first, u32 last, int c)
{
	char buf[CHIP_PAGE_SIZE];

	memset(buf, c, sizeof(buf));
	for (u32 i = first; i <= last; i++)
		CHECK_OK(mtd_write_at(
		    fd, (off_t)i * CHIP_BLOCK_SIZE, buf, sizeof(buf)));
}

static bool block_is(int fd, u32 block, int c)
{
	char buf[CHIP_PAGE_SIZE];

	CHECK_OK(mtd_read_at(
	    fd, (off_t)block * CHIP_BLOCK_SIZE, buf, sizeof(buf)));
	return buffer_is(buf, c, sizeof(buf));
}

static void test_load_unload(void)
{
	/* The module is already loaded */
	for (int i = 0; i < 20; i++) {
		CHECK_OK(unload_module("ufedm"));
		CHECK_FAILS(open_ctl(), ENOENT);
		CHECK_OK(load_module("ufedm", ""));
		CHECK_OK(open_ctl());
		/* The file is still open, so the module is in use */
		CHECK_FAILS(unload_module("ufedm"), EWOULDBLOCK);
		closefrom(3);
	}
}

static void test_attach_detach(void)
{
	int fd;
	u32 proxy;
	int mtd = chip_mtd();
	struct proxy_mtd_info info;

	for (int i = 0; i < 5; i++) {
		CHECK_OK(attach_mtd(mtd, &proxy));
		CHECK_OK(find_mtd(UPPER_MTD_NAME, 0));
		CHECK_FAILS(unload_module("nandsim"), EWOULDBLOCK);

		fd = open_proxy(proxy);
		CHECK_OK(fd);
		CHECK_OK(proxy_get_info(fd, &info));
		close(fd);
		CHECK_EQ(info.backing_mtd_index, mtd);
		CHECK_EQ(info.flash_page_size, CHIP_PAGE_SIZE + CHIP_OOB_SIZE);
		CHECK_EQ(info.flash_oob_size, CHIP_OOB_SIZE);
		CHECK_EQ(info.flash_pages_per_sector_cnt, CHIP_PAGES_PER_BLOCK);
		CHECK_EQ(info.flash_erase_sector_size, CHIP_BLOCK_SIZE);
		CHECK_EQ(info.flash_sectors_cnt, CHIP_BLOCKS);
		CHECK_EQ(info.flash_size, (u64)CHIP_BLOCKS * CHIP_BLOCK_SIZE);

		CHECK_OK(detach_proxy(proxy));
		CHECK_FAILS(find_mtd(UPPER_MTD_NAME, 0), ENOENT);
		CHECK_FAILS(open_proxy(proxy), ENOENT);
	}

	/* This fails if a reference to the backing MTD was leaked */
	CHECK_OK(unload_module("nandsim"));
}

static void test_attach_errors(void)
{
	CHECK_FAILS(attach_mtd(30, NULL), ENODEV);
	CHECK_FAILS(detach_proxy(0), ENODEV);
}

static void test_attach_duplicate(void)
{
	int ctl;
	int go[2];
	int status;
	int attached = 0;
	int mtd = chip_mtd();
	u32 proxy = attach_chip();

	CHECK_FAILS(attach_mtd(mtd, NULL), EEXIST);
	CHECK_OK(detach_proxy(proxy));

	/* Only one of these should win. The ctl device can be opened once, so
	 * they have to share the file.
	 */
	ctl = open_ctl();
	CHECK_OK(ctl);
	CHECK_EQ(pipe(go), 0);
	for (int i = 0; i < 16; i++) {
		pid_t pid = fork();

		CHECK(pid >= 0);
		if (pid == 0) {
			char c;

			close(go[1]);
			/* Returns when the parent closes the pipe */
			if (read(go[0], &c, 1) != 0)
				_exit(EIO);
			_exit(-attach_mtd_with_ctl(ctl, mtd));
		}
	}
	close(go[0]);
	close(go[1]);

	while (wait(&status) > 0) {
		CHECK(WIFEXITED(status));
		if (WEXITSTATUS(status) == 0)
			attached++;
		else
			CHECK_EQ(WEXITSTATUS(status), EEXIST);
	}
	CHECK_EQ(attached, 1);
}

static void test_attach_upper_mtd(void)
{
	u32 proxy = attach_chip();

	for (int i = 0; i < 5; i++)
		CHECK_FAILS(attach_mtd(upper_mtd(), NULL), EINVAL);
	/* This fails if a reference was leaked */
	CHECK_OK(detach_proxy(proxy));

	CHECK_OK(attach_virtual(2048, 64, 64, 1024, 1, &proxy));
	CHECK_FAILS(attach_mtd(upper_mtd(), NULL), EINVAL);
	CHECK_OK(detach_proxy(proxy));
}

/* Most kernels are configured without CONFIG_MTD_PARTITIONED_MASTER, so they
 * have only the partition of nandsim.
 */
static void test_attach_master(void)
{
	u32 proxy;
	int fd;
	struct proxy_mtd_info info;
	int master = find_mtd(CHIP_NAME, 0);

	if (master < 0)
		SKIP("the kernel doesn't expose master MTDs");

	CHECK_OK(attach_mtd(master, &proxy));
	fd = open_proxy(proxy);
	CHECK_OK(fd);
	CHECK_OK(proxy_get_info(fd, &info));
	CHECK_EQ(info.backing_mtd_index, master);

	/* Same chip */
	CHECK_FAILS(attach_mtd(chip_mtd(), NULL), EEXIST);
}

/* The index of a backing MTD is easily confused with 0 */
static void test_backing_index(void)
{
	int fd;
	u32 proxy;
	struct proxy_mtd_info info;

	/* This one takes mtd0 */
	CHECK_OK(attach_virtual(2048, 64, 64, 1024, 1, NULL));
	CHECK_OK(load_nandsim());
	CHECK(chip_mtd() != 0);

	CHECK_OK(attach_mtd(chip_mtd(), &proxy));
	fd = open_proxy(proxy);
	CHECK_OK(fd);
	CHECK_OK(proxy_get_info(fd, &info));
	CHECK_EQ(info.backing_mtd_index, chip_mtd());
}

static void load_partitioned_nandsim(const char *partitions)
{
	int ret;
	char params[256];

	if (!has_module("cmdlinepart"))
		SKIP("the kernel has no cmdlinepart module");

	snprintf(params, sizeof(params), "mtdparts=\"%s:%s\"", CHIP_NAME,
	    partitions);
	ret = load_module("cmdlinepart", params);
	CHECK_OK(ret);
	CHECK_OK(load_nandsim());
}

static void test_partitions(void)
{
	int fd;
	u32 proxy;
	struct proxy_mtd_info info;

	load_partitioned_nandsim(
	    "256m(whole),256m@0(whole2),128m@0(head),128m@128m(tail)");
	CHECK_OK(find_mtd("tail", 0));

	/* Only partitions that span the whole chip are allowed */
	CHECK_FAILS(attach_mtd(find_mtd("head", 0), NULL), EOPNOTSUPP);
	CHECK_FAILS(attach_mtd(find_mtd("tail", 0), NULL), EOPNOTSUPP);

	CHECK_OK(attach_mtd(find_mtd("whole", 0), &proxy));
	CHECK_FAILS(attach_mtd(find_mtd("whole2", 0), NULL), EEXIST);
	CHECK_OK(detach_proxy(proxy));

	CHECK_OK(attach_mtd(find_mtd("whole2", 0), &proxy));
	fd = open_proxy(proxy);
	CHECK_OK(fd);
	CHECK_OK(proxy_get_info(fd, &info));
	CHECK_EQ(info.backing_mtd_index, find_mtd("whole2", 0));
	close(fd);
	CHECK_OK(detach_proxy(proxy));

	/* This fails if a reference was leaked by any of the above */
	CHECK_OK(unload_module("nandsim"));
}

static void test_read_only_partition(void)
{
	int fd;
	int writable_fd;
	u32 proxy;
	char buf[CHIP_PAGE_SIZE] = {0};

	load_partitioned_nandsim("256m(locked)ro,256m@0(writable)");
	writable_fd = open_mtd(find_mtd("writable", 0), O_RDWR);
	CHECK_OK(writable_fd);
	fill_blocks(writable_fd, 2, 2, 0x42);

	CHECK_OK(attach_mtd(find_mtd("locked", 0), &proxy));
	CHECK_FAILS(open_mtd(upper_mtd(), O_RDWR), EACCES);

	fd = open_proxy(proxy);
	CHECK_OK(fd);
	CHECK_FAILS(
	    proxy_erase(fd, 2 * CHIP_BLOCK_SIZE, CHIP_BLOCK_SIZE), EROFS);
	CHECK_FAILS(
	    proxy_write(fd, 3 * CHIP_BLOCK_SIZE, buf, sizeof(buf)), EROFS);

	CHECK(block_is(writable_fd, 2, 0x42));
	CHECK(block_is(writable_fd, 3, 0xff));
}

static void test_virtual_geometry(void)
{
	int fd;
	u32 proxy;
	struct proxy_mtd_info info;
	static const u32 valid[][4] = {
	    {2048, 64, 64, 1024}, {512, 16, 32, 1}, {4096, 224, 64, 2048}};
	static const u32 invalid[][5] = {
	    {3072, 64, 64, 1024, 1}, /* Not a power of 2 */
	    {0, 64, 64, 1024, 1},    /* No data */
	    {2048, 0, 64, 1024, 1},  /* No OOB */
	    {2048, 64, 0, 1024, 1},  /* No pages */
	    {2048, 64, 64, 0, 1},    /* No blocks */
	    {2048, 64, 64, 1024, 0}, /* No bits in a cell */
	    {0x08000000, 64, 1, 16, 1}, /* Huge pages */
	    {0x80000000, 64, 1, 1, 1},
	    {2048, 64, 64, 1024 * 1024 + 1, 1}, /* Too many blocks */
	    {16384, 64, 260000, 0xffffffff, 1}, /* Size overflow */
	};

	for (size_t i = 0; i < sizeof(valid) / sizeof(valid[0]); i++) {
		const u32 *v = valid[i];

		CHECK_OK(attach_virtual(v[0], v[1], v[2], v[3], 1, &proxy));
		fd = open_proxy(proxy);
		CHECK_OK(fd);
		CHECK_OK(proxy_get_info(fd, &info));
		close(fd);
		CHECK_EQ(info.backing_mtd_index, (u32)-1);
		CHECK_EQ(info.flash_page_size, v[0] + v[1]);
		CHECK_EQ(info.flash_oob_size, v[1]);
		CHECK_EQ(info.flash_pages_per_sector_cnt, v[2]);
		CHECK_EQ(info.flash_sectors_cnt, v[3]);
		CHECK_EQ(info.flash_size, (u64)v[0] * v[2] * v[3]);
		CHECK_OK(detach_proxy(proxy));
	}

	for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
		const u32 *v = invalid[i];
		int ret = attach_virtual(v[0], v[1], v[2], v[3], v[4], NULL);

		if (ret != -EINVAL)
			FAIL("%u+%u, %u pages, %u blocks, %u bits gave \"%s\"",
			    v[0], v[1], v[2], v[3], v[4],
			    ret < 0 ? strerror(-ret) : "success");
	}
}

static void test_busy(void)
{
	int fd;
	u32 proxy = attach_chip();

	fd = open_proxy(proxy);
	CHECK_OK(fd);
	CHECK_FAILS(open_proxy(proxy), EBUSY);
	CHECK_FAILS(detach_proxy(proxy), EBUSY);
	close(fd);

	fd = open_mtd(upper_mtd(), O_RDWR);
	CHECK_OK(fd);
	CHECK_FAILS(detach_proxy(proxy), EBUSY);
	close(fd);

	fd = open_ctl();
	CHECK_OK(fd);
	CHECK_FAILS(open_ctl(), EBUSY);
	close(fd);

	CHECK_OK(detach_proxy(proxy));
}

static void test_page_io(void)
{
	int backing_fd;
	int upper_fd;
	int proxy_fd;
	char buf[4 * CHIP_PAGE_SIZE];

	backing_fd = open_mtd(chip_mtd(), O_RDWR);
	CHECK_OK(backing_fd);
	proxy_fd = open_proxy(attach_chip());
	CHECK_OK(proxy_fd);
	upper_fd = open_mtd(upper_mtd(), O_RDWR);
	CHECK_OK(upper_fd);
	start_fake_daemon(proxy_fd, &default_daemon);

	/* Each page has different data, to see that they aren't mixed up */
	for (int i = 0; i < 4; i++)
		memset(buf + i * CHIP_PAGE_SIZE, 0xa0 + i, CHIP_PAGE_SIZE);
	CHECK_OK(
	    mtd_write_at(upper_fd, 2 * CHIP_BLOCK_SIZE, buf, sizeof(buf)));
	CHECK_OK(
	    proxy_write(proxy_fd, 3 * CHIP_BLOCK_SIZE, buf, sizeof(buf)));

	for (int block = 2; block <= 3; block++) {
		off_t offset = (off_t)block * CHIP_BLOCK_SIZE;

		memset(buf, 0, sizeof(buf));
		CHECK_OK(mtd_read_at(upper_fd, offset, buf, sizeof(buf)));
		for (int i = 0; i < 4; i++)
			CHECK(buffer_is(buf + i * CHIP_PAGE_SIZE, 0xa0 + i,
			    CHIP_PAGE_SIZE));

		memset(buf, 0, sizeof(buf));
		CHECK_OK(proxy_read(proxy_fd, offset, buf, sizeof(buf)));
		for (int i = 0; i < 4; i++)
			CHECK(buffer_is(buf + i * CHIP_PAGE_SIZE, 0xa0 + i,
			    CHIP_PAGE_SIZE));

		CHECK(block_is(backing_fd, block, 0xa0));
	}
	CHECK(block_is(backing_fd, 0, 0xff));

	/* Not aligned to a page */
	CHECK_OK(mtd_read_at(
	    upper_fd, 2 * CHIP_BLOCK_SIZE + CHIP_PAGE_SIZE - 8, buf, 16));
	CHECK(buffer_is(buf, 0xa0, 8));
	CHECK(buffer_is(buf + 8, 0xa1, 8));
}

static void test_page_io_errors(void)
{
	pid_t pid;
	int upper_fd;
	int proxy_fd;
	char buf[CHIP_PAGE_SIZE] = {0};
	struct fake_daemon_options nack = {
	    .io_errno = EIO, .refused_block = -1};

	proxy_fd = open_proxy(attach_chip());
	CHECK_OK(proxy_fd);
	upper_fd = open_mtd(upper_mtd(), O_RDWR);
	CHECK_OK(upper_fd);

	/* Nobody answers */
	CHECK_FAILS(mtd_read_at(upper_fd, 0, buf, sizeof(buf)), ETIMEDOUT);
	CHECK_FAILS(mtd_write_at(upper_fd, 0, buf, sizeof(buf)), ETIMEDOUT);

	pid = start_fake_daemon(proxy_fd, &nack);
	CHECK_FAILS(mtd_read_at(upper_fd, 0, buf, sizeof(buf)), EIO);
	CHECK_FAILS(mtd_write_at(upper_fd, 0, buf, sizeof(buf)), EIO);
	stop_process(pid, SIGKILL);

	/* It should work after failures */
	start_fake_daemon(proxy_fd, &default_daemon);
	CHECK_OK(mtd_write_at(upper_fd, 0, buf, sizeof(buf)));
	CHECK(block_is(upper_fd, 0, 0));
}

static void test_erase_approval(void)
{
	int backing_fd;
	int upper_fd;
	int proxy_fd;
	struct fake_daemon_options opts = {.refused_block = 3};

	backing_fd = open_mtd(chip_mtd(), O_RDWR);
	CHECK_OK(backing_fd);
	fill_blocks(backing_fd, 1, 4, 0x42);

	proxy_fd = open_proxy(attach_chip());
	CHECK_OK(proxy_fd);
	upper_fd = open_mtd(upper_mtd(), O_RDWR);
	CHECK_OK(upper_fd);
	start_fake_daemon(proxy_fd, &opts);

	/* The daemon is asked about each block, so this stops at block 3 */
	CHECK_FAILS(mtd_erase_blocks(upper_fd, 2, 3), EIO);
	CHECK(block_is(backing_fd, 1, 0x42));
	CHECK(block_is(backing_fd, 2, 0xff));
	CHECK(block_is(backing_fd, 3, 0x42));
	CHECK(block_is(backing_fd, 4, 0x42));

	CHECK_OK(mtd_erase_blocks(upper_fd, 4, 1));
	CHECK(block_is(backing_fd, 4, 0xff));
}

static void test_bad_blocks(void)
{
	pid_t pid;
	int backing_fd;
	int upper_fd;
	int proxy_fd;
	struct fake_daemon_options opts = {
	    .aux_errno = ENOMEM, .refused_block = -1};

	backing_fd = open_mtd(chip_mtd(), O_RDWR);
	CHECK_OK(backing_fd);
	proxy_fd = open_proxy(attach_chip());
	CHECK_OK(proxy_fd);
	upper_fd = open_mtd(upper_mtd(), O_RDWR);
	CHECK_OK(upper_fd);

	pid = start_fake_daemon(proxy_fd, &default_daemon);
	CHECK_EQ(mtd_is_bad(upper_fd, 6), 0);
	CHECK_OK(mtd_mark_bad(upper_fd, 6));
	CHECK_EQ(mtd_is_bad(upper_fd, 6), 1);
	CHECK_EQ(mtd_is_bad(upper_fd, 7), 0);

	/* The table is managed by the daemon, and not by the chip */
	CHECK_EQ(mtd_is_bad(backing_fd, 6), 0);
	CHECK_EQ(mtd_is_bad(backing_fd, CHIP_BAD_BLOCK), 1);
	CHECK_EQ(mtd_is_bad(upper_fd, CHIP_BAD_BLOCK), 0);
	stop_process(pid, SIGKILL);

	/* Errors of the daemon are returned as they are */
	start_fake_daemon(proxy_fd, &opts);
	CHECK_FAILS(mtd_is_bad(upper_fd, 6), ENOMEM);
	CHECK_FAILS(mtd_mark_bad(upper_fd, 6), ENOMEM);
	CHECK_FAILS(mtd_erase_blocks(upper_fd, 1, 1), ENOMEM);
}

static void test_aux_without_answer(void)
{
	int ctl_fd;
	int upper_fd;

	attach_chip();
	upper_fd = open_mtd(upper_mtd(), O_RDWR);
	CHECK_OK(upper_fd);

	CHECK_FAILS(mtd_is_bad(upper_fd, 1), ENOTCONN);
	CHECK_FAILS(mtd_erase_blocks(upper_fd, 1, 1), ENOTCONN);

	ctl_fd = open_ctl();
	CHECK_OK(ctl_fd);
	CHECK_FAILS(mtd_is_bad(upper_fd, 1), ETIMEDOUT);
	CHECK_FAILS(mtd_erase_blocks(upper_fd, 1, 1), ETIMEDOUT);
}

static void test_proxy_erase(void)
{
	int backing_fd;
	int proxy_fd;
	u32 proxy;

	backing_fd = open_mtd(chip_mtd(), O_RDWR);
	CHECK_OK(backing_fd);
	fill_blocks(backing_fd, 1, 3, 0x42);

	proxy = attach_chip();
	proxy_fd = open_proxy(proxy);
	CHECK_OK(proxy_fd);

	CHECK_FAILS(proxy_erase(proxy_fd, CHIP_PAGE_SIZE, CHIP_BLOCK_SIZE),
	    EINVAL);
	CHECK_FAILS(proxy_erase(proxy_fd, CHIP_BLOCK_SIZE, CHIP_PAGE_SIZE),
	    EINVAL);
	CHECK(block_is(backing_fd, 1, 0x42));

	CHECK_OK(proxy_erase(proxy_fd, 2 * CHIP_BLOCK_SIZE, CHIP_BLOCK_SIZE));
	CHECK(block_is(backing_fd, 1, 0x42));
	CHECK(block_is(backing_fd, 2, 0xff));
	CHECK(block_is(backing_fd, 3, 0x42));
	close(proxy_fd);
	CHECK_OK(detach_proxy(proxy));

	/* There's nothing to erase in a virtual device */
	CHECK_OK(attach_virtual(2048, 64, 64, 1024, 1, &proxy));
	proxy_fd = open_proxy(proxy);
	CHECK_OK(proxy_fd);
	CHECK_FAILS(proxy_erase(proxy_fd, 0, CHIP_BLOCK_SIZE), EINVAL);
}

/* The kernel uses the lowest free ID for a new eventfd */
static int next_eventfd_id(void)
{
	int fd;
	FILE *f;
	int id = -1;
	char path[64];
	char line[128];

	fd = eventfd(0, 0);
	CHECK(fd >= 0);
	snprintf(path, sizeof(path), "/proc/self/fdinfo/%d", fd);
	f = fopen(path, "r");
	CHECK(f != NULL);
	while (fgets(line, sizeof(line), f))
		if (sscanf(line, "eventfd-id: %d", &id) == 1)
			break;
	fclose(f);
	close(fd);
	CHECK(id >= 0);
	return id;
}

static void test_eventfd_leak(void)
{
	int proxy_fd;
	u32 proxy = attach_chip();
	int id = next_eventfd_id();

	proxy_fd = open_proxy(proxy);
	CHECK_OK(proxy_fd);
	for (int i = 0; i < 20; i++) {
		struct proxy_register_eventfd req = {
		    .type = i % 2, .slot_idx = i / 2, .fd = eventfd(0, 0)};

		CHECK(req.fd >= 0);
		CHECK_EQ(ioctl(proxy_fd, PROXY_IOC_REGISTER_EVENTFD, &req), 0);
		close(req.fd);
	}

	/* They are still in use, otherwise this test is useless */
	CHECK(next_eventfd_id() != id);

	close(proxy_fd);
	CHECK_OK(detach_proxy(proxy));
	CHECK_EQ(next_eventfd_id(), id);
}

static void attach_and_detach_large_device(int times)
{
	u32 proxy;

	for (int i = 0; i < times; i++) {
		CHECK_OK(attach_virtual(512, 16, 1, 1000000, 1, &proxy));
		CHECK_OK(detach_proxy(proxy));
	}
}

static void test_memory_leak(void)
{
	long before;
	long lost;

	/* The first times could fill caches of the kernel */
	attach_and_detach_large_device(10);
	before = available_memory();
	attach_and_detach_large_device(100);
	lost = before - available_memory();

	/* Each device has a table of more than 250 KiB */
	if (lost > 12 * 1024)
		FAIL("lost %ld KiB after 100 times", lost);
}

/* Look for a use after free of the device */
static void test_open_detach_race(void)
{
	int ret;
	u32 proxy;
	pid_t pid = fork();

	CHECK(pid >= 0);
	if (pid == 0) {
		while (true) {
			int fd = open_proxy(0);

			if (fd >= 0)
				close(fd);
		}
	}

	for (int i = 0; i < 50; i++) {
		CHECK_OK(attach_mtd(chip_mtd(), &proxy));
		CHECK_EQ(proxy, 0);
		do {
			ret = detach_proxy(proxy);
		} while (ret == -EBUSY);
		CHECK_OK(ret);
	}
	stop_process(pid, SIGKILL);
}

static void test_testd(void)
{
	int fd;
	int ret;
	int status;
	pid_t pid;
	char data[2 * CHIP_PAGE_SIZE];
	char buf[2 * CHIP_PAGE_SIZE];
	char path[64];

	snprintf(path, sizeof(path), "/dev/ufedm_proxy%u", attach_chip());
	pid = fork();
	CHECK(pid >= 0);
	if (pid == 0) {
		if (!freopen("/dev/null", "w", stdout))
			_exit(1);
		execl("/bin/testd", "testd", path, NULL);
		_exit(1);
	}

	fd = open_mtd(upper_mtd(), O_RDWR);
	CHECK_OK(fd);

	/* Wait until it answers */
	for (int i = 0; i < 50; i++) {
		ret = mtd_read_at(fd, 0, buf, CHIP_PAGE_SIZE);
		if (ret == 0)
			ret = mtd_is_bad(fd, 6);
		if (ret == 0)
			break;
		usleep(100000);
	}
	CHECK_EQ(ret, 0);

	for (size_t i = 0; i < sizeof(data); i++)
		data[i] = i * 7 + i / CHIP_PAGE_SIZE;
	CHECK_OK(mtd_write_at(fd, 2 * CHIP_BLOCK_SIZE, data, sizeof(data)));
	CHECK_OK(mtd_read_at(fd, 2 * CHIP_BLOCK_SIZE, buf, sizeof(buf)));
	CHECK(memcmp(data, buf, sizeof(data)) == 0);

	CHECK_OK(mtd_mark_bad(fd, 6));
	CHECK_EQ(mtd_is_bad(fd, 6), 1);

	kill(pid, SIGINT);
	CHECK_EQ(waitpid(pid, &status, 0), pid);
	CHECK(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

const struct test g_tests[] = {
    {"load_unload", test_load_unload, false},
    {"attach_detach", test_attach_detach, false},
    {"attach_errors", test_attach_errors, false},
    {"attach_duplicate", test_attach_duplicate, false},
    {"attach_upper_mtd", test_attach_upper_mtd, false},
    {"attach_master", test_attach_master, false},
    {"backing_index", test_backing_index, true},
    {"partitions", test_partitions, true},
    {"read_only_partition", test_read_only_partition, true},
    {"virtual_geometry", test_virtual_geometry, true},
    {"busy", test_busy, false},
    {"page_io", test_page_io, false},
    {"page_io_errors", test_page_io_errors, false},
    {"erase_approval", test_erase_approval, false},
    {"bad_blocks", test_bad_blocks, false},
    {"aux_without_answer", test_aux_without_answer, false},
    {"proxy_erase", test_proxy_erase, false},
    {"eventfd_leak", test_eventfd_leak, false},
    {"memory_leak", test_memory_leak, true},
    {"open_detach_race", test_open_detach_race, false},
    {"testd", test_testd, false},
};

const size_t g_tests_count = sizeof(g_tests) / sizeof(g_tests[0]);
