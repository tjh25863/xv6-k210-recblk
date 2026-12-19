#!/usr/bin/env python3
"""Local fixed-newstyle NBD test backend for an ordinary raw disk image.

Wire protocol: https://github.com/NetworkBlockDevice/nbd/blob/master/doc/proto.md
The optional control socket takes one JSON object per connection. Commands are
{"op":"arm","action":"hold","command":"write","lba":42}, {"op":"status"}, and
{"op":"release","fail":false}. Omit lba to match any sector. Use action=error
to return EIO once. The gate stops a request after reading it off the socket,
before accessing the backing image or replying to the NBD client.
"""

import argparse
import asyncio
from dataclasses import dataclass
import errno
import json
import os
from pathlib import Path
import signal
import stat
import struct
import sys
import time


# NBD 协议魔数（固定新风格握手、选项协商、简单请求与回复帧头）。
NBD_MAGIC = 0x4E42444D41474943
NBD_OPTS_MAGIC = 0x49484156454F5054
NBD_REP_MAGIC = 0x0003E889045565A9
NBD_REQUEST_MAGIC = 0x25609513
NBD_REPLY_MAGIC = 0x67446698

# 握手与传输标志：支持 FLUSH 与 FUA（Force Unit Access）落盘语义。
FIXED_NEWSTYLE = 1
NO_ZEROES = 2
HAS_FLAGS = 1
SEND_FLUSH = 4
SEND_FUA = 8
CMD_FLAG_FUA = 1

# 选项协商阶段常量（支持 QEMU 常用的 OPT_GO/OPT_INFO 及旧式 OPT_EXPORT_NAME）。
OPT_EXPORT_NAME = 1
OPT_ABORT = 2
OPT_LIST = 3
OPT_INFO = 6
OPT_GO = 7
REP_ACK = 1
REP_SERVER = 2
REP_INFO = 3
REP_ERR_UNSUP = 0x80000001
REP_ERR_INVALID = 0x80000003
REP_ERR_UNKNOWN = 0x80000006
INFO_EXPORT = 0
INFO_BLOCK_SIZE = 3

# NBD 传输阶段命令编码与大端二进制帧结构（REQUEST 28B / REPLY 16B）。
READ, WRITE, DISC, FLUSH = range(4)
IO_NAMES = {READ: "read", WRITE: "write", FLUSH: "flush"}
REQUEST = struct.Struct(">IHHQQI")
REPLY = struct.Struct(">IIQ")
SECTOR_SIZE = 512
MAX_PAYLOAD = 32 * 1024 * 1024
TRANSMISSION_FLAGS = HAS_FLAGS | SEND_FLUSH | SEND_FUA


# 单次宿主机侧故障拦截规则：指定动作（hold 挂起 / error 直接返回 EIO）、I/O 命令与可选目标扇区 LBA。
@dataclass(frozen=True)
class Rule:
    action: str
    command: str
    lba: int | None = None

    def __post_init__(self):
        if self.action not in ("hold", "error") or self.command not in IO_NAMES.values():
            raise ValueError("expected hold/error and read/write/flush")
        if self.lba is not None and (
            type(self.lba) is not int or self.lba < 0 or self.command == "flush"
        ):
            raise ValueError("lba must be a nonnegative sector number for read/write")

    # 检查一次 NBD I/O 请求的命令与字节区间是否命中当前规则（lba 为 None 时匹配任意偏移）。
    def matches(self, command, offset, length):
        return self.command == command and (
            self.lba is None or offset <= self.lba * SECTOR_SIZE < offset + length
        )


