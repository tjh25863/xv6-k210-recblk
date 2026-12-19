"""Regression cases for the host-side RecFS disk oracle."""

import hashlib
import struct
import tempfile
import unittest
from pathlib import Path
from zlib import crc32

from imagecheck import ImageError, init_image, inspect_image


# 将扇区主体零填充至 508 字节并追加小端 CRC32，构造 512 字节测试扇区。
def sector(body):
    body = body.ljust(508, b"\0")
    return body + struct.pack("<I", crc32(body))


# imagecheck.py 宿主机离线真值预言机的回归测试套件。
class ImageCheckTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.image = Path(self.temp.name) / "disk.img"
        init_image(self.image, slots=3)

    # 辅助方法：直接向临时镜像的指定槽位写入合法 Prepare 扇区及可选 Commit 扇区。
    def store(self, slot, key, payload, offset=0, commit=True):
        common = struct.pack("<IQQQQQI", 1, slot + 1, *key, offset, len(payload))
        prepare = sector(struct.pack("<I", 0x50524550) + common
                         + struct.pack("<I", crc32(payload)) + payload)
        with self.image.open("r+b") as stream:
            stream.seek((1 + 2 * slot) * 512)
            stream.write(prepare)
            if commit:
                stream.write(sector(struct.pack("<I", 0x434F4D4D) + common + prepare[-4:]))

    # 验证 init_image 拒绝覆写已存在的镜像文件，防止误清空测试证据。
    def test_init_refuses_overwrite(self):
        before = self.image.read_bytes()
        with self.assertRaises(FileExistsError):
            init_image(self.image, slots=1)
        self.assertEqual(self.image.read_bytes(), before)

    # 验证未提交 Prepare 尾部会被正确识别而不计入已提交数，补齐 Commit 后逻辑流摘要更新。
    def test_prepared_tail_then_commit(self):
        self.store(0, (1, 2, 3), b"first")
        self.store(1, (1, 2, 4), b"second", offset=5, commit=False)
        before = inspect_image(self.image)
        self.assertEqual(before["count"], 1)
        self.assertTrue(before["uncommitted_tail"]["valid"])
        self.assertEqual(before["uncommitted_tail"]["key"], [1, 2, 4])

        self.store(1, (1, 2, 4), b"second", offset=5)
        after = inspect_image(self.image)
        self.assertEqual(after["count"], 2)
        self.assertEqual(after["total_length"], 11)
        self.assertEqual(after["logical_sha256"], hashlib.sha256(b"firstsecond").hexdigest())
        self.assertIsNone(after["uncommitted_tail"])

    # 验证重复已提交 OpKey 默认被拒绝，开启 allow_duplicate_keys 对照开关时能准确统计重复键。
    def test_duplicate_committed_key_is_rejected(self):
        self.store(0, (1, 2, 3), b"a")
        self.store(1, (1, 2, 3), b"a", offset=1)
        with self.assertRaisesRegex(ImageError, "duplicate committed key"):
            inspect_image(self.image)
        control = inspect_image(self.image, allow_duplicate_keys=True)
        self.assertEqual(control["count"], 2)
        self.assertEqual(control["duplicate_keys"], [[1, 2, 3]])

    # 验证空洞（未提交槽 0）之后出现已提交槽 1 时被离线预言机拒绝。
    def test_commit_after_hole_is_rejected(self):
        self.store(1, (1, 2, 3), b"a")
        with self.assertRaisesRegex(ImageError, "after end of log"):
            inspect_image(self.image)

    # 验证撕裂/损坏的 Commit 扇区触发 CRC 校验失败而被拒绝。
    def test_torn_commit_is_rejected(self):
        self.store(0, (1, 2, 3), b"a", commit=False)
        with self.image.open("r+b") as stream:
            stream.seek(2 * 512)
            stream.write(b"torn")
        with self.assertRaisesRegex(ImageError, "invalid commit"):
            inspect_image(self.image)


if __name__ == "__main__":
    unittest.main()
