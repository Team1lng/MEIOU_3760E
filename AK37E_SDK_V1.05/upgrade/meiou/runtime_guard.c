/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "upgrade.h"

#ifndef MEIOU_UPGRADE_TEST
#include <string.h>
#include <unistd.h>

static int root_owned_path(const char *path, int directory)
{
	struct stat info;
	if (lstat(path, &info) < 0 || info.st_uid != 0 || (info.st_mode & 0022))
		return 0;
	return directory ? S_ISDIR(info.st_mode) : S_ISREG(info.st_mode);
}
#endif

int upgrade_runtime_ready(void)
{
#ifndef MEIOU_UPGRADE_TEST
	static const char engine[] = "/tmp/meiou-upgrade.runtime/engine";
	char executable[128];
	ssize_t length;
	if (geteuid() != 0)
		return upgrade_error("apply requires the root-owned prepared launcher runtime");
	length = readlink("/proc/self/exe", executable, sizeof(executable) - 1);
	if (length < 0 || (size_t)length >= sizeof(executable) - 1)
		return upgrade_error("cannot identify running upgrade engine");
	executable[length] = '\0';
	/* Accidental-use guard, not a security boundary against privileged code.
	 * The launcher owns process quiescence, mounts and these private paths. */
	if (strcmp(executable, engine) || !root_owned_path(engine, 0) ||
	    !root_owned_path("/tmp/meiou-upgrade.runtime", 1) ||
	    !root_owned_path("/tmp/meiou-upgrade.lock", 1))
		return upgrade_error("apply must be invoked by the prepared meiou-upgrade-launch runtime");
#endif
	return 0;
}
