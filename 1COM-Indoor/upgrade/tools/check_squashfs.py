#!/usr/bin/env python3
"""检查 app.sqsh4 是否带齐 /app/app 运行时需要的文件。

/app/app 是单独挂载的 squashfs，字库和语言表不跟 rootfs 走。缺 sat_leo.ttf
时 lv_obj 里 12 个字号全部初始化失败，界面一渲染就崩，app.sh 的 pidof 检测
不到进程于是每 5 秒拉起一次；缺 language.xls 则开机直接 File open error。

把这项检查放在 mksquashfs 之后，可以挡住"能开机、但一跑就重启"的包。
"""
import argparse
import lzma
import struct
import sys

# build_package.py 里 APP 分区容量上限，超了会拒绝组包。
APP_CAPACITY = 5120000

REQUIRED_FILES = (
    "ANYKA37E.BIN",
    "rom.bin",
    "sat_leo.ttf",
    "language.xls",
)
REQUIRED_DIRS = ("rings", "onvif")


def meta_block(data, offset, block_size):
    """读取一个 squashfs 元数据块，处理压缩与未压缩两种情况。"""
    header = struct.unpack_from("<H", data, offset)[0]
    size = header & 0x7FFF
    payload = data[offset + 2:offset + 2 + size]
    if header & 0x8000:
        return payload
    attempts = (
        (lzma.FORMAT_XZ, None),
        (lzma.FORMAT_RAW, [{"id": lzma.FILTER_LZMA2, "dict_size": block_size}]),
    )
    for fmt, filters in attempts:
        try:
            return lzma.decompress(payload, format=fmt, filters=filters)
        except Exception:
            continue
    raise SystemExit("无法解压 squashfs 元数据块 @0x%x" % offset)


def root_listing(data, block_size, root_inode, inode_table, dir_table):
    """返回根目录下的 (名字, 类型) 列表，类型 1 为目录、2 为普通文件。"""
    inode = meta_block(data, inode_table + (root_inode >> 16), block_size)
    pos = root_inode & 0xFFFF
    inode_type = struct.unpack_from("<H", inode, pos)[0]
    if inode_type == 1:
        start_block, _, file_size, offset = struct.unpack_from("<IIHH", inode, pos + 16)
    elif inode_type == 8:
        file_size = struct.unpack_from("<I", inode, pos + 20)[0]
        start_block = struct.unpack_from("<I", inode, pos + 24)[0]
        offset = struct.unpack_from("<H", inode, pos + 34)[0]
    else:
        raise SystemExit("根 inode 类型异常: %d" % inode_type)

    table = meta_block(data, dir_table + start_block, block_size)
    pos = offset
    entries = []
    while pos + 12 <= offset + file_size:
        count = struct.unpack_from("<I", table, pos)[0]
        pos += 12
        for _ in range(count + 1):
            _, _, entry_type, name_size = struct.unpack_from("<HhHH", table, pos)
            pos += 8
            name = table[pos:pos + name_size + 1].decode("utf-8", "replace")
            pos += name_size + 1
            entries.append((name, entry_type))
    return entries


def main():
    parser = argparse.ArgumentParser(description="校验 app.sqsh4 的运行时必需项")
    parser.add_argument("image")
    parser.add_argument("--max-bytes", type=int, default=APP_CAPACITY)
    args = parser.parse_args()

    with open(args.image, "rb") as handle:
        data = handle.read()
    if data[:4] != b"hsqs":
        print("不是 squashfs 镜像: %s" % args.image, file=sys.stderr)
        return 1
    if len(data) < 96:
        print("镜像头部不完整: %s" % args.image, file=sys.stderr)
        return 1

    superblock = struct.unpack("<IIIIIHHHHHHQQQQQQQQ", data[:96])
    block_size, root_inode = superblock[3], superblock[11]
    inode_table, dir_table = superblock[15], superblock[16]
    entries = dict(root_listing(data, block_size, root_inode, inode_table, dir_table))

    missing = [name for name in REQUIRED_FILES if name not in entries]
    missing += [name for name in REQUIRED_DIRS if name not in entries]
    if missing:
        print("app.sqsh4 缺少运行必需项: %s" % ", ".join(missing), file=sys.stderr)
        return 1
    if len(data) > args.max_bytes:
        print("app.sqsh4 超出 APP 分区容量: %d > %d" % (len(data), args.max_bytes), file=sys.stderr)
        return 1

    print("app.sqsh4 校验通过: 根目录 %d 项, %d/%d 字节 (余量 %d)"
          % (len(entries), len(data), args.max_bytes, args.max_bytes - len(data)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
