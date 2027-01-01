/*
 * SPDX-License-Identifier: GPL-2.0-only
 * Copyright (c) 2026 Liav A
 */

#ifndef __PROXY_CTL_DEVICE__
#define __PROXY_CTL_DEVICE__

#include "linux-proxy-mtd/proxy_ctl_aux.h"

int proxy_ctl_device_create(void);

void proxy_ctl_device_create_destroy(void);

#endif
