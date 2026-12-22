/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "upgrade.h"
#include "mtd_backend.h"
#include "sha256.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

/* Exit 2: preflight/usage error, no erase attempted. Exit 3: destructive
 * operation attempted; stay in maintenance and do not resume or auto-retry. */
#define EXIT_PREFLIGHT 2
#define EXIT_DESTRUCTIVE 3

static int program_partition(const struct upgrade_package *package,
                             const struct upgrade_entry *entry,
                             struct upgrade_device *device)
{
	const char *name = upgrade_partitions[entry->partition].name;
	sha256_context source_hash, readback_hash;
	unsigned char digest[32];
	uint32_t done = 0;
	fprintf(stderr, "meiou-upgrade: writing %s (%u bytes)\n", name, entry->length);
	if (upgrade_device_erase(device) < 0)
		return upgrade_error("%s erase failed: %s", name, strerror(errno));
	sha256_starts(&source_hash);
	while (done < entry->length) {
		uint32_t amount = entry->length - done;
		uint32_t written = 0;
		if (amount > sizeof(upgrade_buffer))
			amount = sizeof(upgrade_buffer);
		if (upgrade_pread_exact(package->fd, upgrade_buffer, amount, entry->offset + done) < 0)
			return upgrade_error("%s source read failed during write: %s", name, strerror(errno));
		sha256_update(&source_hash, upgrade_buffer, amount);
		while (written < amount) {
			ssize_t result = upgrade_device_write(device, upgrade_buffer + written,
			                                     amount - written, done + written);
			if (result < 0 && errno == EINTR)
				continue;
			if (result <= 0)
				return upgrade_error("%s write failed: %s", name, result ? strerror(errno) : "zero write");
			written += (uint32_t)result;
		}
		done += amount;
	}
	sha256_finish(&source_hash, digest);
	if (memcmp(digest, entry->digest, sizeof(digest)) || upgrade_package_unchanged(package) < 0)
		return upgrade_error("%s source changed during write", name);
	if (upgrade_device_sync(device) < 0)
		return upgrade_error("%s sync failed: %s", name, strerror(errno));
	sha256_starts(&readback_hash);
	done = 0;
	while (done < entry->length) {
		uint32_t amount = entry->length - done;
		ssize_t result;
		if (amount > sizeof(upgrade_buffer))
			amount = sizeof(upgrade_buffer);
		result = upgrade_device_read(device, upgrade_buffer, amount, done);
		if (result < 0 && errno == EINTR)
			continue;
		if (result <= 0)
			return upgrade_error("%s readback failed: %s", name, result ? strerror(errno) : "unexpected EOF");
		sha256_update(&readback_hash, upgrade_buffer, (uint32_t)result);
		done += (uint32_t)result;
	}
	sha256_finish(&readback_hash, digest);
	if (memcmp(digest, entry->digest, sizeof(digest)))
		return upgrade_error("%s readback SHA256 mismatch", name);
	return 0;
}

int main(int argc, char **argv)
{
	struct upgrade_package package;
	struct upgrade_devices devices;
	int apply, app_only;
	int result = EXIT_PREFLIGHT;
	int destructive = 0;
	unsigned int i;
	if (argc >= 2 && !strcmp(argv[1], "--run-status")) {
		if (argc < 4 || strcmp(argv[2], "3")) {
			fputs("usage: meiou-upgrade --run-status 3 PROGRAM [ARGS...]\n", stderr);
			return EXIT_PREFLIGHT;
		}
		return upgrade_run_status(&argv[3]);
	}
	if (argc == 2 && !strcmp(argv[1], "--watchdog-off")) {
		if (upgrade_runtime_ready() < 0 || upgrade_watchdog_off() < 0)
			return EXIT_PREFLIGHT;
		return 0;
	}
	if (argc != 4 || (strcmp(argv[1], "--check") && strcmp(argv[1], "--apply")) ||
	    (strcmp(argv[2], "app") && strcmp(argv[2], "sd"))) {
		fputs("usage: meiou-upgrade --check|--apply app|sd PACKAGE\n"
		      "       meiou-upgrade --watchdog-off\n"
		      "       meiou-upgrade --run-status 3 PROGRAM [ARGS...]\n", stderr);
		return EXIT_PREFLIGHT;
	}
	apply = !strcmp(argv[1], "--apply");
	app_only = !strcmp(argv[2], "app");
	if (apply && upgrade_runtime_ready() < 0)
		return EXIT_PREFLIGHT;
	memset(&package, 0, sizeof(package));
	package.fd = -1;
	upgrade_devices_init(&devices);
	if (upgrade_package_open(&package, argv[3], app_only) < 0 ||
	    upgrade_devices_open(&devices, &package, apply) < 0 ||
	    upgrade_package_unchanged(&package) < 0)
		goto finish;
	if (apply) {
		for (i = 0; i < package.count; ++i) {
			const struct upgrade_entry *entry = &package.entries[i];
			if (upgrade_package_unchanged(&package) < 0) {
				result = destructive ? EXIT_DESTRUCTIVE : EXIT_PREFLIGHT;
				goto finish;
			}
			destructive = 1;
			if (program_partition(&package, entry, &devices.device[entry->partition]) < 0) {
				result = EXIT_DESTRUCTIVE;
				goto finish;
			}
		}
	}
	result = 0;
finish:
	if (upgrade_devices_close(&devices) < 0 && !result) {
		upgrade_error("closing MTD descriptors failed");
		result = destructive ? EXIT_DESTRUCTIVE : EXIT_PREFLIGHT;
	}
	if (package.fd >= 0 && close(package.fd) < 0 && !result) {
		upgrade_error("closing package failed");
		result = destructive ? EXIT_DESTRUCTIVE : EXIT_PREFLIGHT;
	}
	if (!result && !apply) {
		static const char hex[] = "0123456789abcdef";
		char output[65];
		for (i = 0; i < sizeof(package.digest); ++i) {
			output[2 * i] = hex[package.digest[i] >> 4];
			output[2 * i + 1] = hex[package.digest[i] & 15];
		}
		output[64] = '\0';
		if (puts(output) == EOF || fflush(stdout) == EOF)
			return EXIT_PREFLIGHT;
	}
	return result;
}