# 一次性宿主机侧 I/O 拦截闸门：在写入/读取底层镜像文件之前拦截匹配请求，实现精确可控的超时与 EIO 注入。
class FaultGate:
    def __init__(self, dev_id, emit, max_hold_seconds=20):
        self.dev_id = dev_id
        self.emit = emit
        self.max_hold_seconds = max_hold_seconds
        self.rule = None
        self.pending = None
        self.release_signal = None

    # 武装一条拦截规则；同一时刻只允许存在一条已武装或在途拦截请求。
    def arm(self, rule):
        if self.rule is not None or self.pending is not None:
            raise RuntimeError("an injection is already armed or in flight")
        self.rule = rule
        self.emit("HOST_ARMED", dev_id=self.dev_id, **rule.__dict__)

    # 放行当前被挂起的请求：fail=False 继续执行真实磁盘 I/O，fail=True 直接向客户端返回 EIO。
    def release(self, fail=False):
        if self.release_signal is None or self.release_signal.done():
            raise RuntimeError("no held request to release")
        self.emit("HOST_RELEASE", dev_id=self.dev_id, fail=fail, **self.pending)
        self.release_signal.set_result(fail)

    def status(self):
        return {"armed": self.rule.__dict__ if self.rule else None, "held": self.pending}

    # NBD 请求拦截钩子：返回 True 表示立即向客户端返回 EIO，返回 False 表示继续执行底层镜像 I/O。
    async def intercept(self, command, offset, length, cookie):
        name = IO_NAMES[command]
        rule = self.rule
        if rule is None or not rule.matches(name, offset, length):
            return False
        # 规则为一次性触发，命中后立即消耗以免影响后续重放请求。
        self.rule = None
        fields = {"command": name, "lba": offset // SECTOR_SIZE, "length": length,
                  "cookie": f"{cookie:016x}"}
        if rule.action == "error":
            self.emit("HOST_IO_ERROR", dev_id=self.dev_id, **fields)
            return True
        # hold 动作：在真正读写底层文件前通过 Future 挂起协程，等待外部 release 或超时返回 EIO。
        self.pending = fields
        self.release_signal = asyncio.get_running_loop().create_future()
        self.emit("HOST_INFLIGHT", dev_id=self.dev_id, **fields)
        try:
            return await asyncio.wait_for(self.release_signal, self.max_hold_seconds)
        except TimeoutError:
            self.emit("HOST_HOLD_TIMEOUT", dev_id=self.dev_id, **fields)
            return True
        finally:
            self.pending = None
            self.release_signal = None


# 宿主机 JSONL 事件日志写入器（独立运行时输出到 stdout）。
class EventLog:
    def __init__(self, destination, run_id):
        self.destination = destination
        self.run_id = run_id
        self.sequence = 0

    def __call__(self, event, **fields):
        self.sequence += 1
        record = {"run_id": self.run_id, "seq": self.sequence, "source": "host",
                  "event": event, "dev_id": None, "req_id": None, "epoch": None,
                  "attempt": None, "hart": None, "status": None, "ts": time.monotonic_ns()}
        record.update(fields)
        print(json.dumps(record, ensure_ascii=False), file=self.destination, flush=True)


# 解析 NBD OPT_INFO / OPT_GO 载荷中的导出名及信息项列表。
def parse_info(data):
    if len(data) < 6:
        raise ValueError("short information request")
    name_length, = struct.unpack_from(">I", data)
    pos = 4 + name_length
    if len(data) < pos + 2:
        raise ValueError("short information request")
    count, = struct.unpack_from(">H", data, pos)
    if len(data) != pos + 2 + 2 * count:
        raise ValueError("bad information list size")
    return data[4:pos], struct.unpack_from(f">{count}H", data, pos + 2)


# 打包并发送一条 NBD 选项协商回复帧。
def opt_reply(writer, option, reply, data=b""):
    writer.write(struct.pack(">QIII", NBD_REP_MAGIC, option, reply, len(data)) + data)


