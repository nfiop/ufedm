/*
 * SPDX-License-Identifier: GPL-2.0-only
 * Copyright (c) 2026 Liav A
 */

#include <asm-generic/errno.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

/* Imported from libufedm-dev */
#include "linux-proxy-mtd/proxy_ioctl.h"
#include "linux-proxy-mtd/shared_mem.h"
#include "ufedm_proxy_dev.h"

#include "aux_channel.h"

extern int ecc_sw_hamming_calculate(const unsigned char *buf,
    unsigned int step_size, unsigned char *code, bool sm_order);
extern int ecc_sw_hamming_correct(unsigned char *buf, unsigned char *read_ecc,
    unsigned char *calc_ecc, unsigned int step_size, bool sm_order);

struct program_params {
	int verbose;
	bool timeout;
	bool exit_on_error;
	bool exit_on_nack;
	unsigned int nack_reads_errno;
	unsigned int nack_writes_errno;
	bool inject_read_errors;
	bool inject_write_errors;
	char *path;
};

static struct program_params prog_params;
static atomic_bool stop = false;
static struct proxy_device_queue_state queues[PROXY_MAX_QUEUES_COUNT];
static struct proxy_device_state state;

static struct option long_options[] = {{"help", no_argument, 0, 'h'},
    {"verbose", no_argument, 0, 'v'}, {"timeout", no_argument, 0, 't'},
    {"exit-on-error", no_argument, 0, 'E'},
    {"exit-on-nack", no_argument, 0, 'e'},
    {"nack-writes", required_argument, 0, 'W'},
    {"nack-reads", required_argument, 0, 'R'},
    {"inject-read-errors", no_argument, 0, 'I'},
    {"inject-write-errors", no_argument, 0, 'w'}, {0, 0, 0, 0}};

#define ANSWER_NACK_WITH_RC(rc)                                                \
	do {                                                                   \
		if (prog_params.exit_on_nack)                                  \
			context_res->had_fatal_stop = true;                    \
		return ANSWER_NACK;                                            \
	} while (0)

