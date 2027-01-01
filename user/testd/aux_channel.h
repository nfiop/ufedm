/*
 * SPDX-License-Identifier: GPL-2.0-only
 * Copyright (c) 2026 Liav A
 */

#ifndef __TESTD_AUX_CHANNEL_H
#define __TESTD_AUX_CHANNEL_H

/**
 * @brief Start a thread that answers bad block requests of a proxy device
 *
 * The bad block table is kept in memory only. All blocks are good at first.
 *
 * @param proxy_fd an open file descriptor of the proxy device
 * @param verbose print each event if not 0
 * @return 0 if successful, otherwise a negative error
 */
int aux_channel_start(int proxy_fd, int verbose);
void aux_channel_stop(void);

#endif
