import asyncio
import errno
import json
from pathlib import Path
import shutil
import struct
import tempfile
import unittest

from fault_nbd import (CMD_FLAG_FUA, FaultGate, FLUSH, NbdServer, NBD_MAGIC,
                       NBD_OPTS_MAGIC, NBD_REPLY_MAGIC, NBD_REQUEST_MAGIC,
                       READ, REPLY, REQUEST, Rule, WRITE)


# fault_nbd.py 宿主机侧 NBD 故障注入后端的异步单元测试套件。
class NbdTest(unittest.IsolatedAsyncioTestCase):
    # 为每个用例创建 4 KiB 临时原始磁盘镜像、启动 NbdServer 并完成 NBD 固定新风格握手。
    async def asyncSetUp(self):
        location = self.enterContext(tempfile.TemporaryDirectory())
        self.image = Path(location, "disk.img")
        self.image.write_bytes(bytes(4096))
        self.events = []
        self.gate = FaultGate(0, lambda name, **fields: self.events.append((name, fields)), 0.5)
        path = Path(location, "nbd.sock")
        self.control = Path(location, "ctl.sock")
        await self.enterAsyncContext(NbdServer(self.image, path, self.gate, self.control))
        self.reader, self.writer = await asyncio.open_unix_connection(path)
        self.addAsyncCleanup(self.writer.wait_closed)
        self.addCleanup(self.writer.close)
        hello = struct.unpack(">QQH", await self.reader.readexactly(18))
        self.assertEqual((NBD_MAGIC, NBD_OPTS_MAGIC, 3), hello)
        self.writer.write(struct.pack(">IQII", 3, NBD_OPTS_MAGIC, 1, 0))
        await self.writer.drain()
        self.assertEqual((4096, 13), struct.unpack(">QH", await self.reader.readexactly(10)))

    # 向 NBD 服务端发送一条传输阶段请求帧（含可选写载荷）。
    async def request(self, command, cookie, offset=0, length=0, flags=0, data=b""):
        self.writer.write(REQUEST.pack(NBD_REQUEST_MAGIC, flags, command, cookie,
                                       offset, length) + data)
        await self.writer.drain()

    # 读取一条 NBD 响应帧并校验响应魔数与可选读数据载荷。
    async def reply(self, length=0):
        header = await asyncio.wait_for(self.reader.readexactly(REPLY.size), 2)
        magic, err, cookie = REPLY.unpack(header)
        self.assertEqual(NBD_REPLY_MAGIC, magic)
        return cookie, err, await self.reader.readexactly(length if not err else 0)

    # 验证基础透传：带 FUA 的 WRITE、FLUSH、READ 与底层镜像字节一致。
    async def test_passthrough_and_flush(self):
        payload = b"z" * 512
        await self.request(WRITE, 31, 512, len(payload), CMD_FLAG_FUA, payload)
        self.assertEqual((31, 0, b""), await self.reply())
        await self.request(FLUSH, 32)
        self.assertEqual((32, 0, b""), await self.reply())
        await self.request(READ, 33, 512, 512)
        self.assertEqual((33, 0, payload), await self.reply(512))
        self.assertEqual(payload, self.image.read_bytes()[512:1024])

    # 验证 hold 规则在修改镜像前精确拦截目标 LBA，未命中请求正常放行，release 后数据落盘且事件顺序完整。
    async def test_hold_precedes_image_effect_and_release(self):
        self.gate.arm(Rule("hold", "write", 2))
        payload = b"z" * 512
        await self.request(WRITE, 42, 512, 512, data=payload)
        self.assertEqual((42, 0, b""), await self.reply())
        await self.request(WRITE, 43, 1024, 512, data=payload)
        with self.assertRaises(TimeoutError):
            await asyncio.wait_for(self.reader.readexactly(REPLY.size), 0.05)
        self.assertEqual(bytes(512), self.image.read_bytes()[1024:1536])
        self.gate.release()
        self.assertEqual((43, 0, b""), await self.reply())
        self.assertEqual(payload, self.image.read_bytes()[1024:1536])
        self.assertEqual(["HOST_ARMED", "HOST_INFLIGHT", "HOST_RELEASE"],
                         [name for name, _ in self.events])

    # 验证通过控制套接字武装的 error 规则仅一次性返回 EIO，后续同扇区读自动恢复正常。
    async def test_control_error_is_one_shot(self):
        reader, writer = await asyncio.open_unix_connection(self.control)
        writer.write(b'{"op":"arm","action":"error","command":"read","lba":2}\n')
        await writer.drain()
        self.assertIn(b'"ok": true', await reader.readline())
        writer.close()
        await writer.wait_closed()
        await self.request(READ, 43, 1024, 512)
        self.assertEqual((43, errno.EIO, b""), await self.reply(512))
        await self.request(READ, 44, 1024, 512)
        self.assertEqual((44, 0, bytes(512)), await self.reply(512))

    # 验证 hold 超时后返回 EIO 且不会污染原始镜像内容，同时记录 HOST_HOLD_TIMEOUT。
    async def test_hold_timeout_does_not_mutate(self):
        self.gate.arm(Rule("hold", "write"))
        await self.request(WRITE, 31, 512, 512, data=b"z" * 512)
        self.assertEqual((31, errno.EIO, b""), await self.reply())
        self.assertEqual(bytes(4096), self.image.read_bytes())
        self.assertEqual("HOST_HOLD_TIMEOUT", self.events[-1][0])

    # 若环境装有 qemu-system-riscv64，通过 QMP qemu-io 验证真实 QEMU 客户端的 NBD 协议互操作性。
    @unittest.skipUnless(shutil.which("qemu-system-riscv64"), "requires QEMU to test wire compatibility")
    async def test_qemu_nbd_client(self):
        qemu = await asyncio.create_subprocess_exec(
            "qemu-system-riscv64", "-machine", "virt", "-bios", "none", "-S",
            "-display", "none", "-serial", "none", "-qmp", "stdio",
            "-drive", f"if=none,id=d,driver=nbd,server.type=unix,server.path={self.control.parent / 'nbd.sock'},"
            "cache=none,aio=threads", stdin=asyncio.subprocess.PIPE, stdout=asyncio.subprocess.PIPE,
            stderr=asyncio.subprocess.STDOUT)
        self.addAsyncCleanup(self.stop_qemu, qemu)
        greeting = await asyncio.wait_for(qemu.stdout.readline(), 5)
        self.assertIn("QMP", json.loads(greeting))
        await self.qmp(qemu, "qmp_capabilities")
        await self.qmp(qemu, "human-monitor-command",
                       {"command-line": 'qemu-io d "write -P 0x5a 512 512"'})
        await self.qmp(qemu, "human-monitor-command", {"command-line": 'qemu-io d "flush"'})
        self.assertEqual(b"Z" * 512, self.image.read_bytes()[512:1024])

    # 向 QEMU QMP 发送单条 JSON 指令并忽略异步事件直到收到 return 响应。
    async def qmp(self, process, command, params=None):
        process.stdin.write(json.dumps({"execute": command, "arguments": params or {}}).encode() + b"\n")
        await process.stdin.drain()
        while True:
            line = await asyncio.wait_for(process.stdout.readline(), 5)
            self.assertTrue(line, "QEMU exited before replying")
            if not line.startswith(b"{"):
                continue
            response = json.loads(line)
            if "event" not in response:
                self.assertIn("return", response)
                return response["return"]

    async def stop_qemu(self, process):
        if process.returncode is None:
            process.terminate()
        await process.wait()


if __name__ == "__main__":
    unittest.main()
