#!/usr/bin/env python3
"""Run the RecBlk fault matrix and retain guest/host evidence for each case."""

import argparse
import asyncio
from contextlib import AsyncExitStack
import hashlib
import json
import os
from pathlib import Path
import random
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import time
import uuid

from fault_nbd import FaultGate, NbdServer, Rule


# 仓库根目录、10 项标准故障验证矩阵（F00..F09）及串口结构化日志解析正则。
ROOT = Path(__file__).resolve().parents[2]
CASES = tuple(f"F{i:02d}" for i in range(10))
PROMPT = re.compile(r"-> [^\n]* \$ ")                                            # xv6 shell 提示符
EVT = re.compile(r"\[EVT\]\s*(\{.*?\})")                                         # 内核事件 JSON 载荷
RECEIPT = r"off=(\d+) len=(\d+) txn=(\d+) crc=([0-9a-fA-F]{8})\n"                # RecFS 回执/崩溃坐标
ACK = re.compile(r"GUEST_TLB_ACK hart=(\d+) mask=(\d+)")                         # 多核 TLB 击落确认掩码
DEVICE = (r"DEV0 state=(\w+) epoch=(\d+) pid=\d+ req=0x[0-9a-fA-F]+ attempt=(\d+) "
          r"queued=(\d+) retired=(\d+) quarantine=(\d+) freed=(\d+) "
          r"rejected=(\d+) recoveries=(\d+) ")                                   # drvtop DEV0 快照行
SAMPLE = re.compile(r"BLKVERIFY_SAMPLE index=(\d+) sector=(\d+) elapsed_us=(\d+)") # 微基准单次延迟样本


# 单个测试用例断言失败时抛出的受控异常，由 run_cases 捕获并记为 FAIL。
class CaseError(Exception):
    pass


# 断言辅助：条件不成立时抛出带定位信息的 CaseError。
def require(condition, message):
    if not condition:
        raise CaseError(message)


# 计算指定文件的 SHA-256 十六进制摘要，用于记录镜像与内核/BIOS 指纹。
def sha256(path):
    with path.open("rb") as handle:
        return hashlib.file_digest(handle, "sha256").hexdigest()


def verifier_lba(path):
    """Find the sector at file offset 512 via the FAT and root directory."""
    with path.open("rb") as image:
        boot = image.read(512)
        bytes_per_sector, sectors_per_cluster, reserved, fats = struct.unpack_from("<HBHB", boot, 11)
        sectors_per_fat, _, _, root = struct.unpack_from("<IHHI", boot, 36)
        require(bytes_per_sector == 512 and sectors_per_cluster > 0 and reserved > 0 and fats > 0,
                "invalid FAT32 geometry in verifier image")
        data_start = reserved + fats * sectors_per_fat

        def next_cluster(cluster):
            image.seek(reserved * 512 + cluster * 4)
            entry = image.read(4)
            require(len(entry) == 4, "short FAT entry")
            return struct.unpack("<I", entry)[0] & 0x0FFFFFFF

        seen = set()
        while 2 <= root < 0x0FFFFFF8 and root not in seen:
            seen.add(root)
            image.seek((data_start + (root - 2) * sectors_per_cluster) * 512)
            entries = image.read(sectors_per_cluster * 512)
            for offset in range(0, len(entries), 32):
                entry = entries[offset:offset + 32]
                if entry[:11] != b"RECBLK  DAT":
                    continue
                high, = struct.unpack_from("<H", entry, 20)
                low, size = struct.unpack_from("<HI", entry, 26)
                cluster = (high << 16) | low
                relative = 1
                if sectors_per_cluster == 1:
                    cluster = next_cluster(cluster)
                    relative = 0
                require(size >= 1024 and 2 <= cluster < 0x0FFFFFF8, "invalid RECBLK.DAT cluster")
                return data_start + (cluster - 2) * sectors_per_cluster + relative
            root = next_cluster(root)
    raise CaseError("could not locate RECBLK.DAT in the FAT32 root directory")


# 宿主机与客体融合事件时间线：统一按单调捕获序号写入 events.jsonl，并支持按事件名与字段异步等待。
class Journal:
    def __init__(self, run_id, destination, timeout):
        self.run_id = run_id
        self.destination = destination
        self.timeout = timeout
        self.events = []
        self.changed = asyncio.Event()
        self.boot = 0

    # 唤醒当前所有等待新事件或新串口输出的协程，并重置事件对象。
    def signal(self):
        self.changed.set()
        self.changed = asyncio.Event()

    # 追加一条带全局 capture_seq 与单调纳秒时间戳的 JSONL 记录。
    def record(self, event, **fields):
        captured = time.monotonic_ns()
        sequence = len(self.events) + 1
        entry = dict(seq=sequence, source="host", event=event, dev_id=None, req_id=None,
                     epoch=None, attempt=None, hart=None, status=None, ts=captured)
        entry.update(fields)
        entry.update(run_id=self.run_id, capture_ns=captured, capture_seq=sequence, boot=self.boot)
        self.events.append(entry)
        print(json.dumps(entry, ensure_ascii=False), file=self.destination, flush=True)
        self.signal()
        return entry

    # 从事件下标 start 起阻塞等待第一条满足全部 requirements 字段约束的指定事件。
    async def expect(self, event, start=0, **requirements):
        async def observe():
            offset = start
            while True:
                for entry in self.events[offset:]:
                    if entry["event"] == event and all(entry.get(key) == value
                                                       for key, value in requirements.items()):
                        return entry
                offset = len(self.events)
                await self.changed.wait()

        try:
            return await asyncio.wait_for(observe(), self.timeout)
        except TimeoutError as error:
            raise CaseError(f"missing event {event} {requirements}") from error


