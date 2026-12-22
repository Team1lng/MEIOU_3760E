"""Check board controller return values using the SDK functions with simulated registers."""
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

SDK = Path(os.environ.get("FACTORY_SD_SDK", Path(__file__).resolve().parents[1]))
UBOOT = Path(os.environ.get("FACTORY_SD_UBOOT", SDK / "os/uboot"))


def function(source, name):
    """U-Boot's C functions end on an unindented closing brace."""
    rule = rf"^(?:static )?(?:inline )?\w+ {name}\([^;]*?^\{{[\s\S]*?^\}}"
    match = re.search(rule, source, re.MULTILINE)
    if not match:
        raise AssertionError(f"Missing SDK function {name}")
    return match.group(0)


COMMON = """
#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef uint8_t u8;
typedef uint32_t u32;
#define debug(...) ((void)0)
#define unlikely(x) (x)
"""


class ControllerStatus(unittest.TestCase):
    def check_c(self, source, names, platform, cases):
        with tempfile.TemporaryDirectory(prefix="meiou-transfer-status-") as tmp:
            main = Path(tmp, "test.c")
            exe = Path(tmp, "test")
            main.write_text(COMMON + platform + "\n".join(function(source, n) for n in names) + cases)
            build = subprocess.run(["cc", "-std=gnu99", "-Wall", "-Werror=type-limits", "-O1",
                                    str(main), "-o", str(exe)], text=True, capture_output=True)
            self.assertEqual(build.returncode, 0, build.stderr)
            run = subprocess.run([str(exe)], capture_output=True, text=True, timeout=5)
            self.assertEqual(run.returncode, 0, run.stdout + run.stderr)

    def test_page_transfer_error_survives_ready_poll(self):
        src = (UBOOT / "drivers/mtd/spi/sf_ops.c").read_text()
        self.check_c(src, ["spi_flash_write_extra"], """
struct spi_slave { int unused; };
struct spi_xfer_ctl { int txa_bus_width, txd_bus_width; };
struct spi_flash { struct spi_slave *spi; struct spi_xfer_ctl xfer_ctl; };
#define SPI_FLASH_PROG_TIMEOUT 20
#define SPI_FLASH_PAGE_ERASE_TIMEOUT 100
#define SPI_XFER_BEGIN 1
#define SPI_XFER_END 2
static int fail_on, xfers, waits, released;
static int spi_claim_bus(struct spi_slave *bus) { return 0; }
static int spi_flash_cmd_write_enable(struct spi_flash *flash) { return 0; }
static void spi_release_bus(struct spi_slave *bus) { ++released; }
static int spi_xfer(struct spi_slave *bus, unsigned len, const void *tx, void *rx, unsigned flags)
{ return ++xfers == fail_on ? -EIO : 0; }
static int spi_flash_cmd_wait_ready(struct spi_flash *flash, unsigned long timeout)
{ ++waits; return 0; }
""", """
int main(void)
{
    struct spi_flash flash = {0};
    u8 cmd[4] = {2}, data[4] = {1};
    for (fail_on = 0; fail_on <= 2; ++fail_on) {
        xfers = waits = released = 0;
        int rc = spi_flash_write_extra(&flash, cmd, sizeof(cmd), data, sizeof(data));
        if (rc != (fail_on ? -EIO : 0) || waits != (fail_on ? 0 : 1) ||
            xfers != (fail_on ? fail_on : 2) || released != 1)
            return fail_on + 1;
    }
    return 0;
}
""")

    def test_dma_exact_chunk_and_signed_failure(self):
        src = (UBOOT / "drivers/spi/ak_spi.c").read_text(encoding="latin-1")
        src = src.split("#elif defined(CONFIG_SPI_XFER_DMA)", 1)[1]
        self.check_c(src, ["ak_spi_write", "ak_spi_read"], """
struct spi_slave { unsigned bus; };
struct ak_spi_slave { struct spi_slave slave; unsigned l2buf_rid, l2buf_tid; };
#define to_ak_spi(s) ((struct ak_spi_slave *)(s))
#define MAX_XFER_LEN 8192
#define SPI_DIR_RX 0
#define SPI_DIR_TX 1
#define BUF_NULL 0xff
#define SPI_L2_TXADDR(s) 1
#define SPI_L2_RXADDR(s) 2
static unsigned calls, stops, frees;
static int fault;
static void ak_spi_start_txrx(struct ak_spi_slave *s, int dir, unsigned long flags) {}
static void ak_spi_stop_txrx(struct ak_spi_slave *s, int dir) { ++stops; }
static unsigned l2_alloc(unsigned id) { return 1; }
static void l2_clr_status(unsigned id) {}
static void l2_free(unsigned id) { ++frees; }
static int transfer(unsigned len) {
    if (++calls > 3) exit(20);
    if (fault && calls == 1) return fault;
    return len;
}
#define ak_spi_write_internal(s,b,n) transfer(n)
#define ak_spi_read_internal(s,b,n) transfer(n)
""", """
int main(void)
{
    u8 data[MAX_XFER_LEN + 7] = {0};
    struct ak_spi_slave spi = {0};
    int faults[] = {0, -EIO, 1};
    for (int dir = 0; dir <= 1; ++dir) {
        for (unsigned f = 0; f < sizeof(faults)/sizeof(*faults); ++f) {
            calls = stops = frees = 0;
            fault = faults[f];
            int rc = dir ? ak_spi_write(&spi.slave, sizeof(data), data, 0) :
                           ak_spi_read(&spi.slave, sizeof(data), data, 0);
            if (fault ? (rc >= 0 || calls != 1) : (rc != sizeof(data) || calls != 2)) return 1;
            if (stops != 1 || frees != 1) return 2;
        }
    }
    return 0;
}
""")

    def test_spi_poll_reports_busy_controller(self):
        src = (UBOOT / "drivers/spi/ak_spi.c").read_text(encoding="latin-1")
        self.check_c(src, ["wait_for_spi_cnt_to_zero"], """
struct ak_spi_slave { uintptr_t regs; };
#define AK_SPICNT 1
static unsigned busy;
#define readl(addr) busy
#define udelay(n) ((void)0)
""", """
int main(void)
{
    struct ak_spi_slave spi = {0};
    if (wait_for_spi_cnt_to_zero(&spi, 3)) return 1;
    busy = 1;
    return wait_for_spi_cnt_to_zero(&spi, 3) >= 0;
}
""")

    def test_pio_reports_register_timeouts(self):
        src = (UBOOT / "drivers/spi/ak_spi.c").read_text(encoding="latin-1")
        self.check_c(src, ["spi_pio_write", "spi_pio_read"], """
struct ak_spi_slave { uintptr_t regs; unsigned len, count; };
enum { AK_SPICNT, AK_SPISTA, AK_SPIOUT, AK_SPIIN };
enum { AK_SPISTA_TXHEMP=1, AK_SPISTA_TRANSF=2, AK_SPISTA_RXFULL=4, AK_SPISTA_RXHFULL=8 };
static unsigned register_status;
#define readl(addr) register_status
#define writel(val, addr) ((void)(val))
#define spi_remain_datalen(s) ((s)->len - (s)->count)
static unsigned spi_txdword(struct ak_spi_slave *s) { s->count += 4; return 0; }
static void spi_rxdword(struct ak_spi_slave *s, u32 value) { s->count += 4; }
""", """
int main(void)
{
    u8 data[4] = {0};
    struct ak_spi_slave spi = {.len=4};
    register_status = AK_SPISTA_TXHEMP | AK_SPISTA_TRANSF;
    if (spi_pio_write(&spi, data, sizeof(data)) != 4) return 1;
    spi.count = 0; register_status = AK_SPISTA_TRANSF;
    if (spi_pio_read(&spi, data, sizeof(data)) != 4) return 2;
    spi.count = 0; register_status = 0;
    if (spi_pio_write(&spi, data, sizeof(data)) >= 0) return 3;
    if (spi_pio_read(&spi, data, sizeof(data)) >= 0) return 4;
    register_status = AK_SPISTA_TXHEMP;
    return spi_pio_write(&spi, data, sizeof(data)) >= 0;
}
""")

    def test_mmc_requires_complete_receive(self):
        src = (UBOOT / "drivers/mmc/ak_sdhsmmc.c").read_text(errors="replace")
        self.check_c(src, ["sd_rx_data_cpu"], """
typedef uintptr_t T_U32;
typedef uint8_t T_U8;
struct mmc { void *priv; };
struct ak_sdhsmmc_data { uintptr_t base_addr; };
enum { s_SdRegStatus=0, s_SdRegCpuMode=1 };
enum { DATA_BUF_FULL=1, DATA_END=2, DATA_TIME_OUT=4, DATA_CRC_FAIL=8, RX_ACTIVE=16 };
#define AK_TRUE true
#define AK_FALSE false
static unsigned states[4], fetches;
static unsigned reg(unsigned addr)
{
    if (addr == s_SdRegCpuMode) return 0x03020100;
    if (fetches == 4) exit(10);
    return states[fetches++];
}
#define REG32(addr) reg(addr)
#define MAX_RETRY_MS 1
static unsigned ticks;
static unsigned long get_timer(unsigned long base) { return ++ticks - base; }
""", """
int main(void)
{
    struct ak_sdhsmmc_data sd = {0};
    struct mmc mmc = {&sd};
    u8 data[8] = {0};
    states[0] = DATA_BUF_FULL | RX_ACTIVE;
    states[1] = DATA_BUF_FULL | DATA_END;
    if (!sd_rx_data_cpu(&mmc, data, 8) || data[3] != 3 || data[7] != 3) return 1;
    fetches = 0; states[0] = DATA_BUF_FULL | DATA_END; states[1] = 0;
    if (sd_rx_data_cpu(&mmc, data, 8)) return 2;
    fetches = 0; states[0] = DATA_END;
    if (!sd_rx_data_cpu(&mmc, data, 3) || data[2] != 2) return 3;
    fetches = 0;
    for (unsigned i = 0; i < 4; ++i) states[i] = RX_ACTIVE;
    return sd_rx_data_cpu(&mmc, data, sizeof(data));
}
""")

    def test_mmc_command_finishes_or_times_out(self):
        src = (UBOOT / "drivers/mmc/ak_sdhsmmc.c").read_text(errors="replace")
        self.check_c(src, ["send_cmd"], """
typedef uintptr_t T_U32;
struct mmc { void *priv; };
struct ak_sdhsmmc_data { uintptr_t base_addr; };
enum { s_SdRegStatus, s_SdRegArgument, s_SdRegCmd };
enum { CPSM_ENABLE=1, RSP_CRC_NO_CHK=2, WAIT_REP_OFFSET=2, CMD_INDEX_OFFSET=4 };
enum { SD_NO_RESPONSE, SD_SHORT_RESPONSE, SD_LONG_RESPONSE };
enum { CMD_SENT=1, CMD_TIME_OUT=2, CMD_CRC_FAIL=4, CMD_RESP_END=8 };
#define AK_TRUE true
#define AK_FALSE false
#define MAX_RETRY_MS 3
static unsigned regs[3], reads, ticks;
static unsigned *reg(unsigned addr) {
    if (addr == s_SdRegStatus && ++reads > 10) exit(10);
    return &regs[addr];
}
#define REG32(addr) (*reg(addr))
static unsigned long get_timer(unsigned long base) { return ++ticks - base; }
""", """
int main(void)
{
    struct ak_sdhsmmc_data sd = {0};
    struct mmc mmc = {&sd};
    for (unsigned resp = SD_NO_RESPONSE; resp <= SD_LONG_RESPONSE; ++resp) {
        reads = ticks = 0;
        regs[s_SdRegStatus] = resp ? CMD_RESP_END : CMD_SENT;
        if (!send_cmd(&mmc, 0, resp, 0)) return 1;
        regs[s_SdRegStatus] = 0;
        if (send_cmd(&mmc, 0, resp, 0)) return 2;
    }
    return 0;
}
""")

    def test_l2_timeout_releases_the_dma_controller(self):
        src = (UBOOT / "arch/arm/cpu/arm926ejs/ak37e/ak_l2buf.c").read_text(encoding="latin-1")
        self.check_c(src, ["l2_clear_dma"], """
typedef void T_VOID;
typedef uint8_t T_U8;
typedef uint32_t T_U32;
#define MAX_DMA_WAIT_TIME 3
#define BUF2MEM 1
#define L2_DMA_REQ 0
static unsigned request, sent, resets, clear_after;
static struct { int tran_dir; } s_L2_DMA[8];
#define REG32(addr) request
static unsigned l2_get_status(unsigned id) { return 0; }
static void l2_reset(void) { request = 0; ++resets; }
static void service(void) {
    if (++sent > 10) exit(10);
    if (sent == clear_after) request = 0;
}
static void l2_set_status(unsigned id, unsigned level) { service(); }
static void l2_clr_status(unsigned id) { service(); }
""", """
int main(void)
{
    for (int dir = 0; dir < 2; ++dir) {
        s_L2_DMA[0].tran_dir = dir;
        request = 1u << 24; clear_after = 2; sent = resets = 0;
        l2_clear_dma(0);
        if (request || resets || sent != 2) return 1;
        request = 1u << 24; clear_after = 0; sent = 0;
        l2_clear_dma(0);
        if (request || resets != 1) return 2;
    }
    return 0;
}
""")


if __name__ == "__main__":
    unittest.main()
