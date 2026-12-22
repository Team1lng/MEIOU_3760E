/* Legacy SD entrypoint. Loose images must not bypass the manifest updater. */
#include <stdio.h>
#include <sys/stat.h>
#include "../api/upgrade/upgrade_process.h"

void upgrade_check_firmware(void)
{
    struct stat directory;
    char *arguments[] = {"meiou-sd-upgrade", "/mnt/tf/firmware", NULL};
    if (stat("/mnt/tf/firmware", &directory) != 0 || !S_ISDIR(directory.st_mode))
        return;
    if (meiou_upgrade_run("/sbin/meiou-sd-upgrade", arguments) != 0)
        fprintf(stderr, "SD upgrade refused; existing application will continue\n");
}
