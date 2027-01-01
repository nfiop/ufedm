/*
 * SPDX-License-Identifier: GPL-2.0-only
 * Copyright (c) 2026 Liav A
 */

/* This program is the init process of a VM. It runs all tests, prints the
 * results to the console and turns off the VM. See run-ktests.sh, which
 * builds the VM and looks for the last line.
 */

#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>

#include "ktest.h"

#define TEST_TIMEOUT_SECONDS 60
#define MAX_PROXIES 16

static char kernel_log[256 * 1024];
static size_t kernel_log_len;

/* Set if modules can't be unloaded, so more tests can't run */
static bool stop;

static double now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

/* Keep the messages that were added since the last call */
static void read_kernel_log(int fd)
{
	ssize_t len;
	char *text;
	char record[8192];

	kernel_log_len = 0;
	while (true) {
		len = read(fd, record, sizeof(record) - 1);
		if (len < 0) {
			/* Old messages were overwritten, continue */
			if (errno == EPIPE)
				continue;
			break;
		}
		record[len] = '\0';

		/* Remove the prefix with the level and time */
		text = strchr(record, ';');
		text = text ? text + 1 : record;
		len = strcspn(text, "\n");
		text[len++] = '\n';
		if (kernel_log_len + len < sizeof(kernel_log)) {
			memcpy(kernel_log + kernel_log_len, text, len);
			kernel_log_len += len;
		}
	}
	kernel_log[kernel_log_len] = '\0';
}

static const char *find_kernel_problem(void)
{
	static const char *const problems[] = {"BUG", "WARNING:", "Oops",
	    "Call Trace", "general protection fault", "KASAN", "UBSAN",
	    "refcount_t:", "blocked for more than"};

	for (size_t i = 0; i < sizeof(problems) / sizeof(problems[0]); i++)
		if (strstr(kernel_log, problems[i]))
			return problems[i];
	return NULL;
}

static int load_module_list(const char *path)
{
	FILE *f;
	int ret = 0;
	char name[128];

	f = fopen(path, "re");
	if (!f)
		return -errno;
	while (ret == 0 && fgets(name, sizeof(name), f)) {
		name[strcspn(name, "\n")] = '\0';
		ret = load_module(name, "");
		if (ret < 0)
			printf("Failed to load %s: %s\n", name, strerror(-ret));
	}
	fclose(f);
	return ret;
}

/* Returns false if something is still in use, which means that the module
 * leaked a reference.
 */
static bool clean_up(void)
{
	int ret;
	bool clean = true;
	static const char *const modules[] = {
	    "ufedm", "nandsim", "cmdlinepart"};

	for (u32 i = 0; i < MAX_PROXIES; i++) {
		ret = detach_proxy(i);
		if (ret < 0 && ret != -ENODEV && ret != -ENOENT) {
			printf("  failed to detach proxy %u after the test: "
			       "%s\n",
			    i, strerror(-ret));
			clean = false;
		}
	}

	for (size_t i = 0; i < sizeof(modules) / sizeof(modules[0]); i++) {
		ret = unload_module(modules[i]);
		/* ENOENT means that it isn't loaded */
		if (ret < 0 && ret != -ENOENT) {
			printf("  failed to unload %s after the test: %s\n",
			    modules[i], strerror(-ret));
			clean = false;
		}
	}

	return clean;
}

static int run_in_process(const struct test *test)
{
	int ret;
	int status;
	pid_t pid;
	double deadline;

	pid = fork();
	if (pid < 0)
		return TEST_EXIT_FAIL;
	if (pid == 0) {
		setpgid(0, 0);
		test->run();
		_exit(TEST_EXIT_PASS);
	}
	setpgid(pid, pid);

	deadline = now() + TEST_TIMEOUT_SECONDS;
	while ((ret = waitpid(pid, &status, WNOHANG)) == 0) {
		if (now() > deadline) {
			printf("  timed out\n");
			break;
		}
		usleep(5000);
	}

	/* Kill everything that the test started, and wait for it. We are the
	 * init process, so these are our children now.
	 */
	kill(-pid, SIGKILL);
	deadline = now() + 10;
	while (waitpid(-1, ret == 0 ? &status : NULL, WNOHANG) >= 0) {
		if (now() > deadline) {
			printf("  a process is stuck in the kernel\n");
			return TEST_EXIT_FAIL;
		}
		usleep(1000);
	}

	if (ret <= 0)
		return TEST_EXIT_FAIL;
	if (!WIFEXITED(status)) {
		printf("  killed by signal %d\n", WTERMSIG(status));
		return TEST_EXIT_FAIL;
	}
	return WEXITSTATUS(status);
}