# QEMU 客体进程封装：管理启动/停止、持续采集串口日志并解析 [EVT] 事件、向控制台下发命令。
class Guest:
    def __init__(self, command, directory, journal):
        self.command = command
        self.directory = directory
        self.journal = journal
        self.output = ""
        self.exited = False

    async def __aenter__(self):
        self.journal.boot += 1
        self.journal.record("HOST_QEMU_BOOT", command=self.command)
        self.serial = (self.directory / f"serial-{self.journal.boot:02d}.log").open("wb")
        try:
            self.process = await asyncio.create_subprocess_exec(
                *self.command, cwd=ROOT, stdin=asyncio.subprocess.PIPE,
                stdout=asyncio.subprocess.PIPE, stderr=asyncio.subprocess.STDOUT)
        except BaseException:
            self.serial.close()
            raise
        self.reader = asyncio.create_task(self.read_serial())
        return self

    async def __aexit__(self, *_):
        if self.process.returncode is None:
            try:
                self.process.terminate()
            except ProcessLookupError:
                pass
            try:
                await asyncio.wait_for(self.process.wait(), 5)
            except TimeoutError:
                self.process.kill()
                await self.process.wait()
        try:
            await self.reader
        finally:
            self.serial.close()
        self.journal.record("HOST_QEMU_STOP", status=self.process.returncode)

    # 后台串口读取任务：原始字节落盘至 serial-XX.log，同时提取内核 [EVT] 与 SMP TLB 掩码事件。
    async def read_serial(self):
        pending = ""
        while chunk := await self.process.stdout.read(4096):
            self.serial.write(chunk)
            self.serial.flush()
            data = chunk.decode("utf-8", errors="replace").replace("\r", "")
            self.output += data
            lines = (pending + data).split("\n")
            pending = lines.pop()
            for line in lines:
                ack = ACK.search(line)
                if ack:
                    self.journal.record("GUEST_TLB_MASK", source="guest", hart=int(ack[1]), mask=int(ack[2]))
                for candidate in EVT.finditer(line):
                    try:
                        fields = json.loads(candidate[1])
                        event = fields.pop("event")
                    except (ValueError, KeyError):
                        continue
                    fields["source"] = "guest"
                    self.journal.record(event, **fields)
            self.journal.signal()
        self.exited = True
        self.journal.signal()

    # 向客体串口发送一条 shell 命令并返回发送时刻的串口输出偏移，供后续 expect 限定搜索起点。
    async def send(self, command):
        position = len(self.output)
        self.journal.record("HOST_CONSOLE_COMMAND", command=command)
        try:
            self.process.stdin.write((command + "\n").encode())
            await self.process.stdin.drain()
        except ConnectionError as error:
            raise CaseError("QEMU closed its serial input") from error
        return position

    # 发送控制字符 Ctrl-R（0x12），触发 manual 对照策略下的控制台人工恢复释放。
    async def manual_recover(self):
        self.journal.record("HOST_MANUAL_RECOVER", command="Ctrl-R")
        self.process.stdin.write(b"\x12")
        await self.process.stdin.drain()

    # 等待串口输出匹配指定正则；若期间客体提前退出或触发 kernel panic 则立即报错。
    async def expect(self, pattern, start=0, timeout=None):
        regex = re.compile(pattern) if isinstance(pattern, str) else pattern

        async def observe():
            while True:
                match = regex.search(self.output, start)
                if match:
                    return match
                if self.exited or "panic:" in self.output[start:]:
                    raise CaseError(f"guest stopped before {regex.pattern!r}: {self.output[-800:]!r}")
                await self.journal.changed.wait()

        try:
            return await asyncio.wait_for(observe(), timeout or self.journal.timeout)
        except TimeoutError as error:
            raise CaseError(f"missing serial {regex.pattern!r}: {self.output[-800:]!r}") from error

    # 执行一条客体命令，依次等待预期成功标记与下一次 shell 提示符返回。
    async def command_ok(self, command, marker, timeout=None):
        start = await self.send(command)
        match = await self.expect(marker, start, timeout)
        await self.expect(PROMPT, match.end(), timeout)
        return match

    # 从 Linux /proc/<pid>/stat 读取 QEMU 进程累计用户态+内核态 CPU 秒数，用于性能对照采集。
    def cpu_seconds(self):
        try:
            data = Path(f"/proc/{self.process.pid}/stat").read_text().rsplit(")", 1)[1].split()
            return (int(data[11]) + int(data[12])) / os.sysconf("SC_CLK_TCK")
        except (OSError, ValueError, IndexError):
            return None


