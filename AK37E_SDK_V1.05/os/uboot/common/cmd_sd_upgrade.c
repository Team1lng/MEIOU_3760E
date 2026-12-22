/* SPDX-License-Identifier: GPL-2.0+ */
#include <common.h>
#include <factory_upgrade.h>

static int do_sd_upgrade(cmd_tbl_t *cmdtp, int flag, int argc, char *const argv[])
{
	/* The legacy serial command always looks for this filename. */
	enum factory_upgrade_result result = factory_sd_upgrade("SAT_ANYKA.IMG");
	return result == FACTORY_IDLE || result == FACTORY_UPDATED ? CMD_RET_SUCCESS : CMD_RET_FAILURE;
}

U_BOOT_CMD(sd_upgrade, 1, 0, do_sd_upgrade,
	   "upgrade SPI NOR from SAT_ANYKA.IMG on the SD card", "");
