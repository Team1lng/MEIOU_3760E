#ifndef MEIOU_UPGRADE_PROCESS_H
#define MEIOU_UPGRADE_PROCESS_H

/* Run a trusted installed helper without changing the application's SIGCHLD
 * policy. The caller receives the actual exit result even with SIG_IGN. */
int meiou_upgrade_run(const char *program, char *const arguments[]);

#endif
