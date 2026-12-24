#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Exercise attached Target Disk Mode targets through the loaded driver.

By default this only reads. For every target it reports the module that is
loaded, checks the control handshake and the link in the kernel log against
sysfs, and reads the disk with direct I/O in commands of different sizes and
depths, comparing SHA-256 digests of the same bytes read in different ways.

The write test OVERWRITES a region of the target and is off unless every one
of these holds:

  --write --scratch DEVICE       the tdm disk or partition to write to
  TDM_DESTRUCTIVE_WRITE=UUID     the target's Thunderbolt unique_id, in the environment
  a terminal                     the device path is typed in to confirm
  an idle disk                   nothing on it mounted, held or used as swap
  a driver with max_write_kib    an older build sends writes larger than Apple's

It saves the region first, writes a pattern in commands of several sizes,
reads it back, checks the megabyte on either side was not touched, then
restores the region and checks that too.

Exit status: 0 passed, 1 failed, 2 nothing to test, 3 target detached.
"""

import argparse
from concurrent.futures import ThreadPoolExecutor
import errno
import hashlib
import mmap
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import time

MIB = 1 << 20
MODULE = Path("/sys/module/targetdm")
CONTROL = re.compile(r"control (\d+) -> (\d+), id (\d+), length (0x[0-9a-f]+), args (\d+) (\d+) (\d+)")
LINK = re.compile(r"(\d+) Gb/s lanes, (\d) out and (\d) in, (\d+)-byte frames( with E2E flow control)?, "
                  r"(\d+) KiB per command(?:, (\d+) KiB per write)?, depth (\d+) read (\d+) write")


class Detached(Exception):
    pass


class Report:
    def __init__(self):
        self.failed = 0

    def check(self, ok, text):
        self.failed += not ok
        print(f"  {'ok    ' if ok else 'FAILED'} {text}")
        return ok

    @staticmethod
    def note(text):
        print(f"  note   {text}")


def text(path):
    try:
        return path.read_text().strip()
    except OSError:
        return None


def kernel_log():
    for command in (["dmesg"], ["sudo", "-n", "dmesg"]):
        result = subprocess.run(command, capture_output=True, text=True)
        if result.returncode == 0:
            return result.stdout.splitlines()
    return None


def log_since(mark):
    """Kernel log lines after the line mark, or everything if it scrolled away."""
    lines = kernel_log() or []
    if mark in lines:
        return lines[len(lines) - lines[::-1].index(mark):]
    return lines


class Target:
    def __init__(self, block):
        self.block = block.resolve()
        self.name = self.block.name
        self.device = Path("/dev") / self.name
        self.service = (self.block / "device").resolve()
        self.xdomain = self.service.parent
        self.logical = int(text(self.block / "queue/logical_block_size"))

    def identity(self):
        """What a write is bound to: the Mac, not the port it is plugged into."""
        uuid, sectors = text(self.xdomain / "unique_id"), text(self.block / "size")
        if uuid is None or sectors is None:
            raise Detached(f"{self.name} is gone")
        return uuid, int(sectors) * 512

    def parts(self):
        return [self.name] + sorted(p.name for p in self.block.glob(self.name + "p*"))

    def in_use(self):
        """Why the disk must not be written, or None."""
        names = self.parts()
        for table in ("/proc/mounts", "/proc/swaps"):
            for line in Path(table).read_text().splitlines():
                source = line.split()[0]
                if source.startswith("/dev/") and os.path.basename(os.path.realpath(source)) in names:
                    return f"{source} is in {table}"
        for name in names:
            node = self.block if name == self.name else self.block / name
            holders = [h.name for h in (node / "holders").glob("*")]
            if holders:
                return f"{name} is held by {', '.join(holders)}"
        return None


def latest_probe(lines):
    """The driver's lines from its last probe.

    Reloading the module probes again without a new host line. Each probe numbers its
    control requests from 1 and logs what became of lane bonding just before.
    """
    first = [i for i, line in enumerate(lines)
             if (m := CONTROL.search(line)) and m.group(3) == "1"]
    if not first:
        return lines
    start = first[-1]
    while start and "bond" in lines[start - 1]:
        start -= 1
    return lines[start:]


def targets(device):
    found = [Target(block) for block in sorted(Path("/sys/block").glob("tdm-*"))]
    if device:
        wanted = os.path.basename(os.path.realpath(device))
        found = [t for t in found if wanted in t.parts()]
    return found


def stage_detect(report, target):
    uuid, size = target.identity()
    xd, svc, queue = target.xdomain, target.service, target.block / "queue"
    print(f"  target  {text(xd / 'vendor_name')} {text(xd / 'device_name')}, unique_id {uuid}")
    print(f"  service {svc.name}: key {text(svc / 'key')}, protocol {text(svc / 'prtcid')} "
          f"version {text(svc / 'prtcvers')} revision {text(svc / 'prtcrevs')}")
    print(f"  link    tx {text(xd / 'tx_lanes')} x {text(xd / 'tx_speed')}, "
          f"rx {text(xd / 'rx_lanes')} x {text(xd / 'rx_speed')}")
    print(f"  disk    {target.device}, {size} bytes, {target.logical}-byte blocks, "
          f"{'read-only' if text(target.block / 'ro') == '1' else 'writable'}, "
          f"{len(target.parts()) - 1} partitions, {target.in_use() or 'idle'}")
    print(f"  queue   max_hw_sectors_kb {text(queue / 'max_hw_sectors_kb')}, max_sectors_kb "
          f"{text(queue / 'max_sectors_kb')}, nr_requests {text(queue / 'nr_requests')}")
    loaded = text(MODULE / "srcversion")
    installed = subprocess.run(["modinfo", "-F", "srcversion", "targetdm"],
                               capture_output=True, text=True).stdout.strip()
    params = {p.name: text(p) for p in sorted((MODULE / "parameters").glob("*"))}
    print(f"  module  srcversion {loaded}, " + " ".join(f"{k}={v}" for k, v in params.items()))
    if installed != loaded:
        report.note(f"the installed module is {installed}; the loaded one is older or newer "
                    f"until 'modprobe -r targetdm && modprobe targetdm'")
    report.check(text(svc / "key") == "targetdm", "the service is Target Disk Mode")
    return params


def stage_negotiation(report, target, params):
    log = kernel_log()
    if log is None:
        report.check(False, "the kernel log is readable (run as root)")
        return
    tag, host = f"targetdm {target.service.name}: ", f"thunderbolt {target.xdomain.name}: new host found"
    starts = [i for i, line in enumerate(log) if host in line]
    if not report.check(bool(starts), "this attach is still in the kernel log"):
        return
    attach = latest_probe([line.split(tag, 1)[1] for line in log[starts[-1]:] if tag in line])
    controls = [tuple(int(v, 0) for v in m.groups()) for m in map(CONTROL.search, attach) if m]
    links = [m for m in map(LINK.search, attach) if m]
    for line in attach:
        print(f"  log    {line}")
    reported = [i for i, line in enumerate(attach) if LINK.search(line)]
    if reported and attach[reported[-1] + 1:]:
        report.note("the driver has logged since it attached, so this session has had a fault; "
                    "the depths below are those it started with")

    logins = [c for c in controls if c[0] in (0, 10) and c[1] in (1, 11)]
    if not report.check(bool(logins) and bool(links), "a login and a link report were logged"):
        return
    op, reply, _, length, status, hop, caps = logins[-1]
    link = links[-1]
    speed, out, into, frame, e2e, per_command, per_write, read_depth, write_depth = link.groups()
    if op == 10:
        report.check(reply == 11 and length & 0x3f >= 17 and status == 0,
                     f"new login (length 0x15, caps 3) accepted: status {status}, "
                     f"reply length {length:#x}, response hop {hop}, target caps {caps}")
    else:
        caps = 0
        report.check(reply == 1 and length & 0x3f >= 16 and status == 0,
                     f"login (length 0x10) accepted: status {status}, response hop {hop}")
    report.check(int(frame) == (4096 if caps & 2 else 2048),
                 f"{frame}-byte frames follow cap bit 1 ({'set' if caps & 2 else 'clear'})")
    report.check(bool(e2e) == (not caps & 1),
                 f"E2E flow control {'on' if e2e else 'off'} follows cap bit 0 "
                 f"({'set' if caps & 1 else 'clear'})")
    paths = [c for c in controls if c[0] == 5]
    report.check(bool(paths) and paths[-1][1] == 6 and paths[-1][4] == 0 and
                 paths[-1][3] & 0x3f >= 17,
                 f"path allocation (length 0x11) confirmed: {paths[-1][4:] if paths else 'none'}")

    xd = target.xdomain
    report.check((out, into) == (text(xd / "tx_lanes"), text(xd / "rx_lanes")),
                 f"{out} lanes out and {into} in, as sysfs has them, at {speed} Gb/s")
    declined = [line for line in attach if "bond" in line]
    if out == "1" and into == "1":
        report.note("single lane: " + (declined[-1] if declined else
                    "no bond attempt logged (bond=0, or the core left the link as it is)"))
    report.check(per_command == text(target.block / "queue/max_hw_sectors_kb"),
                 f"{per_command} KiB per command is the queue's max_hw_sectors_kb")
    if per_write is None:
        report.note(f"this build has no write limit: a write command carries up to {per_command} KiB. "
                    f"Apple's initiator sends at most 1024 KiB")
    else:
        report.check(int(per_write) <= int(per_command) and
                     int(per_write) <= max(int(params.get("max_write_kib", 0)), int(frame) >> 10),
                     f"{per_write} KiB per write command, max_write_kib {params.get('max_write_kib')}")
    report.check(int(read_depth) <= 8 and int(write_depth) <= 8,
                 f"depth {read_depth} read, {write_depth} write")


class Disk:
    """Direct I/O on a block device, turning a vanished device into Detached."""

    def __init__(self, target, path, write=False):
        self.target, self.path = target, path
        self.fd = os.open(path, (os.O_RDWR if write else os.O_RDONLY) | os.O_DIRECT)
        self.size = os.lseek(self.fd, 0, os.SEEK_END)

    def close(self):
        os.close(self.fd)

    def _gone(self, error):
        if error.errno in (errno.ENODEV, errno.ENXIO, errno.EIO, errno.ENOMEDIUM):
            time.sleep(0.5)
            if not self.target.block.exists():
                raise Detached(f"{self.target.name} detached during I/O: {error}") from error
        raise error

    def read(self, offset, length, piece=None):
        """SHA-256 of a range, read piece bytes per call."""
        digest, piece = hashlib.sha256(), min(piece or length, length)
        with mmap.mmap(-1, piece) as buffer:
            done = 0
            while done < length:
                with memoryview(buffer)[:min(piece, length - done)] as view:
                    try:
                        got = os.preadv(self.fd, [view], offset + done)
                    except OSError as error:
                        self._gone(error)
                    if got != len(view):
                        raise OSError(f"short read at {offset + done}: {got} of {len(view)}")
                    digest.update(view)
                    done += got
        return digest.hexdigest()

    def copy_out(self, offset, length, path):
        with open(path, "xb") as output, mmap.mmap(-1, MIB) as buffer:
            for done in range(0, length, MIB):
                try:
                    got = os.preadv(self.fd, [buffer], offset + done)
                except OSError as error:
                    self._gone(error)
                if got != MIB:
                    raise OSError(f"short read at {offset + done}")
                output.write(buffer)
            output.flush()
            os.fsync(output.fileno())
        directory = os.open(os.path.dirname(path), os.O_RDONLY)
        os.fsync(directory)
        os.close(directory)

    def write(self, offset, data):
        with mmap.mmap(-1, len(data)) as buffer:
            buffer[:] = data
            try:
                put = os.pwritev(self.fd, [buffer], offset)
            except OSError as error:
                self._gone(error)
        if put != len(data):
            raise OSError(f"short write at {offset}: {put} of {len(data)}")

    def flush(self):
        try:
            os.fsync(self.fd)
        except OSError as error:
            self._gone(error)


def stage_read(report, target):
    disk = Disk(target, target.device)
    logical = target.logical
    largest = int(text(target.block / "queue/max_hw_sectors_kb")) * 1024
    started, total = time.monotonic(), 0
    try:
        sizes = sorted({logical, 4096, 4096 + logical, 65536, MIB, MIB + logical,
                        largest - logical, largest})
        sizes = [s for s in sizes if 0 < s <= disk.size and s % logical == 0]
        mismatches = cases = 0
        for size in sizes:
            for offset in sorted({0, (disk.size // 2) // MIB * MIB, disk.size - size}):
                # One command of this size against the same bytes in small ones.
                small = logical if size <= 4096 else 4096 if size <= 65536 else 256 * 1024
                whole, pieces = disk.read(offset, size), disk.read(offset, size, small)
                cases += 1
                total += 2 * size
                if whole != pieces:
                    mismatches += 1
                    print(f"  mismatch at {offset} + {size}: {whole[:16]} as one read, "
                          f"{pieces[:16]} in {small}-byte reads")
        report.check(mismatches == 0,
                     f"{cases} ranges of {sizes[0]} to {sizes[-1]} bytes at the start, middle "
                     f"and end read the same in one command as in several")

        # Commands in flight together against the same ranges one at a time.
        ranges = [(index * 97 * MIB // logical * logical, largest) for index in range(16)
                  if index * 97 * MIB + largest <= disk.size]
        with ThreadPoolExecutor(max_workers=8) as pool:
            together = list(pool.map(lambda r: disk.read(*r), ranges))
        alone = [disk.read(*r) for r in ranges]
        total += 2 * sum(length for _, length in ranges)
        report.check(bool(ranges) and together == alone,
                     f"{len(ranges)} reads of {largest >> 10} KiB, eight in flight, match the "
                     f"same reads sent one at a time")
        zero = hashlib.sha256(bytes(largest)).hexdigest()
        report.note(f"{sum(d == zero for d in alone)} of those {len(alone)} ranges are all zeroes")
    finally:
        disk.close()
    seconds = time.monotonic() - started
    print(f"  read   {total / MIB:.0f} MiB in {seconds:.1f} s, {total / MIB / seconds:.0f} MiB/s")


def pattern(seed, length):
    return hashlib.shake_256(seed).digest(length)


def refuse(reason):
    print(f"  REFUSED the write test: {reason}")
    return False


def write_allowed(target, args, params):
    if not args.scratch:
        return refuse("--write needs --scratch DEVICE")
    uuid, size = target.identity()
    scratch = os.path.realpath(args.scratch)
    if os.path.basename(scratch) not in target.parts():
        return refuse(f"{args.scratch} is not {target.name} or one of its partitions")
    if os.environ.get("TDM_DESTRUCTIVE_WRITE") != uuid:
        return refuse(f"TDM_DESTRUCTIVE_WRITE is not this target's unique_id ({uuid})")
    if "max_write_kib" not in params:
        return refuse("the loaded driver has no max_write_kib; it would send writes of up to "
                      f"{params.get('max_transfer_kib')} KiB. Load the current build first")
    if params.get("writable") != "Y" or text(target.block / "ro") == "1":
        return refuse("the disk is attached read-only")
    busy = target.in_use()
    if busy:
        return refuse(busy)
    if not sys.stdin.isatty():
        return refuse("no terminal to confirm on")
    subprocess.run(["lsblk", "-o", "NAME,SIZE,FSTYPE,LABEL,PARTLABEL", str(target.device)])
    print(f"\n  This OVERWRITES {args.length_mib} MiB at {args.offset_mib} MiB of {scratch}\n"
          f"  on the Mac with unique_id {uuid} ({size} bytes).\n"
          f"  The region is saved to {args.backup_dir} first and restored afterwards.")
    if input(f"  Type {scratch} to go ahead: ").strip() != scratch:
        return refuse("not confirmed")
    return True


def stage_write(report, target, args, params):
    if not write_allowed(target, args, params):
        report.failed += 1
        return
    bound, scratch = target.identity(), os.path.realpath(args.scratch)
    offset, length, logical = args.offset_mib * MIB, args.length_mib * MIB, target.logical
    largest = int(text(target.block / "queue/max_hw_sectors_kb")) * 1024
    disk = Disk(target, scratch, write=True)
    backup = os.path.join(args.backup_dir, f"{target.name}-{bound[0]}-{args.offset_mib}M-{int(time.time())}.orig")
    restore = (f"dd if={backup} of={scratch} bs=1M seek={args.offset_mib} "
               f"oflag=direct conv=notrunc,fsync")

    def still_bound(what):
        if target.identity() != bound or target.in_use():
            raise Detached(f"the target changed or came into use before {what}; nothing more written")

    try:
        if not report.check(length >= 16 * MIB and offset + length <= disk.size,
                            f"{length} bytes at {offset} fit in {scratch} ({disk.size} bytes)"):
            return
        if not report.check(shutil.disk_usage(args.backup_dir).free > 2 * length,
                            f"{args.backup_dir} has room for the saved region"):
            return
        disk.copy_out(offset, length, backup)
        original = hashlib.sha256(Path(backup).read_bytes()).hexdigest()
        report.check(disk.read(offset, length, MIB) == original,
                     f"the region is saved in {backup} and reads the same twice")
        print(f"  restore by hand, if this run dies:\n    {restore}")
        edges = [(o, MIB) for o in (offset - MIB, offset + length) if 0 <= o and o + MIB <= disk.size]
        before = [disk.read(*edge) for edge in edges]

        data = pattern(f"targetdm {bound[0]} {offset}".encode(), length)
        # Commands below, at and above the write limit, then the rest in the largest requests.
        shapes = [logical] * 8 + [4096, 65536, MIB - logical, MIB, MIB + logical, 3 * MIB + 4096]
        shapes = [s for s in shapes if s % logical == 0]
        position, plan = 0, []
        for size in shapes:
            plan.append((position, size))
            position += size
        while position < length:
            plan.append((position, min(largest, length - position)))
            position += plan[-1][1]
        still_bound("writing the pattern")
        started = time.monotonic()
        for position, size in plan[:len(shapes)]:
            disk.write(offset + position, data[position:position + size])
        with ThreadPoolExecutor(max_workers=4) as pool:
            list(pool.map(lambda p: disk.write(offset + p[0], data[p[0]:p[0] + p[1]]),
                          plan[len(shapes):]))
        disk.flush()
        seconds = time.monotonic() - started
        wanted = hashlib.sha256(data).hexdigest()
        report.check(disk.read(offset, length, largest) == wanted,
                     f"{len(plan)} writes of {logical} to {largest} bytes, four in flight, read back "
                     f"as written in {largest >> 10} KiB reads ({length / MIB / seconds:.0f} MiB/s)")
        report.check(disk.read(offset, length, 4096) == wanted, "and in 4 KiB reads")
        report.check([disk.read(*edge) for edge in edges] == before,
                     f"the megabyte on {len(edges)} side(s) of the region is untouched")

        if args.keep_pattern:
            report.note(f"pattern left in place; the original is in {backup}")
            return
        still_bound("restoring")
        saved = Path(backup).read_bytes()
        for position in range(0, length, MIB):
            disk.write(offset + position, saved[position:position + MIB])
        disk.flush()
        if report.check(disk.read(offset, length, largest) == original,
                        "the region is restored and reads back as it was"):
            os.unlink(backup)
    except (Detached, OSError):
        if os.path.exists(backup):
            print(f"  THE REGION MAY HOLD TEST DATA. Restore it with:\n    {restore}")
        raise
    finally:
        disk.close()


def faults(report, target, mark, stage):
    """The driver logs nothing while I/O goes well, so any line from it counts."""
    lines = [line for line in log_since(mark)
             if f"targetdm {target.service.name}:" in line
             or f"thunderbolt {target.xdomain.name}: host disconnected" in line]
    for line in lines:
        print(f"  log    {line}")
    report.check(not lines, f"the driver logged nothing and the link stayed up during {stage}")


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--device", help="a tdm disk; default is every attached target")
    parser.add_argument("--skip-read", action="store_true", help="only report and check the handshake")
    parser.add_argument("--write", action="store_true", help="run the destructive write test")
    parser.add_argument("--scratch", help="disk or partition the write test may overwrite")
    parser.add_argument("--offset-mib", type=int, default=0, help="start of the region in --scratch")
    parser.add_argument("--length-mib", type=int, default=64, help="size of the region (16 or more)")
    parser.add_argument("--backup-dir", default="/var/tmp", help="where the region is saved")
    parser.add_argument("--keep-pattern", action="store_true", help="do not restore the region")
    args = parser.parse_args()

    found = targets(args.device or args.scratch)
    if not found:
        print("No Target Disk Mode disk is attached (no /sys/block/tdm-*).\n"
              "Is the module loaded (lsmod), and the Mac started with T held down?")
        return 2
    if args.write and len(found) != 1:
        print("The write test takes one target: name it with --scratch.")
        return 2
    report = Report()
    try:
        for target in found:
            print(f"{target.name}")
            log = kernel_log() or [""]
            params = stage_detect(report, target)
            stage_negotiation(report, target, params)
            if not args.skip_read:
                stage_read(report, target)
                faults(report, target, log[-1], "the reads")
            if args.write:
                log = kernel_log() or [""]
                stage_write(report, target, args, params)
                faults(report, target, log[-1], "the writes")
    except Detached as gone:
        print(f"DETACHED: {gone}\nThe link dropped; this is not a data error. Reattach and run again.")
        return 3
    except OSError as error:
        print(f"I/O ERROR: {error}" + ("" if os.geteuid() == 0 else " (run as root)"))
        return 1
    print(f"{report.failed} failed" if report.failed else "all passed")
    return 1 if report.failed else 0


if __name__ == "__main__":
    sys.exit(main())
