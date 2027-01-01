/*
 * SPDX-License-Identifier: GPL-2.0-only
 * Copyright (c) 2026 Liav A
 */

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <unistd.h>

/* Imported from libufedm-dev */
#include "linux-proxy-mtd/proxy_ctl_ioctl.h"
#include "ufedm_proxy_dev.h"

int main(int argc, char **argv)
{
	struct proxy_mtd_attach_desc attach_desc;
	int fd = open("/dev/ufedm_proxyctl", O_RDWR);
	if (fd < 0) {
		return 1;
	}

	attach_desc.backing_mtd_index = 0;
	if (ioctl(fd, PROXY_CTL_IOC_CREATE_MTD, &attach_desc) < 0) {
		perror("ioctl");
		return 1;
	}

	printf("Attached to /dev/mtd0 via /dev/ufedm_proxyctl\n");
	return 0;
}