# 单用例实验执行器：为每个用例准备独立的 FAT32/RecFS 镜像副本及双 NBD 后端，并编排 F00..F09 验证流程。
class Experiment:
    def __init__(self, args, case, directory, scratch, journal):
        self.args = args
        self.case = case
        self.directory = directory
        self.journal = journal
        self.fat = scratch / "fat.img"
        self.rec = scratch / "rec.img"
        self.sockets = (scratch / "d0", scratch / "d1")
        self.gates = [FaultGate(n, journal.record, max_hold_seconds=args.timeout + 10)
                      for n in range(2)]
        self.random = random.Random(args.seed)

    # 构造禁用 legacy 的 VirtIO-MMIO v2 双盘 QEMU 命令行（两块盘分别通过 Unix NBD 挂载）。
    def guest(self):
        args = self.args
        command = [args.qemu, "-machine", "virt", "-cpu", "rv64,pmp=false",
                   "-smp", str(args.cpus), "-m", f"{args.ram_mb}M",
                   "-display", "none", "-monitor", "none", "-serial", "stdio", "-no-reboot",
                   "-bios", str(args.bios), "-kernel", str(args.kernel), "-global",
                   "virtio-mmio.force-legacy=false"]
        for n, socket in enumerate(self.sockets):
            command.extend(["-drive", f"driver=nbd,server.type=unix,server.path={socket},"
                            f"cache=none,aio=threads,if=none,id=x{n}",
                            "-device", f"virtio-blk-device,drive=x{n},bus=virtio-mmio-bus.{n}"])
        return Guest(command, self.directory, self.journal)

    # 以下辅助方法封装客体侧 blkverify / drvtop 常用交互指令。
    async def seed(self, guest):
        await guest.expect(PROMPT)
        await guest.command_ok("blkverify seed", "BLKVERIFY_SEED OK")

    async def write(self, guest, value):
        await guest.command_ok(f"blkverify write {value}", f"BLKVERIFY_WRITE value={value} OK")

    async def check(self, guest, value):
        await guest.command_ok(f"blkverify check {value}", f"BLKVERIFY_CHECK value={value} OK")

    async def fault(self, guest, mode):
        await guest.command_ok(f"drvtop fault 0 {mode}", f"FAULT_ARMED dev=0 mode={mode}")

    async def device(self, guest):
        result = await guest.command_ok("drvtop", DEVICE)
        fields = ("state", "epoch", "attempt", "queued", "retired", "quarantine", "freed",
                  "rejected", "recoveries")
        return dict(zip(fields, (result[1], *(int(value) for value in result.groups()[1:]))))

    # F00 基线回归：验证正常写入、冷重启持久化校验，并按参数可选采集微基准与运行 usertests。
    async def f00(self):
        value = self.random.randint(1, 2147483647)
        async with self.guest() as guest:
            await self.seed(guest)
            await self.write(guest, value)
            if self.args.bench_samples:
                await self.bench(guest, "sequential")
                await self.bench(guest, "random")
        async with self.guest() as guest:
            await guest.expect(PROMPT)
            await self.check(guest, value)
            if not self.args.skip_usertests:
                await guest.command_ok("usertests", "ALL TESTS PASSED",
                                       timeout=max(180, self.args.timeout))

    # 在客体内运行顺序或随机微基准并将逐样本延迟与窗口耗时写入事件流，供 bench_plot.py 生成 Ctrl-1。
    async def bench(self, guest, layout):
        count = self.args.bench_samples
        cpu_start = guest.cpu_seconds()
        start = time.monotonic_ns()
        output = await guest.send(f"blkverify bench {layout} {count}")
        result = await guest.expect(f"BLKVERIFY_BENCH layout={layout} count={count} OK", output)
        cpu_end = guest.cpu_seconds()
        wall_ns = time.monotonic_ns() - start
        await guest.expect(PROMPT, result.end())
        samples = [tuple(map(int, item.groups())) for item in SAMPLE.finditer(guest.output[output:result.start()])]
        require([sample[0] for sample in samples] == list(range(count)),
                f"incomplete {layout} guest latency samples")
        for index, sector, elapsed_us in samples:
            self.journal.record("HOST_IO_SAMPLE", layout=layout, index=index, sector=sector,
                                logical_bytes=512, elapsed_us=elapsed_us)
        cpu_seconds = None if cpu_start is None or cpu_end is None else cpu_end - cpu_start
        self.journal.record("HOST_IO_WINDOW", layout=layout, elapsed_ns=wall_ns, cpu_seconds=cpu_seconds)

    # 严格验证一次完整的故障恢复事件顺序不变量：
    # FREEZE -> REVOKE -> TLB_ACK（多核须含全核掩码）-> ENTER_RESET ->（放行 NBD）->
    # RESET_CONFIRMED -> DMA_FREE（页数守恒）-> REPLAY（epoch+1, attempt=2）-> 单次 COMPLETE -> READY。
    async def replay(self, start, held):
        expect = self.journal.expect
        freeze = await expect("GUEST_FREEZE", start, dev_id=0)
        epoch = freeze["epoch"]
        revoke = await expect("GUEST_REVOKE", freeze["capture_seq"], dev_id=0, epoch=epoch)
        ack = await expect("GUEST_TLB_ACK", revoke["capture_seq"], dev_id=0, epoch=epoch)
        if self.args.cpus >= 2:
            mask = (1 << self.args.cpus) - 1
            require(any(entry["event"] == "GUEST_TLB_MASK" and entry.get("mask") == mask
                        for entry in self.journal.events[revoke["capture_seq"]:ack["capture_seq"]]),
                    "missing SMP TLB acknowledgements")
        reset = await expect("GUEST_ENTER_RESET", ack["capture_seq"], dev_id=0, epoch=epoch)
        require(revoke.get("pages", 0) > 0, "revoke event lacks isolated DMA pages")
        position = reset["capture_seq"]
        if held:
            require(held["capture_seq"] < freeze["capture_seq"], "driver freeze preceded the NBD hold")
            require(freeze.get("op") == 2 and freeze.get("lba") == held["lba"]
                    and freeze.get("bytes") == held["length"], "guest freeze refers to a different NBD request")
            self.gates[0].release()
            release = self.journal.events[-1]
            require(release["event"] == "HOST_RELEASE" and release["cookie"] == held["cookie"],
                    "release did not match the NBD in-flight request")
            position = release["capture_seq"]
        confirm = await expect("GUEST_RESET_CONFIRMED", position, dev_id=0, epoch=epoch)
        free = await expect("GUEST_DMA_FREE", confirm["capture_seq"], dev_id=0, epoch=epoch)
        require(free.get("pages") == revoke["pages"], "DMA pages were not returned after reset")
        req_id = freeze.get("req_id")
        require(isinstance(req_id, int) and req_id > 0, "fault did not interrupt an active request")
        replay = await expect("GUEST_REPLAY", free["capture_seq"], dev_id=0,
                              epoch=epoch + 1, req_id=req_id, attempt=2)
        require(all(replay.get(key) == freeze.get(key) for key in ("op", "lba", "bytes")),
                "replay changed the original operation's range")
        complete = await expect("GUEST_COMPLETE", replay["capture_seq"], dev_id=0,
                                epoch=epoch + 1, req_id=req_id, attempt=2, status=0)
        ready = await expect("GUEST_READY", complete["capture_seq"], dev_id=0, epoch=epoch + 1)
        completions = [entry for entry in self.journal.events[start:ready["capture_seq"]]
                       if entry["event"] == "GUEST_COMPLETE" and entry["req_id"] == req_id]
        require(len(completions) == 1, "logical request completed more than once")
        return revoke

    # 触发一次指定模式（host NBD 挂起 / recv 崩溃 / cpl 崩溃）的写故障并校验自动重放与写成功。
    async def one_replay(self, guest, mode, value):
        start = len(self.journal.events)
        if mode == "host":
            lba = self.args.lba if self.args.lba is not None else verifier_lba(self.fat)
            self.gates[0].arm(Rule("hold", "write", lba))
            output = await guest.send(f"blkverify write {value}")
            held = await self.journal.expect("HOST_INFLIGHT", start, dev_id=0, command="write")
        else:
            await self.fault(guest, mode)
            output = await guest.send(f"blkverify write {value}")
            await self.journal.expect("GUEST_FAULT", start, dev_id=0, status={"recv": 1, "cpl": 2}[mode])
            held = None
        revoke = await self.replay(start, held)
        match = await guest.expect(f"BLKVERIFY_WRITE value={value} OK", output)
        await guest.expect(PROMPT, match.end())
        return revoke

    # F01（recv 崩溃）与 F03（cpl 崩溃）共用流程：初始化 -> 故障恢复重放 -> 读回逐字节校验。
    async def fault_replay(self, mode):
        async with self.guest() as guest:
            await self.seed(guest)
            value = self.random.randint(1, 2147483647)
            await self.one_replay(guest, mode, value)
            await self.check(guest, value)

    # F02 在途写超时与 Ctrl-2 策略对照：默认 replay 自动透明完成；discard/manual 对照则放弃在途请求（manual 需 Ctrl-R 放行）。
    async def f02(self):
        if self.args.strategy == "replay":
            return await self.fault_replay("host")
        async with self.guest() as guest:
            await self.seed(guest)
            await self.fault(guest, self.args.strategy)
            start = len(self.journal.events)
            lba = self.args.lba if self.args.lba is not None else verifier_lba(self.fat)
            self.gates[0].arm(Rule("hold", "write", lba))
            value = self.random.randint(1, 2147483647)
            output = await guest.send(f"blkverify write {value}")
            expect = self.journal.expect
            held = await expect("HOST_INFLIGHT", start, dev_id=0, command="write")
            freeze = await expect("GUEST_FREEZE", held["capture_seq"], dev_id=0)
            epoch, req_id = freeze["epoch"], freeze["req_id"]
            reset = await expect("GUEST_ENTER_RESET", freeze["capture_seq"], dev_id=0, epoch=epoch)
            self.gates[0].release()
            released = self.journal.events[-1]
            require(released["cookie"] == held["cookie"] and req_id > 0 and
                    freeze.get("lba") == held["lba"] and freeze.get("bytes") == held["length"],
                    "the control did not interrupt the selected NBD request")
            done = await expect("GUEST_DMA_FREE", reset["capture_seq"], dev_id=0, epoch=epoch)
            dropped = await expect("GUEST_DROP", done["capture_seq"], dev_id=0, req_id=req_id, status=-2)
            position = dropped["capture_seq"]
            if self.args.strategy == "manual":
                paused = await expect("GUEST_MANUAL_WAIT", position, dev_id=0)
                await guest.manual_recover()
                released = await expect("GUEST_MANUAL_RELEASE", paused["capture_seq"], dev_id=0)
                position = released["capture_seq"]
            ready = await expect("GUEST_READY", position, dev_id=0, epoch=epoch + 1)
            require(not any(entry["event"] == "GUEST_REPLAY" and entry["req_id"] == req_id
                            for entry in self.journal.events[start:ready["capture_seq"]]),
                    "control replayed an in-flight request that should have been abandoned")
            failed = await guest.expect("BLKVERIFY_ERROR", output)
            await guest.expect(PROMPT, failed.end())

    # 调用离线真值预言机 imagecheck.py 校验 RecFS 原始镜像并把报告记入事件流。
    async def oracle(self, **fields):
        command = [sys.executable, str(ROOT / "tools" / "recovery" / "imagecheck.py"), str(self.rec)]
        for name, value in fields.items():
            command.append("--" + name.replace("_", "-"))
            if value is not True:
                command.append(str(value))
        result = await asyncio.to_thread(subprocess.run, command, capture_output=True, text=True)
        require(result.returncode == 0, f"offline imagecheck failed: {result.stderr or result.stdout}")
        report = json.loads(result.stdout)
        self.journal.record("HOST_IMAGECHECK", report=report)
        return report

    # F04（after-prepare 崩溃）与 F05（after-commit 崩溃）持久回执验证：
    # 核对宿主机真实 NBD FLUSH 次数、离线镜像校验、冷重启同 OpKey 重试幂等性及载荷冲突拒绝（以及无去重反例对照）。
    async def durable(self, stage):
        identity = self.directory / "client-request.json"
        with identity.open("w", encoding="utf-8") as handle:
            json.dump({"key": [7, 1, 1], "payload": f"recblk-{self.args.seed}"}, handle)
            handle.flush()
            os.fsync(handle.fileno())
        request = json.loads(identity.read_text(encoding="utf-8"))
        client, session, sequence = request["key"]
        payload = request["payload"]
        append = f"recfsctl append {client} {session} {sequence} {payload}"
        expected = r"\[RECFS_RECEIPT\]\s+" + RECEIPT
        async with self.guest() as guest:
            await guest.expect(PROMPT)
            await guest.expect(r"\[RECFS_READY\]")
            injection_start = len(self.journal.events)
            start = await guest.send(f"{append} {stage}")
            hook = await guest.expect(rf"\[RECFS_CRASH\]\s+{stage}\s+{RECEIPT}", start)
            prompt = await guest.expect(PROMPT, hook.end())
            receipt = hook.groups()
            flushes = [item for item in self.journal.events[injection_start:]
                       if item["event"] == "HOST_NBD_FLUSH" and item["dev_id"] == 1 and item["status"] == 0]
            require(len(flushes) == (1 if stage == "after-prepare" else 2),
                    "NBD trace does not agree with the guest durability hook")
            self.journal.record("HOST_RECFS_APPEND_FLUSH", durations_ns=[item["elapsed_ns"] for item in flushes])
            require("[RECFS_RECEIPT]" not in guest.output[start:prompt.start()],
                    "faulted append returned a receipt before recovery")
            if stage == "after-commit" and not self.args.without_dedup:
                await guest.expect(r"\[RECFS_READY\]", hook.end())
                retry = await guest.command_ok(append, expected)
                require(receipt == retry.groups(), "service restart changed the committed receipt")
        image_fields = dict(expect_key=f"{client}:{session}:{sequence}", expect_payload=payload, expect_count=1)
        if stage == "after-prepare":
            report = await self.oracle(expect_count=0)
            tail = report["uncommitted_tail"] or {}
            require(tail.get("valid") and tail["key"] == request["key"] and
                    tail["payload_hex"] == payload.encode().hex(), "oracle found no matching durable prepare")
        else:
            await self.oracle(**image_fields)
        restarted = json.loads(identity.read_text(encoding="utf-8"))
        require(restarted == request, "saved client identity changed across cold boot")
        async with self.guest() as guest:
            await guest.expect(PROMPT)
            await guest.expect(r"\[RECFS_READY\]")
            start = time.monotonic_ns()
            retry = await guest.command_ok(append, expected)
            self.journal.record("HOST_RECFS_RETRY", elapsed_ns=time.monotonic_ns() - start,
                                original_receipt=receipt == retry.groups())
            if self.args.without_dedup:
                old_off, old_len, old_txn, old_crc = receipt
                off, length, txn, crc = retry.groups()
                require((int(off), int(txn), length, crc) ==
                        (int(old_off) + int(old_len), int(old_txn) + 1, old_len, old_crc),
                        "the disabled-dedup variant did not append a second identical record")
            else:
                require(receipt == retry.groups(), "cold boot changed the original append coordinates")
                await guest.command_ok(f"recfsctl append {client} {session} {sequence} changed-payload",
                                       r"\[RECFS_ERROR\]\s+status=-4\b")
        if self.args.without_dedup:
            report = await self.oracle(allow_duplicate_keys=True, expect_count=2)
            require(report["duplicate_keys"] == [request["key"]] and
                    all(record["payload_hex"] == payload.encode().hex() for record in report["receipts"]),
                    "offline oracle did not find two appends with the same key and payload")
        else:
            await self.oracle(**image_fields)
        shutil.copyfile(self.rec, self.directory / "recfs.img")

    # F06 过时/重复回执拒收：验证旧 epoch 与重复回执均触发 GUEST_REJECT_CPL，且驱动世代号不受破坏。
    async def f06(self):
        async with self.guest() as guest:
            await self.seed(guest)
            before = await self.device(guest)
            start = len(self.journal.events)
            await self.fault(guest, "stale")
            value = self.random.randint(1, 2147483647)
            await self.write(guest, value)
            first = await self.journal.expect("GUEST_REJECT_CPL", start, dev_id=0)
            second = await self.journal.expect("GUEST_REJECT_CPL", first["capture_seq"], dev_id=0)
            require(first.get("provided_req_id") == second.get("provided_req_id") == first["req_id"] and
                    first.get("provided_epoch") == first["epoch"] - 1 and
                    second.get("provided_epoch") == first["epoch"] and
                    first.get("provided_attempt") == second.get("provided_attempt") == first["attempt"],
                    "rejected messages do not show an old generation followed by a current duplicate")
            await self.check(guest, value)
            after = await self.device(guest)
            require(after["rejected"] == before["rejected"] + 2 and after["epoch"] == before["epoch"],
                    "stale/duplicate rejection did not leave the generation intact")

    # F07 复位超时失活隔离：验证硬件无法确认复位时进入 UNAVAILABLE、永久隔离 3 个 DMA 页不回收、
    # FAT32 降级只读，同时后台心跳进程不受阻塞持续运行。
    async def f07(self):
        async with self.guest() as guest:
            await self.seed(guest)
            heartbeat = await guest.send("blkverify heartbeat 200 &")
            await guest.expect(PROMPT, heartbeat)
            await guest.expect(r"HEARTBEAT n=1\b", heartbeat)
            await self.fault(guest, "reset-timeout")
            start = len(self.journal.events)
            lba = self.args.lba if self.args.lba is not None else verifier_lba(self.fat)
            self.gates[0].arm(Rule("hold", "write", lba))
            value = self.random.randint(1, 2147483647)
            output = await guest.send(f"blkverify write {value}")
            held = await self.journal.expect("HOST_INFLIGHT", start, dev_id=0)
            failed = await self.journal.expect("GUEST_ENTER_UNAVAILABLE", held["capture_seq"], dev_id=0)
            require(failed.get("pages", 0) == 3 and failed["status"] == -6 and
                    not any(item["event"] == "GUEST_DMA_FREE" and item["dev_id"] == 0
                            for item in self.journal.events[start:failed["capture_seq"]]),
                    "reset timeout did not retain its unconfirmed DMA pages")
            self.gates[0].release(fail=True)
            read_only = await guest.expect("FAT32_READ_ONLY status=-2", output)
            fault = await guest.expect("BLKVERIFY_ERROR", read_only.end())
            await guest.expect(PROMPT, fault.end())
            await guest.expect(r"HEARTBEAT n=\d+", len(guest.output))

    # 采样客体系统资源快照（进程数、空闲页数、忙碌块缓存数），用于泄漏检测。
    async def resources(self, guest):
        snapshot = await guest.command_ok("blkverify resources", r"BLKVERIFY_RESOURCES procs=(\d+) "
                                          r"pages_free=(\d+) buffers_busy=(\d+)\n")
        return tuple(int(value) for value in snapshot.groups())

    # F08 多核并发重复恢复压测：在并发后台写入压力下执行 repeat 轮恢复，校验零进程/物理页/缓冲/隔离页泄漏。
    async def f08(self):
        require(self.args.cpus >= 2, "F08 requires --cpus 2 or greater")
        async with self.guest() as guest:
            await self.seed(guest)
            filenames = ("worka", "workb")
            for filename in filenames:
                await guest.command_ok(f"blkverify stress {filename} 1",
                                       f"BLKVERIFY_STRESS file={filename} OK")
            before = await self.resources(guest)
            device_before = await self.device(guest)
            for iteration in range(self.args.repeat):
                workers = []
                for filename in filenames:
                    begin = await guest.send(f"blkverify stress {filename} 20 &")
                    await guest.expect(PROMPT, begin)
                    workers.append((filename, begin))
                value = self.random.randint(1, 2147483647)
                await self.one_replay(guest, "recv", value)
                for filename, begin in workers:
                    await guest.expect(f"BLKVERIFY_STRESS file={filename} OK", begin)
                await self.check(guest, value)
                self.journal.record("HOST_SMP_ROUND", iteration=iteration + 1)
            after = await self.resources(guest)
            require(after == before, f"resources changed from {before} to {after}")
            device_after = await self.device(guest)
            require(device_after["state"] == "READY" and
                    all(device_after[field] == device_before[field]
                        for field in ("queued", "retired", "quarantine")) and
                    device_after["recoveries"] - device_before["recoveries"] == self.args.repeat,
                    f"device resource state changed: {device_before!r} to {device_after!r}")

    # F09 读错误回传与坏盘拒挂：验证一次性 NBD 读 EIO 无静默损坏且无资源泄漏，以及破坏 BPB 后 FAT32 安全拒绝挂载。
    async def f09(self):
        value = self.random.randint(1, 2147483647)
        async with self.guest() as guest:
            await self.seed(guest)
            await self.write(guest, value)
        lba = self.args.lba if self.args.lba is not None else verifier_lba(self.fat)
        async with self.guest() as guest:
            await guest.expect(PROMPT)
            before = await self.resources(guest)
            start = len(self.journal.events)
            self.gates[0].arm(Rule("error", "read", lba))
            position = await guest.send(f"blkverify check {value}")
            await self.journal.expect("HOST_IO_ERROR", start, dev_id=0, lba=lba)
            read_error = await guest.expect(f"FAT32_READ_ERROR sector={lba} status=-1", position)
            failure = await guest.expect("BLKVERIFY_ERROR stage=read", read_error.end())
            await guest.expect(PROMPT, failure.end())
            await self.check(guest, value)
            require(await self.resources(guest) == before, "read error retained resources")
        with self.fat.open("r+b") as image:
            image.seek(11)
            image.write(b"\x00\x00")
            image.seek(510)
            image.write(b"\x00\x00")
        async with self.guest() as guest:
            await guest.expect("FAT32_MOUNT_FAILED")
            position = await guest.send("probe")
            await guest.expect("FAT32 offline; inspect host image and restart", position)

    # 复制隔离镜像、记录输入/输出 SHA-256 指纹、拉起双盘 NBD 服务并调度目标用例。
    async def run(self):
        shutil.copyfile(self.args.fat_image, self.fat)
        shutil.copyfile(self.args.rec_image, self.rec)
        self.journal.record("HOST_DISK_INPUT", fat_sha256=sha256(self.fat), rec_sha256=sha256(self.rec))
        methods = {"F00": self.f00, "F01": lambda: self.fault_replay("recv"),
                   "F02": self.f02, "F03": lambda: self.fault_replay("cpl"),
                   "F04": lambda: self.durable("after-prepare"), "F05": lambda: self.durable("after-commit"),
                   "F06": self.f06, "F07": self.f07, "F08": self.f08, "F09": self.f09}
        try:
            async with AsyncExitStack() as stack:
                for image, socket, gate in zip((self.fat, self.rec), self.sockets, self.gates):
                    await stack.enter_async_context(NbdServer(image, socket, gate))
                await methods[self.case]()
        finally:
            self.journal.record("HOST_DISK_OUTPUT", fat_sha256=sha256(self.fat), rec_sha256=sha256(self.rec))


