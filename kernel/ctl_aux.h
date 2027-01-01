/*
 * SPDX-License-Identifier: GPL-2.0-only
 * Copyright (c) 2026 Liav A
 */

#ifndef __PROXY_CTL_AUX__
#define __PROXY_CTL_AUX__

#include <linux/fs.h>
#include <linux/poll.h>
#include <linux/types.h>

/* Imported from libufedm-dev */
#include "linux-proxy-mtd/proxy_ctl_aux.h"

/**
 * @brief Send an event to userspace and wait for its reply
 *
 * @param proxy_index index of the proxy device that the event is about
 * @param type type of the event
 * @param arg argument of the event, depends on its type
 * @param result set to the result in the reply, only if successful
 * @return 0 if successful, otherwise a negative error: -ENOTCONN if nobody
 *         listens, -ETIMEDOUT if there was no reply in time, or the error
 *         that userspace replied with.
 */
int proxy_ctl_aux_request(
    u32 proxy_index, enum proxy_ctl_event_type type, u64 arg, u64 *result);

/* To be called from the proxy ctl device */
void proxy_ctl_aux_connect(void);
void proxy_ctl_aux_disconnect(void);
ssize_t proxy_ctl_aux_read(
    struct file *filp, char __user *buf, size_t count, loff_t *ppos);
ssize_t proxy_ctl_aux_write(
    struct file *filp, const char __user *buf, size_t count, loff_t *ppos);
__poll_t proxy_ctl_aux_poll(struct file *filp, poll_table *wait);

#endif