# 本地异步 NBD 服务端上下文管理器：将单个原始磁盘镜像暴露为 Unix 套接字，并可选提供 JSON 控制套接字。
class NbdServer:
    def __init__(self, image, socket, gate, control=None):
        self.image = Path(image)
        self.socket = Path(socket)
        self.control = Path(control) if control is not None else None
        self.gate = gate
        self.listeners = []
        self.connections = set()
        self.paths = []
        self.fd = None
        self.size = 0

    # 打开扇区对齐的原始镜像文件并启动 NBD 数据与控制监听器。
    async def __aenter__(self):
        self.fd = os.open(self.image, os.O_RDWR)
        try:
            info = os.fstat(self.fd)
            if not stat.S_ISREG(info.st_mode) or not info.st_size or info.st_size % SECTOR_SIZE:
                raise ValueError(f"expected a nonempty sector-aligned raw file: {self.image}")
            self.size = info.st_size
            await self.listen(self.socket, self.handle_nbd)
            if self.control is not None:
                await self.listen(self.control, self.handle_control)
            return self
        except BaseException:
            await self.close()
            raise

    # 绑定 Unix 域套接字并跟踪全部活跃连接任务，以便退出时有序取消和清理套接字文件。
    async def listen(self, path, handler):
        # Some asyncio versions unlink an existing socket before binding. Preserve it.
        if os.path.lexists(path):
            raise FileExistsError(path)

        async def tracked(reader, writer):
            task = asyncio.current_task()
            self.connections.add(task)
            try:
                await handler(reader, writer)
            except (asyncio.IncompleteReadError, ConnectionError):
                pass
            finally:
                writer.close()
                try:
                    await writer.wait_closed()
                except ConnectionError:
                    pass
                finally:
                    self.connections.discard(task)

        self.listeners.append(await asyncio.start_unix_server(tracked, path=path))
        self.paths.append(path)

    # 停止监听、取消在途连接、删除套接字文件并关闭镜像文件描述符。
    async def close(self):
        for listener in self.listeners:
            listener.close()
        for listener in self.listeners:
            await listener.wait_closed()
        for task in self.connections.copy():
            task.cancel()
        if self.connections:
            await asyncio.gather(*self.connections, return_exceptions=True)
        for path in self.paths:
            path.unlink(missing_ok=True)
        if self.fd is not None:
            os.close(self.fd)
            self.fd = None

    async def __aexit__(self, *_):
        await self.close()

    # 处理控制套接字上的单行 JSON 指令（arm / release / status）。
    async def handle_control(self, reader, writer):
        try:
            line = await asyncio.wait_for(reader.readline(), 5)
            params = json.loads(line)
            if not isinstance(params, dict):
                raise ValueError("expected a JSON object")
            op = params.get("op")
            if op == "arm":
                self.gate.arm(Rule(params.get("action"), params.get("command"), params.get("lba")))
            elif op == "release":
                fail = params.get("fail", False)
                if type(fail) is not bool:
                    raise ValueError("fail must be a boolean")
                self.gate.release(fail)
            elif op != "status":
                raise ValueError("expected arm, release, or status")
            result = {"ok": True, **self.gate.status()}
        except (TimeoutError, RuntimeError, ValueError) as error:
            result = {"ok": False, "error": str(error)}
        writer.write(json.dumps(result).encode() + b"\n")
        await writer.drain()

    # 执行固定新风格 NBD 握手与选项协商，进入传输阶段返回 True，中止或协议错误返回 False。
    async def handshake(self, reader, writer):
        writer.write(struct.pack(">QQH", NBD_MAGIC, NBD_OPTS_MAGIC, FIXED_NEWSTYLE | NO_ZEROES))
        await writer.drain()
        flags, = struct.unpack(">I", await reader.readexactly(4))
        if not flags & FIXED_NEWSTYLE or flags & ~(FIXED_NEWSTYLE | NO_ZEROES):
            return False
        while True:
            magic, option, length = struct.unpack(">QII", await reader.readexactly(16))
            if magic != NBD_OPTS_MAGIC or length > 65536:
                return False
            data = await reader.readexactly(length)
            if option == OPT_EXPORT_NAME:
                if data:
                    return False
                writer.write(struct.pack(">QH", self.size, TRANSMISSION_FLAGS))
                if not flags & NO_ZEROES:
                    writer.write(bytes(124))
                await writer.drain()
                return True
            if option == OPT_ABORT:
                opt_reply(writer, option, REP_ACK)
                await writer.drain()
                return False
            if option == OPT_LIST and not data:
                opt_reply(writer, option, REP_SERVER, struct.pack(">I", 0))
                opt_reply(writer, option, REP_ACK)
            elif option in (OPT_INFO, OPT_GO):
                try:
                    name, requests = parse_info(data)
                except ValueError:
                    opt_reply(writer, option, REP_ERR_INVALID)
                else:
                    if name:
                        opt_reply(writer, option, REP_ERR_UNKNOWN)
                    else:
                        opt_reply(writer, option, REP_INFO,
                                  struct.pack(">HQH", INFO_EXPORT, self.size, TRANSMISSION_FLAGS))
                        if INFO_BLOCK_SIZE in requests:
                            opt_reply(writer, option, REP_INFO,
                                      struct.pack(">HIII", INFO_BLOCK_SIZE, 1, 4096, MAX_PAYLOAD))
                        opt_reply(writer, option, REP_ACK)
                        if option == OPT_GO:
                            await writer.drain()
                            return True
            else:
                opt_reply(writer, option, REP_ERR_UNSUP)
            await writer.drain()

    # 在工作线程中执行真正的 pread / pwrite / fsync 原始文件 I/O。
    def perform_io(self, command, flags, offset, length, payload):
        if command == READ:
            result = os.pread(self.fd, length, offset)
            if len(result) != length:
                raise OSError(errno.EIO, "short read from raw image")
            return result
        if command == WRITE:
            view = memoryview(payload)
            while view:
                count = os.pwrite(self.fd, view, offset)
                if not count:
                    raise OSError(errno.EIO, "short write to raw image")
                offset += count
                view = view[count:]
            if flags & CMD_FLAG_FUA:
                os.fsync(self.fd)
        elif command == FLUSH:
            os.fsync(self.fd)
        return b""

    # NBD 传输主循环：校验请求参数 -> 通过 FaultGate 拦截检查 -> 线程执行磁盘 I/O -> 回写响应帧。
    async def handle_nbd(self, reader, writer):
        if not await self.handshake(reader, writer):
            return
        while True:
            magic, flags, command, cookie, offset, length = REQUEST.unpack(
                await reader.readexactly(REQUEST.size))
            if magic != NBD_REQUEST_MAGIC or command == DISC or length > MAX_PAYLOAD:
                return
            payload = await reader.readexactly(length) if command == WRITE else b""
            error = 0
            data = b""
            if command not in IO_NAMES or flags & ~(CMD_FLAG_FUA if command == WRITE else 0):
                error = errno.EINVAL
            elif command == FLUSH and (offset or length):
                error = errno.EINVAL
            elif command != FLUSH and (not length or offset + length > self.size):
                error = errno.EINVAL
            elif await self.gate.intercept(command, offset, length, cookie):
                error = errno.EIO
            else:
                # Finish filesystem I/O before closing its file descriptor on cancellation.
                started = time.monotonic_ns() if command == FLUSH else None
                operation = asyncio.create_task(asyncio.to_thread(
                    self.perform_io, command, flags, offset, length, payload))
                try:
                    data = await asyncio.shield(operation)
                except asyncio.CancelledError:
                    await asyncio.gather(operation, return_exceptions=True)
                    raise
                except OSError:
                    error = errno.EIO
                # 每次真实 FLUSH 均向事件流记录宿主机 fsync 耗时，供 F04/F05 与 Ctrl-3 交叉核对落盘屏障次数。
                if started is not None:
                    self.gate.emit("HOST_NBD_FLUSH", dev_id=self.gate.dev_id,
                                   cookie=f"{cookie:016x}", status=error,
                                   elapsed_ns=time.monotonic_ns() - started)
            writer.write(REPLY.pack(NBD_REPLY_MAGIC, error, cookie) + data)
            await writer.drain()


# 独立运行模式：注册 SIGINT/SIGTERM 优雅退出并持续提供 NBD 与控制套接字服务。
async def serve(args):
    stop = asyncio.Event()
    for signum in (signal.SIGINT, signal.SIGTERM):
        asyncio.get_running_loop().add_signal_handler(signum, stop.set)
    emit = EventLog(sys.stdout, args.run_id)
    gate = FaultGate(args.dev_id, emit, args.max_hold_seconds)
    async with NbdServer(args.image, args.socket, gate, args.control):
        emit("HOST_LISTEN", dev_id=args.dev_id, socket=str(args.socket))
        await stop.wait()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path)
    parser.add_argument("--socket", type=Path, required=True)
    parser.add_argument("--control", type=Path, required=True)
    parser.add_argument("--dev-id", type=int, default=0)
    parser.add_argument("--run-id", default="manual")
    parser.add_argument("--max-hold-seconds", type=float, default=20)
    args = parser.parse_args()
    if sys.platform == "win32":
        parser.error("run with Linux Python, for example inside WSL")
    if not 0 < args.max_hold_seconds <= 300:
        parser.error("--max-hold-seconds must be in (0, 300]")
    asyncio.run(serve(args))


if __name__ == "__main__":
    main()