# 执行宿主机辅助命令（如 git rev-parse / qemu --version）并返回去除首尾空白的标准输出。
def command_output(command):
    return subprocess.run(command, cwd=ROOT, capture_output=True, text=True, check=True).stdout.strip()


# 批量编排入口：可选触发编译、创建带唯一 run_id 的证据目录与 run.json 清单、依次执行所选用例并汇总退出码。
async def run_cases(args, selected):
    if args.build:
        mode = "modern" if args.variant == "kernel" else "user"
        subprocess.run(["make", "platform=qemu", "LAB=1", f"BLOCK_MODE={mode}", f"RAM_MB={args.ram_mb}",
                        f"CPUS={args.cpus}", f"RECFS_DEDUP={int(not args.without_dedup)}",
                        "build", "fs"], cwd=ROOT, check=True)
    for item in (args.kernel, args.bios, args.fat_image, args.rec_image):
        require(item.is_file(), f"missing input {item}; run make platform=qemu LAB=1 build fs")
    run_id = uuid.uuid4().hex[:12]
    output = args.output / run_id
    output.mkdir(parents=True)
    metadata = {"run_id": run_id, "seed": args.seed, "cpus": args.cpus, "ram_mb": args.ram_mb,
                "commit": command_output(["git", "rev-parse", "HEAD"]),
                "dirty": bool(command_output(["git", "status", "--porcelain"])),
                "kernel_sha256": sha256(args.kernel), "bios_sha256": sha256(args.bios),
                "qemu_version": command_output([args.qemu, "--version"]).splitlines()[0],
                "cache": "none", "transport": "VirtIO-MMIO v2", "backend": "raw via NBD",
                "repeat": args.repeat, "usertests_included": not args.skip_usertests,
                "receipts": "disabled" if args.without_dedup else "persistent",
                "variant": args.variant, "strategy": args.strategy, "cases": {}}
    manifest = output / "run.json"
    manifest.write_text(json.dumps(metadata, indent=2) + "\n", encoding="utf-8")
    print(f"Evidence directory {output}", flush=True)
    for case in selected:
        directory = output / case
        directory.mkdir()
        with tempfile.TemporaryDirectory(prefix="recblk-") as scratch, (
            directory / "events.jsonl"
        ).open("w", encoding="utf-8") as eventfile:
            journal = Journal(run_id, eventfile, args.timeout)
            experiment = Experiment(args, case, directory, Path(scratch), journal)
            try:
                await experiment.run()
            except (CaseError, OSError) as error:
                result = {"status": "FAIL", "reason": str(error)}
            else:
                result = {"status": "PASS"}
            if args.keep_images:
                for image in (experiment.fat, experiment.rec):
                    if image.is_file():
                        shutil.copyfile(image, directory / image.name)
            journal.record("HOST_CASE_RESULT", **result)
        metadata["cases"][case] = result
        manifest.write_text(json.dumps(metadata, indent=2) + "\n", encoding="utf-8")
        print(f"{case} {result['status']} {result.get('reason', '')}", flush=True)
    return 0 if all(result["status"] == "PASS" for result in metadata["cases"].values()) else 1


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    selection = parser.add_mutually_exclusive_group(required=True)
    selection.add_argument("--case", choices=CASES, action="append")
    selection.add_argument("--all", action="store_true")
    parser.add_argument("--qemu", default="qemu-system-riscv64")
    parser.add_argument("--bios", type=Path, default=ROOT / "bootloader" / "SBI" / "sbi-qemu")
    parser.add_argument("--kernel", type=Path, default=ROOT / "target" / "kernel")
    parser.add_argument("--fat-image", type=Path, default=ROOT / "fs.img")
    parser.add_argument("--rec-image", type=Path, default=ROOT / "recfs.img")
    parser.add_argument("--output", type=Path, default=ROOT / "recovery-runs")
    parser.add_argument("--cpus", type=int, choices=(1, 2, 4), default=2)
    parser.add_argument("--ram-mb", type=int, choices=(8, 16, 32), default=16)
    parser.add_argument("--seed", type=int, default=42)
    parser.add_argument("--repeat", type=int, default=30, help="F08 recovery rounds")
    parser.add_argument("--lba", type=int, help="override the automatically located F02/F07/F09 data sector")
    parser.add_argument("--timeout", type=float, default=30)
    parser.add_argument("--cold-boot", action="store_true", help="F05 always tests cold boot")
    parser.add_argument("--skip-usertests", action="store_true", help="omit the legacy suite in F00")
    parser.add_argument("--build", action="store_true", help="build lab-enabled kernel and initial images")
    parser.add_argument("--bench-samples", type=int, default=0, help="F00 end-to-end overwrite samples")
    parser.add_argument("--variant", choices=("user", "kernel"), default="user",
                        help="label the independently built driver variant used for F00")
    parser.add_argument("--without-dedup", action="store_true", help="run F05 against a RECFS_DEDUP=0 build")
    parser.add_argument("--strategy", choices=("replay", "manual", "discard"), default="replay",
                        help="select the F02 recovery strategy")
    parser.add_argument("--keep-images", action="store_true", help="keep private FAT and raw images for each case")
    args = parser.parse_args()
    if args.repeat <= 0 or not 1 <= args.timeout <= 290 or (args.lba is not None and args.lba < 0):
        parser.error("require repeat > 0, 1 <= timeout <= 290 and lba >= 0")
    if not 0 <= args.bench_samples <= 10000 or args.without_dedup and args.case != ["F05"]:
        parser.error("require 0 <= bench samples <= 10000 and --without-dedup only with --case F05")
    if args.strategy != "replay" and args.case != ["F02"]:
        parser.error("--strategy applies to an individual F02 run")
    if sys.platform == "win32":
        parser.error("run with Linux Python and QEMU, for example inside WSL")
    for option in ("bios", "kernel", "fat_image", "rec_image", "output"):
        setattr(args, option, getattr(args, option).resolve())
    try:
        return asyncio.run(run_cases(args, CASES if args.all else tuple(dict.fromkeys(args.case))))
    except (CaseError, OSError, subprocess.CalledProcessError) as error:
        print(error, file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
