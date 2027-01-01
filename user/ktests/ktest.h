/*
 * SPDX-License-Identifier: GPL-2.0-only
 * Copyright (c) 2026 Liav A
 */

#ifndef __KTEST_H
#define __KTEST_H

#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
#include <unistd.h>

/* Imported from libufedm-dev */
#include "linux-proxy-mtd/defs.h"
#include "linux-proxy-mtd/proxy_ioctl_types.h"

/* The simulated chip, see load_nandsim() */
#define CHIP_PAGE_SIZE 2048
#define CHIP_OOB_SIZE 64
#define CHIP_PAGES_PER_BLOCK 64
#define CHIP_BLOCK_SIZE (CHIP_PAGE_SIZE * CHIP_PAGES_PER_BLOCK)
#define CHIP_BLOCKS 2048
#define CHIP_BAD_BLOCK 5

#define CHIP_NAME "NAND 256MiB 1,8V 8-bit"
#define NANDSIM_PARTITION_NAME "NAND simulator partition 0"
#define UPPER_MTD_NAME "upper-mtd"

#define TEST_EXIT_PASS 0
#define TEST_EXIT_FAIL 1
#define TEST_EXIT_SKIP 77

struct test {
	const char *name;

	/* Runs in its own process, and returns only if the test passed */
	void (*run)(void);

	/* Don't load nandsim before this test */
	bool without_nandsim;
};

extern const struct test g_tests[];
extern const size_t g_tests_count;

/* A failed check ends the process of the test */
#define FAIL(...)                                                              \
	do {                                                                   \
		printf("  %s:%d: ", __FILE_NAME__, __LINE__);                  \
		printf(__VA_ARGS__);                                           \
		printf("\n");                                                  \
		_exit(TEST_EXIT_FAIL);                                         \
	} while (0)

#define SKIP(...)                                                              \
	do {                                                                   \
		printf("  ");                                                  \
		printf(__VA_ARGS__);                                           \
		printf("\n");                                                  \
		_exit(TEST_EXIT_SKIP);                                         \
	} while (0)

#define CHECK(__cond)                                                          \
	do {                                                                   \
		if (!(__cond))                                                 \
			FAIL("check failed: %s", #__cond);                     \
	} while (0)

#define CHECK_EQ(__expr, __expected)                                           \
	do {                                                                   \
		long long __got = (__expr);                                    \
		long long __want = (__expected);                               \
		if (__got != __want)                                           \
			FAIL("%s is %lld, expected %lld", #__expr, __got,      \
			    __want);                                           \
	} while (0)

/* These are for functions that return 0 or a negative errno number */
#define CHECK_OK(__expr)                                                       \
	do {                                                                   \
		int __rc = (__expr);                                           \
		if (__rc < 0)                                                  \
			FAIL("%s failed: %s", #__expr, strerror(-__rc));       \
	} while (0)

#define CHECK_FAILS(__expr, __errno)                                           \
	do {                                                                   \
		int __rc = (__expr);                                           \
		if (__rc != -(__errno))                                        \
			FAIL("%s gave \"%s\", expected \"%s\"", #__expr,       \
			    __rc < 0 ? strerror(-__rc) : "success",            \
			    strerror(__errno));                                \
	} while (0)

/* Modules */
int load_module(const char *name, const char *params);
int unload_module(const char *name);
bool has_module(const char *name);
int load_nandsim(void);

/* Return the index of an MTD with this name, or -ENOENT. If there are several
 * such MTDs then `nth` chooses between them, starting from 0.
 */
int find_mtd(const char *name, int nth);

/* Proxy ctl device */
int attach_mtd(int mtd_index, u32 *proxy_index);
int attach_mtd_with_ctl(int ctl_fd, int mtd_index);
int attach_virtual(u32 page_size, u32 oob_size, u32 pages_per_block, u32 blocks,
    u32 bits_per_cell, u32 *proxy_index);
int detach_proxy(u32 proxy_index);

/* These return a file descriptor, or a negative errno number */
int open_ctl(void);
int open_proxy(u32 proxy_index);
int open_mtd(int mtd_index, int flags);

/* Proxy device */
int proxy_get_info(int proxy_fd, struct proxy_mtd_info *info);
int proxy_erase(int proxy_fd, u64 offset, u64 length);
int proxy_write(int proxy_fd, u64 offset, const void *buf, u32 len);
int proxy_read(int proxy_fd, u64 offset, void *buf, u32 len);

/* MTD character device. A short read or write is reported as EIO. */
int mtd_read_at(int fd, off_t offset, void *buf, size_t len);
int mtd_write_at(int fd, off_t offset, const void *buf, size_t len);
int mtd_erase_blocks(int fd, u32 block, u32 count);
int mtd_is_bad(int fd, u32 block);
int mtd_mark_bad(int fd, u32 block);

/* A process that acts like ufedmd, but without error correction */
struct fake_daemon_options {
	/* Answer page I/O with this error, 0 for success */
	int io_errno;

	/* Answer requests of the auxiliary channel with this error */
	int aux_errno;

	/* Refuse to erase this block, -1 for approving everything */
	int refused_block;
};

/* Returns when the daemon is ready. It is killed when the test ends. */
pid_t start_fake_daemon(int proxy_fd, const struct fake_daemon_options *opts);
void stop_process(pid_t pid, int signal);

/* In KiB, after dropping caches */
long available_memory(void);

#endif