#define VLOG(level, out, fmt, ...)                                             \
	do {                                                                   \
		if (prog_params.verbose >= (level))                            \
			fprintf((out), fmt, ##__VA_ARGS__);                    \
	} while (0)
#define VHEXDUMP(level, out, buf, len)                                         \
	do {                                                                   \
		if (prog_params.verbose >= (level))                            \
			hexdump((out), buf, len);                              \
	} while (0)

static void sigint_handler(int sig)
{
	(void)sig;
	atomic_store(&stop, true);
}

static void print_help(const char *prog)
{
	printf("Usage: %s [options] <file>\n\n", prog);

	printf("Options:\n");
	printf("  -h, --help                     Show help.\n");
	printf("  -v, --verbose                  Increase verbose output "
	       "level.\n");
	printf("  -t, --timeout                  Don't answer with ioctls at "
	       "all.\n");
	printf("  -e, --exit-on-nack             Exit on first real NACK.\n");
	printf("  -E, --exit-on-error            Exit on first error.\n");
	printf("  -W, --nack-writes <errno>      Answer with NACKs with a "
	       "specific errno for write requests.\n");
	printf("  -R, --nack-reads <errno>      Answer with NACKs with a "
	       "specific errno for read requests.\n");
}

void hexdump(FILE *out, const void *buf, size_t len)
{
	const unsigned char *p = buf;
	size_t i, j;

	for (i = 0; i < len; i += 16) {
		fprintf(out, "%08zx  ", i);

		/* Hex bytes */
		for (j = 0; j < 16; j++) {
			if (i + j < len)
				fprintf(out, "%02x ", p[i + j]);
			else
				fprintf(out, "   ");

			if (j == 7)
				fprintf(out, " ");
		}

		fprintf(out, " |");

		/* ASCII representation */
		for (j = 0; j < 16 && i + j < len; j++) {
			unsigned char c = p[i + j];

			fputc(isprint(c) ? c : '.', out);
		}

		fprintf(out, "|\n");
	}
}

static void fatal_stop_callback(uint64_t tid, int err)
{
	VLOG(2, stderr, "Fatal error, TID %zu, error: %d, %s\n", (size_t)tid,
	    err, strerror(err));
	atomic_store(&stop, true);
}

static bool verify_has_enough_oob_storage_for_hamming_ecc(
    size_t data_len, size_t ooblen)
{
	return (data_len / 256) <= (ooblen / 3);
}

static transform_answer_t hamming_write_process(const struct shm_slot_hdr *hdr,
    u8 *raw_page_buf, struct transform_context_results *context_res, void *priv)
{
	int ret;
	size_t ecc_step_idx;
	size_t oob_size = state.mtd_info.flash_oob_size;
	size_t oob_offset = state.mtd_info.flash_page_size - oob_size;

	/* Unused */
	(void)priv;

	// Get to the OOB region + 2 bytes offset of bad block marker.
	u8 *eccbuf = ((u8 *)raw_page_buf) + (oob_offset) + 2;
	u8 *databuf = (u8 *)raw_page_buf;

	/* We always answer with a whole page. If there's no data in the
	 * request then the data buffer has leftovers of a previous request,
	 * which we must not write to the flash.
	 */
	if (hdr->datalen == 0) {
		context_res->positive_errno_rc = EOPNOTSUPP;
		ANSWER_NACK_WITH_RC(-EOPNOTSUPP);
	}

	if (!verify_has_enough_oob_storage_for_hamming_ecc(
		oob_offset, oob_size - 2)) {
		ANSWER_NACK_WITH_RC(-EOPNOTSUPP);
	}

	/* The OOB buffer might have leftovers as well, so clear all of it.
	 * This also sets the bad block marker (first two bytes) to 0xFF.
	 */
	// FIXME: Do we actually want to mark it on **EVERY** page?
	memset(raw_page_buf + oob_offset, 0xFF, oob_size);

	unsigned char ecccalc[3];
	/* Cover the whole page, even if the request is shorter than that. The
	 * kernel already filled the rest of the data buffer.
	 */
	for (ecc_step_idx = 0; ecc_step_idx < oob_offset / 256;
	    ecc_step_idx++) {
		ret = ecc_sw_hamming_calculate(databuf, 256, ecccalc, false);
		if (ret < 0) {
			ANSWER_NACK_WITH_RC(ret);
		}
		memcpy(eccbuf, ecccalc, 3);

		VLOG(2, stderr, "%s: Data dump:\n", __func__);
		VHEXDUMP(2, stderr, databuf, 256);
		VLOG(2, stderr, "%s: calculated ECC is:\n", __func__);
		VHEXDUMP(2, stderr, ecccalc, 3);
		eccbuf += 3;
		databuf += 256;
	}

	VLOG(2, stderr, "%s: returned data length - %zu, oob length - %zu\n",
	    __func__, oob_offset, oob_size);
	context_res->data_retlen = oob_offset;
	context_res->oob_retlen = oob_size;
	context_res->positive_errno_rc = 0;
	return ANSWER_ACK;
}

static transform_answer_t hamming_read_process(const struct shm_slot_hdr *hdr,
    u8 *raw_page_buf, struct transform_context_results *context_res, void *priv)
{
	int stat;
	size_t ecc_step_idx;
	size_t _remainder = 0;
	size_t oob_offset =
	    state.mtd_info.flash_page_size - state.mtd_info.flash_oob_size;

	/* Unused */
	(void)priv;

	// Get to the OOB region + 2 bytes offset of bad block marker.
	u8 *eccbuf = ((u8 *)raw_page_buf) + (oob_offset) + 2;
	u8 *databuf = (u8 *)raw_page_buf;

	if ((hdr->datalen % 256) != 0)
		_remainder = 1;

	if (!verify_has_enough_oob_storage_for_hamming_ecc(
		hdr->datalen + (_remainder * 256),
		state.mtd_info.flash_oob_size - 2)) {
		ANSWER_NACK_WITH_RC(-EOPNOTSUPP);
	}

	VLOG(3, stderr, "%s: Full page dump, data_len %u, oob_len: %u:\n",
	    __func__, hdr->datalen, hdr->ooblen);
	VLOG(3, stderr, "%s: MTD info - full page size %u, oob_len: %u:\n",
	    __func__, state.mtd_info.flash_page_size,
	    state.mtd_info.flash_oob_size);
	VHEXDUMP(3, stderr, databuf, hdr->datalen + hdr->ooblen);

	unsigned char ecccalc[3];
	for (ecc_step_idx = 0; ecc_step_idx < (hdr->datalen / 256) + _remainder;
	    ecc_step_idx++) {
		stat = ecc_sw_hamming_calculate(databuf, 256, ecccalc, false);
		if (stat < 0) {
			ANSWER_NACK_WITH_RC(stat);
		}
		stat = ecc_sw_hamming_correct(
		    databuf, eccbuf, ecccalc, 256, false);
		if (stat < 0) {
			VLOG(1, stderr,
			    "%s: uncorrectable ECC error, data dump:\n",
			    __func__);
			VHEXDUMP(1, stderr, databuf, 256);
			VLOG(1, stderr, "%s: calculated ECC is:\n", __func__);
			VHEXDUMP(1, stderr, ecccalc, 3);
			VLOG(1, stderr, "%s: stored ECC is:\n", __func__);
			VHEXDUMP(1, stderr, eccbuf, 3);
			ANSWER_NACK_WITH_RC(stat);
		}

		eccbuf += 3;
		databuf += 256;
	}

	VLOG(2, stderr, "%s: returned data length - %d, oob length - %d\n",
	    __func__, hdr->datalen, hdr->ooblen);
	context_res->data_retlen = hdr->datalen;
	context_res->oob_retlen = hdr->ooblen;
	context_res->positive_errno_rc = 0;
	return ANSWER_ACK;
}

static transform_answer_t dummy_read_nack_process(
    const struct shm_slot_hdr *hdr, u8 *raw_page_buf,
    struct transform_context_results *context_res, void *priv)
{
	/* Unused */
	(void)hdr;
	(void)raw_page_buf;
	(void)priv;
	context_res->positive_errno_rc = prog_params.nack_reads_errno;

	if (prog_params.timeout) {
		// FIXME: 3 seconds feel arbitrary, but should work for now...
		struct timespec ts;
		ts.tv_sec = 3;
		ts.tv_nsec = 0;
		nanosleep(&ts, NULL);
	}

	return ANSWER_NACK;
}

static transform_answer_t dummy_write_nack_process(
    const struct shm_slot_hdr *hdr, u8 *raw_page_buf,
    struct transform_context_results *context_res, void *priv)
{
	/* Unused */
	(void)hdr;
	(void)raw_page_buf;
	(void)priv;
	context_res->positive_errno_rc = prog_params.nack_writes_errno;

	if (prog_params.timeout) {
		// FIXME: 3 seconds feel arbitrary, but should work for now...
		struct timespec ts;
		ts.tv_sec = 3;
		ts.tv_nsec = 0;
		nanosleep(&ts, NULL);
	}

	return ANSWER_NACK;
}

static int create_queues(struct proxy_device_state *state)
{
	struct proxy_queue_func_ops func_ops = {
	    .fatal_stop = NULL,
	    .write = NULL,
	    .read = NULL,
	};

	func_ops.write = hamming_write_process;
	func_ops.read = hamming_read_process;

	if (prog_params.nack_writes_errno != 0) {
		func_ops.write = dummy_write_nack_process;
	}

	if (prog_params.nack_reads_errno != 0) {
		func_ops.read = dummy_read_nack_process;
	}

	if (prog_params.timeout) {
		func_ops.read = dummy_read_nack_process;
		func_ops.write = dummy_write_nack_process;
	}

	if (prog_params.exit_on_error) {
		func_ops.fatal_stop = fatal_stop_callback;
	}

	return proxy_device_initialize_queues(
	    state, queues, PROXY_MAX_QUEUES_COUNT, &func_ops, NULL, NULL, NULL);
}

static int parse_uint(const char *s, unsigned int *out)
{
	char *end;
	unsigned long val;

	errno = 0;
	val = strtoul(s, &end, 10);

	if (errno == ERANGE || val > UINT_MAX)
		return -1;

	if (end == s || *end != '\0')
		return -1;

	*out = (unsigned int)val;
	return 0;
}

void print_params()
{
	if (!prog_params.verbose)
		return;

	printf("Verbose enabled\n");

	printf("File: %s\n", prog_params.path);

	if (prog_params.nack_reads_errno != 0)
		printf("NACK read errno: %d (%s)\n",
		    prog_params.nack_reads_errno,
		    strerror(prog_params.nack_reads_errno));

	if (prog_params.nack_writes_errno != 0)
		printf("NACK write errno: %d (%s)\n",
		    prog_params.nack_writes_errno,
		    strerror(prog_params.nack_writes_errno));

	if (prog_params.timeout)
		printf("IOCTL responses disabled\n");

	if (prog_params.exit_on_error)
		printf("Exit on first error enabled\n");
}

int handle_params(int argc, char **argv)
{
	int opt;
	int failed_parsing_nack_reads_errno = 0;
	int failed_parsing_nack_writes_errno = 0;

	while ((opt = getopt_long(
		    argc, argv, "hvtDEeN:Iw", long_options, NULL)) != -1) {
		switch (opt) {
		case 'h':
			print_help(argv[0]);
			return EXIT_SUCCESS;

		case 'v':
			prog_params.verbose += 1;
			break;

		case 't':
			prog_params.timeout = 1;
			break;

		case 'E':
			prog_params.exit_on_error = 1;
			break;

		case 'e':
			prog_params.exit_on_nack = 1;
			break;

		case 'N':
			failed_parsing_nack_reads_errno =
			    parse_uint(optarg, &prog_params.nack_reads_errno);
			break;

		case 'W':
			failed_parsing_nack_writes_errno =
			    parse_uint(optarg, &prog_params.nack_writes_errno);
			break;

		default:
			print_help(argv[0]);
			return 1;
		}
	}

	/* Remaining argument is the file */
	if (optind >= argc) {
		fprintf(stderr, "Error: missing file argument\n\n");
		print_help(argv[0]);
		return 1;
	}

	prog_params.path = argv[optind];

	if (failed_parsing_nack_reads_errno < 0) {
		fprintf(stderr, "Failed parsing NACK reads errno");
		return 1;
	}

	if (failed_parsing_nack_writes_errno < 0) {
		fprintf(stderr, "Failed parsing NACK reads errno");
		return 1;
	}

	return 0;
}

static void destroy_queues(int max_idx)
{
	int i;
	for (i = 0; i < max_idx; i++) {
		proxy_device_destroy_queue_state(&queues[i]);
	}
}

int main(int argc, char **argv)
{
	int ret;
	int aux_ret;
	size_t initialized_queues_count;
	struct timespec ts;

	struct sigaction sa = {
	    .sa_handler = sigint_handler,
	};

	memset(&prog_params, 0, sizeof(prog_params));

	if (handle_params(argc, argv) != 0)
		return EXIT_FAILURE;

	print_params();

	sigemptyset(&sa.sa_mask);
	sa.sa_flags = 0;
	ret = sigaction(SIGINT, &sa, NULL);

	if (ret < 0) {
		perror("sigaction");
		goto exit;
	}

	ret = proxy_device_open(prog_params.path, &state);
	if (ret < 0) {
		VLOG(1, stderr, "Failed to open device: %s\n", strerror(-ret));
		goto exit;
	}

	ret = create_queues(&state);
	if (ret < 0)
		goto destroy_proxy_device_state;

	initialized_queues_count = ret;
	ret = 0;

	/* We can still do page I/O without this, for example if another
	 * program already uses the proxy ctl device.
	 */
	aux_ret = aux_channel_start(state.fd, prog_params.verbose);
	if (aux_ret < 0)
		fprintf(stderr,
		    "Can't answer bad block requests, failed to start the "
		    "auxiliary channel: %s\n",
		    strerror(-aux_ret));

	ts.tv_sec = 0;
	ts.tv_nsec = 100 * 1000 * 1000; // 100 ms
	while (!atomic_load(&stop)) {
		nanosleep(&ts, NULL);
	}

	if (aux_ret == 0)
		aux_channel_stop();

	destroy_queues(initialized_queues_count);

destroy_proxy_device_state:
	proxy_device_close(&state);
exit:
	return ret == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
