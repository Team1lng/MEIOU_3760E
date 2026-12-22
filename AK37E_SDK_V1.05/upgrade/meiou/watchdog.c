/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "upgrade.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/watchdog.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#ifdef MEIOU_UPGRADE_TEST
#include <limits.h>
#include <stdlib.h>
#include <sys/file.h>

static const char *watchdog_test_root;

static int test_watchdog_path(char *path, size_t size, const char *name)
{
	int length = snprintf(path, size, "%s/%s", watchdog_test_root, name);
	if (length < 0 || (size_t)length >= size) {
		errno = ENAMETOOLONG;
		return -1;
	}
	return 0;
}

static int test_watchdog_fault(const char *operation)
{
	const char *fault = getenv("MEIOU_UPGRADE_TEST_WATCHDOG_FAIL");
	if (fault && !strcmp(fault, operation)) {
		errno = EIO;
		return 1;
	}
	return 0;
}

static int test_watchdog_write(const char *name, const char *text, int append)
{
	char path[PATH_MAX];
	int descriptor, result = 0;
	ssize_t written;
	if (test_watchdog_path(path, sizeof(path), name) < 0)
		return -1;
	descriptor = open(path, O_WRONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK |
	                  (append ? O_APPEND | O_CREAT : O_TRUNC), 0600);
	if (descriptor < 0)
		return -1;
	do {
		written = write(descriptor, text, strlen(text));
	} while (written < 0 && errno == EINTR);
	if (written < 0 || (size_t)written != strlen(text))
		result = -1;
	if (close(descriptor) < 0)
		result = -1;
	return result;
}

static int test_watchdog_trace(const char *text)
{
	return test_watchdog_write("operations.log", text, 1);
}
#endif

static int watchdog_open_device(void)
{
	const char *path = "/dev/watchdog";
	int descriptor;
	struct stat identity;
#ifdef MEIOU_UPGRADE_TEST
	char fake_path[PATH_MAX];
	watchdog_test_root = getenv("MEIOU_UPGRADE_TEST_ROOT");
	if (!watchdog_test_root || watchdog_test_root[0] != '/')
		return upgrade_error("MEIOU_UPGRADE_TEST_ROOT must be set for the test watchdog");
	if (test_watchdog_path(fake_path, sizeof(fake_path), "watchdog") < 0 || test_watchdog_fault("open"))
		return -1;
	path = fake_path;
#endif
	/* O_NONBLOCK also prevents a malformed FIFO path from hanging preflight.
	 * The real ak_top_wdt open is exclusive and starts its timer immediately. */
	descriptor = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
	if (descriptor < 0)
		return -1;
	if (fstat(descriptor, &identity) < 0)
		goto invalid;
#ifdef MEIOU_UPGRADE_TEST
	if (!S_ISREG(identity.st_mode)) {
#else
	if (!S_ISCHR(identity.st_mode)) {
#endif
		errno = EINVAL;
		goto invalid;
	}
#ifdef MEIOU_UPGRADE_TEST
	if (flock(descriptor, LOCK_EX | LOCK_NB) < 0)
		goto invalid;
	if (test_watchdog_trace("watchdog-open\n") < 0 ||
	    test_watchdog_write("watchdog.state", "running\n", 0) < 0)
		goto invalid;
#endif
	return descriptor;
invalid:
	{
		int saved = errno;
		close(descriptor);
		errno = saved;
		return -1;
	}
}

static int watchdog_ioctl_device(int descriptor, unsigned long request, void *argument)
{
#ifdef MEIOU_UPGRADE_TEST
	(void)descriptor;
	if (request == WDIOC_GETSUPPORT) {
		char path[PATH_MAX];
		struct stat status;
		struct watchdog_info *info = argument;
		int source, result = 0;
		if (test_watchdog_trace("watchdog-support\n") < 0 || test_watchdog_fault("support"))
			return -1;
		if (test_watchdog_path(path, sizeof(path), "watchdog.info") < 0)
			return -1;
		source = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
		if (source < 0)
			return -1;
		if (fstat(source, &status) < 0 || !S_ISREG(status.st_mode) ||
		    status.st_size < 1 || status.st_size > (off_t)sizeof(info->identity)) {
			result = -1;
		} else {
			memset(info, 0, sizeof(*info));
			info->options = WDIOF_SETTIMEOUT;
			if (upgrade_pread_exact(source, info->identity, (size_t)status.st_size, 0) < 0 ||
			    info->identity[status.st_size - 1] != '\n')
				result = -1;
			else
				info->identity[status.st_size - 1] = '\0';
		}
		if (close(source) < 0)
			result = -1;
		if (result)
			errno = EINVAL;
		return result;
	}
	if (request == WDIOC_SETTIMEOUT) {
		if (*(int *)argument != -1) {
			errno = EINVAL;
			return -1;
		}
		if (test_watchdog_trace("watchdog-off\n") < 0 || test_watchdog_fault("disable"))
			return -1;
		return test_watchdog_write("watchdog.state", "stopped\n", 0);
	}
	errno = ENOTTY;
	return -1;
#else
	return ioctl(descriptor, request, argument);
#endif
}

static int watchdog_close_device(int descriptor)
{
	int result = 0;
#ifdef MEIOU_UPGRADE_TEST
	if (test_watchdog_trace("watchdog-close\n") < 0)
		result = -1;
#endif
	if (close(descriptor) < 0)
		result = -1;
#ifdef MEIOU_UPGRADE_TEST
	if (test_watchdog_fault("close"))
		result = -1;
#endif
	return result;
}

int upgrade_watchdog_off(void)
{
	struct watchdog_info info;
	int timeout = -1;
	int result = -1;
	int descriptor = watchdog_open_device();
	if (descriptor < 0)
		return upgrade_error("cannot acquire watchdog exclusively: %s", strerror(errno));
	memset(&info, 0, sizeof(info));
	if (watchdog_ioctl_device(descriptor, WDIOC_GETSUPPORT, &info) < 0) {
		upgrade_error("watchdog support query failed: %s", strerror(errno));
		goto finish;
	}
	if (strncmp((const char *)info.identity, "ANYKA ak Watchdog", sizeof(info.identity))) {
		upgrade_error("unsupported watchdog identity; refusing vendor disable ioctl");
		goto finish;
	}
	/* ak_top_wdt.c implements -1 as disable, also clearing nowayout and in_write.
	 * Do not send this nonstandard request to an unidentified watchdog driver. */
	if (watchdog_ioctl_device(descriptor, WDIOC_SETTIMEOUT, &timeout) < 0) {
		upgrade_error("watchdog disable failed: %s", strerror(errno));
		goto finish;
	}
	result = 0;
finish:
	if (watchdog_close_device(descriptor) < 0) {
		upgrade_error("watchdog close failed: %s", strerror(errno));
		result = -1;
	}
	return result;
}
