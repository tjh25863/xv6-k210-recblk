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


NBD_MAGIC = 0x4E42444D41474943
NBD_OPTS_MAGIC = 0x49484156454F5054
NBD_REP_MAGIC = 0x0003E889045565A9
NBD_REQUEST_MAGIC = 0x25609513
NBD_REPLY_MAGIC = 0x67446698

FIXED_NEWSTYLE = 1
NO_ZEROES = 2
HAS_FLAGS = 1
SEND_FLUSH = 4
SEND_FUA = 8
CMD_FLAG_FUA = 1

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

READ, WRITE, DISC, FLUSH = range(4)
IO_NAMES = {READ: "read", WRITE: "write", FLUSH: "flush"}
REQUEST = struct.Struct(">IHHQQI")
REPLY = struct.Struct(">IIQ")
SECTOR_SIZE = 512
MAX_PAYLOAD = 32 * 1024 * 1024
TRANSMISSION_FLAGS = HAS_FLAGS | SEND_FLUSH | SEND_FUA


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

    def matches(self, command, offset, length):
        return self.command == command and (
            self.lba is None or offset <= self.lba * SECTOR_SIZE < offset + length
        )


class FaultGate:
    def __init__(self, dev_id, emit, max_hold_seconds=20):
        self.dev_id = dev_id
        self.emit = emit
        self.max_hold_seconds = max_hold_seconds
        self.rule = None
        self.pending = None
        self.release_signal = None

    def arm(self, rule):
        if self.rule is not None or self.pending is not None:
            raise RuntimeError("an injection is already armed or in flight")
        self.rule = rule
        self.emit("HOST_ARMED", dev_id=self.dev_id, **rule.__dict__)

    def release(self, fail=False):
        if self.release_signal is None or self.release_signal.done():
            raise RuntimeError("no held request to release")
        self.emit("HOST_RELEASE", dev_id=self.dev_id, fail=fail, **self.pending)
        self.release_signal.set_result(fail)

    def status(self):
        return {"armed": self.rule.__dict__ if self.rule else None, "held": self.pending}

    async def intercept(self, command, offset, length, cookie):
        name = IO_NAMES[command]
        rule = self.rule
        if rule is None or not rule.matches(name, offset, length):
            return False
        self.rule = None
        fields = {"command": name, "lba": offset // SECTOR_SIZE, "length": length,
                  "cookie": f"{cookie:016x}"}
        if rule.action == "error":
            self.emit("HOST_IO_ERROR", dev_id=self.dev_id, **fields)
            return True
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


def opt_reply(writer, option, reply, data=b""):
    writer.write(struct.pack(">QIII", NBD_REP_MAGIC, option, reply, len(data)) + data)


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
                if started is not None:
                    self.gate.emit("HOST_NBD_FLUSH", dev_id=self.gate.dev_id,
                                   cookie=f"{cookie:016x}", status=error,
                                   elapsed_ns=time.monotonic_ns() - started)
            writer.write(REPLY.pack(NBD_REPLY_MAGIC, error, cookie) + data)
            await writer.drain()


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