static int run_test(const struct test *test, int kmsg_fd)
{
	int ret;
	int result;
	double start = now();
	const char *problem;

	read_kernel_log(kmsg_fd);

	ret = load_module("ufedm", "");
	if (ret == 0 && !test->without_nandsim)
		ret = load_nandsim();
	if (ret < 0) {
		printf("  failed to load modules: %s\n", strerror(-ret));
		result = TEST_EXIT_FAIL;
	} else {
		result = run_in_process(test);
	}

	if (!clean_up()) {
		result = TEST_EXIT_FAIL;
		stop = true;
	}

	read_kernel_log(kmsg_fd);
	problem = find_kernel_problem();
	if (problem) {
		printf("  found \"%s\" in the kernel log\n", problem);
		result = TEST_EXIT_FAIL;
	}

	if (result != TEST_EXIT_PASS && result != TEST_EXIT_SKIP)
		result = TEST_EXIT_FAIL;
	printf("%s %s (%.1f s)\n",
	    result == TEST_EXIT_PASS   ? "PASS"
	    : result == TEST_EXIT_SKIP ? "SKIP"
				       : "FAIL",
	    test->name, now() - start);
	if (result == TEST_EXIT_FAIL)
		printf("--- kernel log of %s\n%s---\n", test->name, kernel_log);
	return result;
}

static void run_all_tests(void)
{
	int ret;
	int kmsg_fd;
	int passed = 0;
	int failed = 0;
	int skipped = 0;
	/* Comes from the kernel command line */
	const char *filter = getenv("KTEST_FILTER");

	kmsg_fd = open("/dev/kmsg", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
	if (kmsg_fd < 0) {
		printf("Failed to open the kernel log: %s\n", strerror(errno));
		return;
	}

	ret = load_module_list("/modules/dependencies");
	if (ret < 0) {
		printf("Failed to load dependencies: %s\n", strerror(-ret));
		return;
	}

	for (size_t i = 0; i < g_tests_count && !stop; i++) {
		if (filter && !strstr(g_tests[i].name, filter))
			continue;

		switch (run_test(&g_tests[i], kmsg_fd)) {
		case TEST_EXIT_PASS:
			passed++;
			break;
		case TEST_EXIT_SKIP:
			skipped++;
			break;
		default:
			failed++;
			break;
		}
	}

	if (stop)
		printf("\nStopped, because the modules are still in use\n");
	printf("\n%d passed, %d failed, %d skipped\n", passed, failed, skipped);
	if (failed == 0 && passed > 0)
		printf("KTESTS SUCCEEDED\n");
	else
		printf("KTESTS FAILED\n");
}

int main(void)
{
	if (getpid() != 1) {
		fprintf(stderr, "This should run in a VM, use run-ktests.sh\n");
		return 1;
	}

	/* Otherwise a message is printed again by each forked process */
	setvbuf(stdout, NULL, _IONBF, 0);

	/* The firmware doesn't end its last line */
	printf("\n");

	mkdir("/dev", 0755);
	mkdir("/proc", 0755);
	mkdir("/sys", 0755);
	if (mount("devtmpfs", "/dev", "devtmpfs", 0, NULL) < 0 ||
	    mount("proc", "/proc", "proc", 0, NULL) < 0 ||
	    mount("sysfs", "/sys", "sysfs", 0, NULL) < 0)
		printf("Failed to mount: %s\n", strerror(errno));
	else
		run_all_tests();

	sync();
	reboot(RB_POWER_OFF);
	return 1;
}
