#!/usr/bin/env python3
"""Create and independently verify little-endian RecFS v1 raw volumes."""

import argparse
import hashlib
import json
import os
import struct
import sys
import uuid
import zlib
from pathlib import Path

# RecFS v1 盘面常量，与 xv6-user/recfs_disk.h 保持逐字节一致（小端序、512B 扇区、末尾 4B CRC32）。
SECTOR_SIZE = 512
VERSION = 1
SUPER_MAGIC = 0x52454346
PREPARE_MAGIC = 0x50524550
COMMIT_MAGIC = 0x434F4D4D
LOG_START = 1
MAX_SLOTS = 1024
DEFAULT_SLOTS = 128
MAX_PAYLOAD = 452
CRC_OFFSET = 508
SUPER_HEADER = struct.Struct("<II16sQI")       # magic, version, uuid[16], log_start, log_cap
RECORD_HEADER = struct.Struct("<IIQQQQQII")    # magic, version, txn, client, session, seq, offset, length, crc_ref
U32 = struct.Struct("<I")
ZERO_SECTOR = bytes(SECTOR_SIZE)


class ImageError(ValueError):
    """A raw image is malformed or differs from the expected contents."""


# 计算无符号 32 位 IEEE CRC32。
def crc32(block):
    return zlib.crc32(block) & 0xFFFFFFFF


# 为前 508 字节主体追加小端 CRC32，组成完整 512 字节扇区。
def with_checksum(body):
    return body + U32.pack(crc32(body))


# 校验单个 512 字节扇区末尾 4 字节 CRC32 是否与前 508 字节匹配。
def valid_checksum(block):
    return U32.unpack_from(block, CRC_OFFSET)[0] == crc32(block[:CRC_OFFSET])


# 按扇区号精确读取 512 字节，读不足则抛出 ImageError。
def read_sector(stream, number):
    stream.seek(number * SECTOR_SIZE)
    data = stream.read(SECTOR_SIZE)
    if len(data) != SECTOR_SIZE:
        raise ImageError(f"truncated sector {number}")
    return data


# 创建全新的空 RecFS 原始镜像：独占打开（"xb" 防覆写）、写入带 CRC32 的超块、零扩展日志区并 fsync。
def init_image(path, slots=DEFAULT_SLOTS, volume_uuid=None):
    if not 1 <= slots <= MAX_SLOTS:
        raise ImageError(f"slot count must be between 1 and {MAX_SLOTS}")
    volume_uuid = volume_uuid if volume_uuid is not None else uuid.uuid4()
    if volume_uuid.int == 0:
        raise ImageError("volume UUID must be nonzero")
    header = SUPER_HEADER.pack(SUPER_MAGIC, VERSION, volume_uuid.bytes, LOG_START, slots)
    superblock = with_checksum(header.ljust(CRC_OFFSET, b"\0"))
    with Path(path).open("xb") as stream:
        stream.write(superblock)
        stream.truncate((LOG_START + 2 * slots) * SECTOR_SIZE)
        stream.flush()
        os.fsync(stream.fileno())
    return {"log_slots": slots, "uuid": str(volume_uuid)}


# 解析并校验单个 Prepare 扇区：核对魔数、版本、扇区 CRC、连续 txn/offset、非零 OpKey 与载荷 CRC。
def parse_prepare(block, slot, expected_offset):
    magic, version, txn, client, session, seq, offset, length, payload_crc = (
        RECORD_HEADER.unpack_from(block)
    )
    if magic != PREPARE_MAGIC or version != VERSION or not valid_checksum(block):
        raise ImageError(f"invalid prepare sector at slot {slot}")
    if txn != slot + 1 or offset != expected_offset or not (client and session and seq):
        raise ImageError(f"invalid prepare identity at slot {slot}")
    if not 1 <= length <= MAX_PAYLOAD:
        raise ImageError(f"invalid payload length at slot {slot}")
    payload = block[RECORD_HEADER.size:RECORD_HEADER.size + length]
    if crc32(payload) != payload_crc:
        raise ImageError(f"invalid payload checksum at slot {slot}")
    return {
        "key": [client, session, seq],
        "off": offset,
        "len": length,
        "txn": txn,
        "crc": f"{payload_crc:08x}",
        "payload_hex": payload.hex(),
    }, payload


# 校验单个 Commit 扇区并与配对的 Prepare 扇区做元数据及 prepare_crc 交叉核对。
def validate_commit(block, prepare, receipt, slot):
    magic, version, txn, client, session, seq, offset, length, reference_crc = (
        RECORD_HEADER.unpack_from(block)
    )
    if magic != COMMIT_MAGIC or version != VERSION or not valid_checksum(block):
        raise ImageError(f"invalid commit sector at slot {slot}")
    if (
        txn != receipt["txn"]
        or [client, session, seq] != receipt["key"]
        or offset != receipt["off"]
        or length != receipt["len"]
        or reference_crc != U32.unpack_from(prepare, CRC_OFFSET)[0]
    ):
        raise ImageError(f"commit does not refer to its prepare at slot {slot}")


