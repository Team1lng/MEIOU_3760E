/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "upgrade.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define STATUS_DESCRIPTOR 3

static int close_inherited_descriptors(void)
{
	DIR *directory = opendir("/proc/self/fd");
	int scan_descriptor;
	int result = 0;
	if (!directory)
		return upgrade_error("cannot enumerate inherited descriptors: %s", strerror(errno));
	scan_descriptor = dirfd(directory);
	for (;;) {
		struct dirent *entry;
		unsigned long descriptor;
		char *end;
		errno = 0;
		entry = readdir(directory);
		if (!entry) {
			if (errno)
				result = upgrade_error("cannot read inherited descriptors: %s", strerror(errno));
			break;
		}
		descriptor = strtoul(entry->d_name, &end, 10);
		if (errno || end == entry->d_name || *end || descriptor > INT_MAX ||
		    descriptor <= STATUS_DESCRIPTOR || (int)descriptor == scan_descriptor)
			continue;
		/* Linux releases the descriptor even when close returns EINTR: never
		 * retry and risk closing a subsequently reused descriptor number. */
		if (close((int)descriptor) < 0 && errno != EBADF) {
			result = upgrade_error("cannot close inherited descriptor %lu: %s", descriptor, strerror(errno));
			break;
		}
	}
	if (closedir(directory) < 0)
		result = upgrade_error("cannot close descriptor enumeration: %s", strerror(errno));
	return result;
}

static int report_outcome(unsigned char outcome)
{
	struct sigaction action;
	ssize_t written = -1;
	int result = 0;
	/* Change only the reporter after its worker has exited. A disconnected
	 * caller must produce a checked EPIPE, not terminate us with SIGPIPE. */
	memset(&action, 0, sizeof(action));
	action.sa_handler = SIG_IGN;
	sigemptyset(&action.sa_mask);
	if (sigaction(SIGPIPE, &action, NULL) < 0) {
		result = upgrade_error("cannot set status pipe signal policy: %s", strerror(errno));
	} else {
		do {
			written = write(STATUS_DESCRIPTOR, &outcome, 1);
		} while (written < 0 && errno == EINTR);
		if (written != 1)
			result = upgrade_error("cannot write worker status: %s", written < 0 ? strerror(errno) : "short write");
	}
	if (close(STATUS_DESCRIPTOR) < 0)
		result = upgrade_error("cannot close status pipe: %s", strerror(errno));
	return result;
}

int upgrade_run_status(char *const arguments[])
{
	struct stat info;
	struct sigaction action;
	int flags;
	int status;
	unsigned char outcome = 1;
	pid_t worker, waited;
	/* Never let a malformed invocation use a regular file or device as the
	 * result channel. The caller must pass its writable pipe endpoint as fd 3. */
	if (fstat(STATUS_DESCRIPTOR, &info) < 0 || !S_ISFIFO(info.st_mode) ||
	    (flags = fcntl(STATUS_DESCRIPTOR, F_GETFL)) < 0 ||
	    (flags & O_ACCMODE) == O_RDONLY) {
		upgrade_error("run-status requires a writable FIFO on descriptor 3");
		return 2;
	}
	/* The APP has already exec'd this small static process. Do the descriptor
	 * work here, then fork this address space rather than retaining APP pages. */
	if (close_inherited_descriptors() < 0)
		goto finish;
	memset(&action, 0, sizeof(action));
	action.sa_handler = SIG_DFL;
	sigemptyset(&action.sa_mask);
	if (sigaction(SIGCHLD, &action, NULL) < 0) {
		upgrade_error("cannot restore waitable child status: %s", strerror(errno));
		goto finish;
	}
	worker = fork();
	if (worker < 0) {
		upgrade_error("cannot fork status worker: %s", strerror(errno));
		goto finish;
	}
	if (!worker) {
		if (close(STATUS_DESCRIPTOR) < 0)
			_exit(126);
		execv(arguments[0], arguments);
		upgrade_error("cannot execute status worker: %s", strerror(errno));
		_exit(127);
	}
	do {
		waited = waitpid(worker, &status, 0);
	} while (waited < 0 && errno == EINTR);
	if (waited != worker)
		upgrade_error("cannot wait for status worker: %s", strerror(errno));
	else if (WIFEXITED(status) && WEXITSTATUS(status) == 0)
		outcome = 0;
finish:
	if (report_outcome(outcome) < 0)
		return 1;
	return outcome;
}
