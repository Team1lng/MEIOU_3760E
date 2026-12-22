#!/usr/bin/env python3
"""Convert the known Anyka NOR header to the SDK's 64M, 800/400MHz DDR table.

Keep vendor SPI fields and the ROM download span. A larger U-Boot needs a
new vendor header with an adequate download span; do not guess that format.
"""
from pathlib import Path
import argparse
import configparser
import struct
import sys

HEADER_SIZE = 512
DDR_OFFSET = 0x2C
UBOOT_PARTITION_SIZE = 0x7D000


def ddr_table(config, section):
    values = config[section]
    count = values.getint("reg_num")
    if count != 31:
        raise ValueError(f"unsupported DDR table length in {section}: {count}")
    table = b"".join(struct.pack("<II", *(int(value.strip(), 0) for value in
                      values[f"reg_addr_value{index}"].split(",")))
                     for index in range(1, count + 1))
    if table[-8:] != struct.pack("<II", 0x88888888, 0):
        raise ValueError("DDR table has no vendor terminator")
    return table


def make_header(template, ini, uboot_size):
    if len(template) != HEADER_SIZE or template[4:12] != b"ANYKASD4":
        raise ValueError("unsupported Anyka SPI NOR header")
    span = struct.unpack_from("<I", template, 0x0C)[0]
    if not HEADER_SIZE <= uboot_size <= span <= UBOOT_PARTITION_SIZE:
        raise ValueError(f"U-Boot size {uboot_size} exceeds header download span {span}, "
                         "or the span exceeds its NOR partition")
    config = configparser.ConfigParser(inline_comment_prefixes=("//", ";", "#"))
    config.read_string(ini)
    small = ddr_table(config, "64M_Ram_Param2")
    large = ddr_table(config, "128M_Ram_Param2")
    end = DDR_OFFSET + len(small)
    if template[DDR_OFFSET:end] not in (small, large):
        raise ValueError("header DDR table differs from the vendor 800/400MHz tables")
    return template[:DDR_OFFSET] + small + template[end:]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("template", type=Path)
    parser.add_argument("uboot", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    try:
        with args.template.open("rb") as source:
            template = source.read(HEADER_SIZE)
        ini = (Path(__file__).resolve().parent / "SDK_CPU_DDR2.ini").read_bytes().decode("gbk")
        header = make_header(template, ini, args.uboot.stat().st_size)
        args.output.write_bytes(header)
    except (OSError, ValueError, KeyError, configparser.Error, struct.error) as error:
        print(f"Cannot generate 64MiB boot header: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