# 离线独立校验整个 RecFS 镜像（宿主机真值预言机）：
# 校验超块 -> 顺序扫描提交前缀 -> 检测首个空槽的未提交 Prepare 尾部 -> 拒绝空洞后非零 Commit 与重复键。
def inspect_image(path, *, allow_duplicate_keys=False):
    receipts = []
    keys = set()
    duplicate_keys = []
    digest = hashlib.sha256()
    offset = 0
    first_empty = None
    prepared_tail = None

    with Path(path).open("rb") as stream:
        superblock = read_sector(stream, 0)
        magic, version, volume_uuid, start, slots = SUPER_HEADER.unpack_from(superblock)
        file_size = os.fstat(stream.fileno()).st_size
        if (
            magic != SUPER_MAGIC
            or version != VERSION
            or not valid_checksum(superblock)
            or start != LOG_START
            or not any(volume_uuid)
            or not 1 <= slots <= MAX_SLOTS
            or file_size % SECTOR_SIZE != 0
            or file_size < (start + slots * 2) * SECTOR_SIZE
        ):
            raise ImageError("invalid superblock or image length")

        for slot in range(slots):
            sector = start + 2 * slot
            commit = read_sector(stream, sector + 1)
            if commit == ZERO_SECTOR:
                # 首次遇到全零 Commit 时检查其对应 Prepare，记录 after-prepare 崩溃留下的合法未提交尾部。
                if first_empty is None:
                    first_empty = slot
                    prepare = read_sector(stream, sector)
                    if prepare != ZERO_SECTOR:
                        try:
                            receipt, _ = parse_prepare(prepare, slot, offset)
                            prepared_tail = {"slot": slot, "valid": True, **receipt}
                        except ImageError:
                            prepared_tail = {"slot": slot, "valid": False}
                continue
            # 已进入日志尾部后再次遇到非零 Commit 属于空洞/乱序损坏，必须拒绝。
            if first_empty is not None:
                raise ImageError(f"nonzero commit sector after end of log at slot {slot}")

            prepare = read_sector(stream, sector)
            receipt, payload = parse_prepare(prepare, slot, offset)
            validate_commit(commit, prepare, receipt, slot)
            key = tuple(receipt["key"])
            if key in keys:
                # 默认严格禁止重复已提交 OpKey；教学反例对照组可通过 allow_duplicate_keys 记录并统计重复键。
                if not allow_duplicate_keys:
                    raise ImageError(f"duplicate committed key {key} at slot {slot}")
                duplicate_keys.append(receipt["key"])
            keys.add(key)
            receipts.append(receipt)
            digest.update(payload)
            offset += receipt["len"]

    return {
        "uuid": str(uuid.UUID(bytes=volume_uuid)),
        "log_slots": slots,
        "count": len(receipts),
        "total_length": offset,
        "logical_sha256": digest.hexdigest(),
        "receipts": receipts,
        "uncommitted_tail": prepared_tail,
        "duplicate_keys": duplicate_keys,
    }


# 解析命令行格式为 "CLIENT:SESSION:SEQ" 的三元组非零 64 位无符号 OpKey。
def parse_key(text):
    try:
        key = [int(part, 10) for part in text.split(":")]
    except ValueError as error:
        raise argparse.ArgumentTypeError("use CLIENT:SESSION:SEQ") from error
    if len(key) != 3 or any(part < 1 or part >= 1 << 64 for part in key):
        raise argparse.ArgumentTypeError("use three nonzero uint64 values")
    return key


# 按 CLI 传入的 --expect-count / --expect-key / --expect-payload 断言校验报告。
def require_expectations(report, args):
    if args.expect_count is not None and report["count"] != args.expect_count:
        raise ImageError(f'expected {args.expect_count} receipts, found {report["count"]}')
    if args.expect_key is None:
        return
    matches = [receipt for receipt in report["receipts"] if receipt["key"] == args.expect_key]
    if len(matches) != 1:
        raise ImageError(f"expected exactly one receipt for key {args.expect_key}")
    if args.expect_payload is not None:
        expected_hex = args.expect_payload.encode("utf-8").hex()
        if matches[0]["payload_hex"] != expected_hex:
            raise ImageError(f"payload differs for key {args.expect_key}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path)
    parser.add_argument("--init", action="store_true", help="create a fresh image")
    parser.add_argument("--slots", type=int, help="log slots for a newly created image")
    parser.add_argument("--uuid", type=uuid.UUID, help="optional fixed UUID for a fresh image")
    parser.add_argument("--expect-count", type=int)
    parser.add_argument("--expect-key", type=parse_key)
    parser.add_argument("--expect-payload")
    parser.add_argument("--allow-duplicate-keys", action="store_true",
                        help="inspect the teaching control with deduplication disabled")
    args = parser.parse_args()
    if args.init and any(
        expectation is not None
        for expectation in (args.expect_count, args.expect_key, args.expect_payload)
    ):
        parser.error("expectations require an existing image")
    if not args.init and (args.slots is not None or args.uuid is not None):
        parser.error("--slots and --uuid are only valid with --init")
    if args.init and args.allow_duplicate_keys:
        parser.error("--allow-duplicate-keys requires an existing image")
    if args.expect_payload is not None and args.expect_key is None:
        parser.error("--expect-payload requires --expect-key")

    try:
        if args.init:
            slots = DEFAULT_SLOTS if args.slots is None else args.slots
            result = init_image(args.image, slots, args.uuid)
        else:
            result = inspect_image(args.image, allow_duplicate_keys=args.allow_duplicate_keys)
            require_expectations(result, args)
    except (OSError, ImageError) as error:
        print(f"imagecheck: {error}", file=sys.stderr)
        return 1
    print(json.dumps(result, indent=2))
    return 0


if __name__ == "__main__":
    sys.exit(main())
