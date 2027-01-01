/*
 * SPDX-License-Identifier: GPL-2.0-only
 * Copyright (c) 2026 Liav A
 */

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>

/* Imported from libufedm-dev */
#include "linux-proxy-mtd/proxy_ctl_aux.h"
#include "linux-proxy-mtd/proxy_ioctl.h"

#include "aux_channel.h"

#define PROXY_CTL_PATH "/dev/ufedm_proxyctl"

static struct {
	int fd;
	int verbose;
	u32 proxy_index;
	struct proxy_mtd_info info;
	bool *bad_blocks;

	pthread_t thread;
	atomic_bool stop;
} aux;

static void handle_event(
    const struct proxy_ctl_event *event, struct proxy_ctl_user_reply *reply)
{
	u64 block = event->arg / aux.info.flash_erase_sector_size;

	memset(reply, 0, sizeof(*reply));
	reply->seq_num = event->seq_num;
	reply->proxy_index = event->proxy_index;

	/* The channel is shared by all proxy devices, we only know ours */
	if (event->proxy_index != aux.proxy_index) {
		reply->positive_errno = ENODEV;
		return;
	}

	if (block >= aux.info.flash_sectors_cnt) {
		reply->positive_errno = EINVAL;
		return;
	}

	switch (event->type) {
	case PROXY_CTL_EVENT_TYPE_IS_BLOCK_BAD:
		reply->result = aux.bad_blocks[block];
		break;
	case PROXY_CTL_EVENT_TYPE_MARK_BLOCK_BAD:
		aux.bad_blocks[block] = true;
		break;
	default:
		reply->positive_errno = EOPNOTSUPP;
		break;
	}

	if (aux.verbose)
		fprintf(stderr,
		    "aux: event type %u, block %llu: errno %u, result %llu\n",
		    event->type, (unsigned long long)block,
		    reply->positive_errno, (unsigned long long)reply->result);
}

static void *aux_channel_thread(void *arg)
{
	struct proxy_ctl_event event;
	struct proxy_ctl_user_reply reply;
	struct pollfd pfd = {.fd = aux.fd, .events = POLLIN};

	(void)arg;

	while (!atomic_load(&aux.stop)) {
		/* Wake up from time to time to check if we should stop */
		if (poll(&pfd, 1, 100) <= 0)
			continue;

		if (read(aux.fd, &event, sizeof(event)) != sizeof(event)) {
			/* The event could have timed out after the poll */
			if (errno == EAGAIN || errno == EINTR)
				continue;
			perror("aux: read");
			break;
		}

		handle_event(&event, &reply);

		/* ENOENT means that the event timed out meanwhile */
		if (write(aux.fd, &reply, sizeof(reply)) < 0 && errno != ENOENT)
			perror("aux: write");
	}

	return NULL;
}

int aux_channel_start(int proxy_fd, int verbose)
{
	int ret;
	struct stat st;

	if (fstat(proxy_fd, &st) < 0)
		return -errno;
	if (ioctl(proxy_fd, PROXY_IOC_GET_MTD_INFO, &aux.info) < 0)
		return -errno;

	aux.verbose = verbose;
	aux.proxy_index = minor(st.st_rdev);
	aux.bad_blocks = calloc(aux.info.flash_sectors_cnt, sizeof(bool));
	if (!aux.bad_blocks)
		return -ENOMEM;

	aux.fd = open(PROXY_CTL_PATH, O_RDWR | O_NONBLOCK | O_CLOEXEC);
	if (aux.fd < 0) {
		ret = -errno;
		goto free_bad_blocks;
	}

	atomic_store(&aux.stop, false);
	ret = -pthread_create(&aux.thread, NULL, aux_channel_thread, NULL);
	if (ret != 0)
		goto close_fd;

	return 0;

close_fd:
	close(aux.fd);
free_bad_blocks:
	free(aux.bad_blocks);
	return ret;
}

void aux_channel_stop(void)
{
	atomic_store(&aux.stop, true);
	pthread_join(aux.thread, NULL);
	close(aux.fd);
	free(aux.bad_blocks);
}
