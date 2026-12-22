CROSS_COMPILE ?= /opt/arm-anykav500-linux-uclibcgnueabi/bin/arm-anykav500-linux-uclibcgnueabi-
ifneq ($(origin CC),command line)
override CC := $(CROSS_COMPILE)gcc
endif
HOSTCC ?= cc
OUTPUT ?= meiou-upgrade
CFLAGS ?= -Os
override CFLAGS += -std=c99 -Wall -Wextra -Werror -ffunction-sections -fdata-sections
override CPPFLAGS += -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64
SOURCES = meiou_upgrade.c package.c mtd_backend.c runtime_guard.c watchdog.c run_status.c sha256.c
HEADERS = upgrade.h mtd_backend.h sha256.h

.PHONY: all host-test
all: $(OUTPUT)

$(OUTPUT): $(SOURCES) $(HEADERS) Makefile
	$(CC) $(CPPFLAGS) $(CFLAGS) -UMEIOU_UPGRADE_TEST $(SOURCES) $(LDFLAGS) -static -Wl,--gc-sections -s -o $@

# Deliberate compile-time isolation: no fake device path exists in production.
# Require a distinct output to avoid replacing the deployable binary with a test.
host-test: $(SOURCES) $(HEADERS) Makefile
	@test "$(OUTPUT)" != "meiou-upgrade" || { echo 'host-test requires OUTPUT=/path/to/meiou-upgrade-test' >&2; exit 1; }
	$(HOSTCC) $(CPPFLAGS) $(CFLAGS) -DMEIOU_UPGRADE_TEST $(SOURCES) $(LDFLAGS) -Wl,--gc-sections -o $(OUTPUT)
