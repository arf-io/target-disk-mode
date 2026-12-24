#!/usr/bin/env python3
"""Checks of tests/live.py that need no target.

The log checks are fed the lines targetdm.c prints, taken from its source. As root,
the write test is then run against a loop device over a file made here, and the file
is compared with what the test reports. No tdm device is opened.

  python3 tests/live_selftest.py         the log checks
  sudo python3 tests/live_selftest.py    the log checks and the write test on a loop device
"""

import contextlib
import hashlib
import importlib.util
import io
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
from types import SimpleNamespace

HERE = Path(__file__).resolve().parent
sys.dont_write_bytecode = True
spec = importlib.util.spec_from_file_location("live", HERE / "live.py")
live = importlib.util.module_from_spec(spec)
spec.loader.exec_module(live)

MIB = live.MIB
UUID = "5e1f7e57-0000-4000-8000-00000000100b"
PARAMS = {"max_write_kib": "1024", "max_transfer_kib": "8192", "writable": "Y"}
FORMAT = re.compile(r"%[#0-9*]*(?:ll|z)?(?:ph|[udxs])")
failed = 0


def check(ok, name):
    global failed
    failed += not ok
    print(f"{'ok    ' if ok else 'FAILED'} {name}")
    return ok


def run(function, *args):
    """A stage's failed count, all it and its children printed, its result, and Detached."""
    report, result, gone = live.Report(), None, None
    sys.stdout.flush()
    saved = os.dup(1)
    with tempfile.TemporaryFile("w+") as output:
        os.dup2(output.fileno(), 1)
        try:
            result = function(report, *args)
        except live.Detached as error:
            gone = error
        finally:
            sys.stdout.flush()
            os.dup2(saved, 1)
            os.close(saved)
        output.seek(0)
        return report.failed, output.read(), result, gone


def messages():
    """Every message targetdm.c logs."""
    source = (HERE.parent / "targetdm.c").read_text()
    call = re.compile(r'dev_(?:err|warn|info)(?:_ratelimited)?\(\s*&[\w>.-]+,\s*((?:"(?:[^"\\]|\\.)*"\s*)+)')
    return ["".join(re.findall(r'"((?:[^"\\]|\\.)*)"', m.group(1))).replace("\\n", "")
            for m in call.finditer(source)]


def fill(message, *values):
    values = iter(values)
    return FORMAT.sub(lambda m: str(next(values)), message)


def the(fragment):
    found = [m for m in messages() if fragment in m]
    assert len(found) == 1, f"targetdm.c has {len(found)} messages with {fragment!r}"
    return found[0]


def line(text, service="0-1.0"):
    return f"[  100.000000] [T1] targetdm {service}: {text}"


def control(op, reply, number, length, *args):
    return line(fill(the("control %u ->"), op, reply, number, hex(length), *args))


def link(speed, out, into, frame, e2e, per_command, per_write, reads, writes):
    return line(fill(the("Gb/s lanes"), speed, out, into, frame,
                     " with E2E flow control" if e2e else "", per_command, per_write, reads, writes))


def fake_target(root, out=1, into=1, per_command=8192):
    xdomain, block = root / "0-1", root / "block"
    (xdomain / "0-1.0").mkdir(parents=True, exist_ok=True)
    (block / "queue").mkdir(parents=True, exist_ok=True)
    (xdomain / "tx_lanes").write_text(f"{out}\n")
    (xdomain / "rx_lanes").write_text(f"{into}\n")
    (block / "queue/max_hw_sectors_kb").write_text(f"{per_command}\n")
    return SimpleNamespace(name="tdm-0-1.0", service=xdomain / "0-1.0", xdomain=xdomain, block=block)


HOST = "[   99.000000] [T1] thunderbolt 0-1: new host found, vendor=0xa27 device=0xa"
NEW_LOGIN = [control(10, 11, 1, 0x15, 0, 8, 3), control(5, 6, 2, 0x11, 0, 9, 9)]


def negotiation(name, log, wanted_failures, target, params=PARAMS, has=(), lacks=()):
    live.kernel_log = lambda: log
    count, output, _, _ = run(live.stage_negotiation, target, params)
    ok = (count == wanted_failures and all(text in output for text in has)
          and not any(text in output for text in lacks))
    if not check(ok, name):
        print(output)


def log_checks(root):
    one, two = fake_target(root / "a"), fake_target(root / "b", 2, 2)
    fault = "the driver has logged since it attached"

    negotiation("handshake: one lane, 4096-byte frames, 1 MiB writes, depth 1",
                [HOST, line(the("not retrying")), *NEW_LOGIN,
                 link(10, 1, 1, 4096, False, 8192, 1024, 1, 1)], 0, one,
                has=["1024 KiB per write command, max_write_kib 1024", "depth 1 read, 1 write",
                     "single lane: lane bonding did not complete earlier"], lacks=[fault])
    negotiation("handshake: two bonded lanes at 20 Gb/s",
                [HOST, *NEW_LOGIN, link(20, 2, 2, 4096, False, 8192, 1024, 1, 1)], 0, two,
                has=["2 lanes out and 2 in"], lacks=["single lane", fault])
    negotiation("handshake: the old login, 2048-byte frames and E2E flow control",
                [HOST, control(10, 4, 1, 0xf, 2, 0, 0), control(0, 1, 2, 0x10, 0, 8, 0),
                 control(5, 6, 3, 0x11, 0, 9, 9), link(10, 2, 2, 2048, True, 8192, 1024, 1, 1)],
                0, two, has=["login (length 0x10) accepted", "2048-byte frames follow cap bit 1 (clear)",
                             "E2E flow control on follows cap bit 0 (clear)"])
    negotiation("handshake: an asymmetric link",
                [HOST, *NEW_LOGIN, link(40, 3, 1, 4096, False, 8192, 1024, 1, 1)], 0,
                fake_target(root / "c", 3, 1))
    negotiation("handshake: a transfer size the target made the driver halve",
                [HOST, control(10, 11, 1, 0x15, 0, 8, 3), control(5, 6, 2, 0x11, 0, 9, 9),
                 line(fill(the("retrying at"), -5, 4096)), control(10, 11, 5, 0x15, 0, 8, 3),
                 control(5, 6, 6, 0x11, 0, 9, 9), link(10, 1, 1, 4096, False, 4096, 1024, 1, 1)],
                0, fake_target(root / "d", per_command=4096), lacks=[fault])
    negotiation("handshake: max_write_kib above and below what a command carries",
                [HOST, *NEW_LOGIN, link(10, 1, 1, 4096, False, 4096, 4096, 1, 1)], 0,
                fake_target(root / "e", per_command=4096), dict(PARAMS, max_write_kib="8192"))
    negotiation("handshake: max_write_kib of less than a frame sends one frame",
                [HOST, *NEW_LOGIN, link(10, 1, 1, 4096, False, 8192, 4, 1, 1)], 0, one,
                dict(PARAMS, max_write_kib="4"))
    negotiation("handshake: a build without a write limit is noted",
                [HOST, *NEW_LOGIN, line("10 Gb/s lanes, 1 out and 1 in, 4096-byte frames, "
                                        "8192 KiB per command, depth 8 read 1 write")], 0, one,
                {"writable": "Y"}, has=["this build has no write limit"])
    negotiation("handshake: a reload is read from its own probe, not the one before",
                [HOST, line(the("not retrying")), *NEW_LOGIN,
                 line("10 Gb/s lanes, 1 out and 1 in, 4096-byte frames, 8192 KiB per command, "
                      "depth 8 read 1 write"),
                 line(fill(the("overtook"), 4, 5)), line(fill(the("fault after"), 8)),
                 control(10, 11, 5, 0x15, 0, 8, 3), line(the("session recovered")),
                 line(fill(the("did not bond"), -110)), *NEW_LOGIN,
                 link(10, 1, 1, 4096, False, 8192, 1024, 1, 1)], 0, one,
                has=["1024 KiB per write command", "single lane: target did not bond lanes: -110"],
                lacks=[fault, "overtook", "depth 8"])
    negotiation("handshake: a fault since the attach is noted",
                [HOST, *NEW_LOGIN, link(10, 1, 1, 4096, False, 8192, 1024, 1, 1),
                 line(fill(the("overtook"), 4, 5)), line(the("session recovered"))], 0, one, has=[fault])

    negotiation("handshake fails: a write command above max_write_kib",
                [HOST, *NEW_LOGIN, link(10, 1, 1, 4096, False, 8192, 2048, 1, 1)], 1, one)
    negotiation("handshake fails: lanes the kernel does not report",
                [HOST, *NEW_LOGIN, link(20, 2, 2, 4096, False, 8192, 1024, 1, 1)], 1, one)
    negotiation("handshake fails: 2048-byte frames from a target that offered 4096",
                [HOST, *NEW_LOGIN, link(10, 1, 1, 2048, False, 8192, 1024, 1, 1)], 1, one)
    negotiation("handshake fails: a login the target refused",
                [HOST, control(10, 11, 1, 0x15, 4, 8, 3), control(5, 6, 2, 0x11, 0, 9, 9),
                 link(10, 1, 1, 4096, False, 8192, 1024, 1, 1)], 1, one)
    negotiation("handshake fails: more per command than the queue allows",
                [HOST, *NEW_LOGIN, link(10, 1, 1, 4096, False, 8192, 1024, 1, 1)], 1,
                fake_target(root / "f", per_command=4096))
    negotiation("handshake fails: no attach in the log",
                [line("session recovered")], 1, one)

    mark = "[  200.000000] [T1] the last line before the I/O"

    def counted(*after, before=()):
        live.kernel_log = lambda: [*before, mark, *after]
        return run(live.faults, one, mark, "the reads")[0]

    quiet = counted(line(fill(the("timed out"), 3, "read", 4096, 0, 1), service="1-1.0"),
                    "[  201.0] [T1] thunderbolt 0000:7e:00.0: 0:1: failed to reach state TB_PORT_UP.",
                    "[  201.0] [T1] thunderbolt 1-1: host disconnected")
    check(quiet == 0, "faults: other devices' lines are not counted")
    check(counted(before=[line(fill(the("overtook"), 4, 5))]) == 0,
          "faults: lines from before the I/O are not counted")
    missed = [m for m in messages() if counted(line(FORMAT.sub("1", m))) != 1]
    check(not missed, f"faults: each of the {len(messages())} messages the driver logs fails the check"
          + "".join(f"\n         missed: {m}" for m in missed))
    check(counted("[  201.0] [T1] thunderbolt 0-1: host disconnected") == 1,
          "faults: a disconnect fails the check")


class LoopTarget(live.Target):
    """A loop device with a made-up Thunderbolt identity, which can change after some calls."""

    def __init__(self, device, xdomain, change_at=None):
        assert device.startswith("/dev/loop"), device
        self.name = os.path.basename(device)
        self.block = Path("/sys/block") / self.name
        self.device, self.xdomain, self.service = Path(device), xdomain, xdomain / "0-1.0"
        self.logical = int(live.text(self.block / "queue/logical_block_size"))
        self.calls, self.change_at = 0, change_at

    def identity(self):
        uuid, size = super().identity()
        self.calls += 1
        return ("another-mac" if self.change_at and self.calls >= self.change_at else uuid), size


class Terminal(io.StringIO):
    def isatty(self):
        return True


@contextlib.contextmanager
def conditions(uuid, typed):
    """The environment and the terminal the write test asks for; typed None is no terminal."""
    environment, stdin = os.environ.pop("TDM_DESTRUCTIVE_WRITE", None), sys.stdin
    if uuid is not None:
        os.environ["TDM_DESTRUCTIVE_WRITE"] = uuid
    sys.stdin = io.StringIO() if typed is None else Terminal(typed + "\n")
    try:
        yield
    finally:
        sys.stdin = stdin
        os.environ.pop("TDM_DESTRUCTIVE_WRITE", None)
        if environment is not None:
            os.environ["TDM_DESTRUCTIVE_WRITE"] = environment


def sh(*command):
    return subprocess.run(command, check=True, capture_output=True, text=True).stdout.strip()


@contextlib.contextmanager
def loop(image):
    device = sh("losetup", "--find", "--show", str(image))
    assert device.startswith("/dev/loop"), device
    try:
        yield device
    finally:
        sh("losetup", "--detach", device)


def write_checks(root):
    xdomain, backup, image = root / "0-1", root / "backup", root / "disk.img"
    (xdomain / "0-1.0").mkdir(parents=True)
    backup.mkdir()
    (xdomain / "unique_id").write_text(UUID + "\n")
    image.write_bytes(os.urandom(96 * MIB))
    offset, length = 16 * MIB, 32 * MIB
    wanted = hashlib.sha256(live.pattern(f"targetdm {UUID} {offset}".encode(), length)).hexdigest()

    def parts():
        """Digests of the file before, in and after the region, not read through the loop device."""
        data = image.read_bytes()
        return [hashlib.sha256(part).hexdigest()
                for part in (data[:offset], data[offset:offset + length], data[offset + length:])]

    original = parts()

    def gate(device, uuid=UUID, typed="", params=PARAMS, scratch="", target=None):
        args = SimpleNamespace(scratch=device if scratch == "" else scratch, offset_mib=16,
                               length_mib=32, backup_dir=str(backup))
        with conditions(uuid, device if typed == "" else typed):
            _, output, allowed, _ = run(lambda report: live.write_allowed(
                target or LoopTarget(device, xdomain), args, params))
        return allowed, output

    def write(device, uuid=UUID, change_at=None, **changes):
        args = SimpleNamespace(scratch=device, offset_mib=16, length_mib=32,
                               backup_dir=str(backup), keep_pattern=False)
        vars(args).update(changes)
        with conditions(uuid, device):
            count, output, _, gone = run(live.stage_write, LoopTarget(device, xdomain, change_at),
                                         args, PARAMS)
        return count, output, gone

    def restore_by_hand(device, output):
        """Run the dd command the test printed, which must name this loop device."""
        command = shlex.split(re.search(r"^\s+(dd if=\S+ of=\S+ .*)$", output, re.M).group(1))
        saved = command[1].removeprefix("if=")
        assert command[2] == f"of={device}", command
        sh(*command)
        os.unlink(saved)

    with loop(image) as device:
        refusals = [
            ("no --scratch", "needs --scratch", dict(scratch=None)),
            ("a device that is not the target's", "is not loop", dict(scratch="/dev/null")),
            ("no TDM_DESTRUCTIVE_WRITE", "TDM_DESTRUCTIVE_WRITE is not", dict(uuid=None)),
            ("another target's unique_id", "TDM_DESTRUCTIVE_WRITE is not", dict(uuid=UUID[:-1] + "c")),
            ("a driver without max_write_kib", "no max_write_kib",
             dict(params={"writable": "Y", "max_transfer_kib": "8192"})),
            ("writable=N", "read-only", dict(params=dict(PARAMS, writable="N"))),
            ("no terminal", "no terminal", dict(typed=None)),
            ("something else typed", "not confirmed", dict(typed="yes")),
        ]
        for name, reason, change in refusals:
            allowed, output = gate(device, **change)
            check(allowed is False and reason in output, f"gate: refuses with {name}")
        sh("blockdev", "--setro", device)
        allowed, output = gate(device)
        sh("blockdev", "--setrw", device)
        check(allowed is False and "read-only" in output, "gate: refuses a read-only disk")

        filesystem, mounted = root / "fs.img", root / "mnt"
        filesystem.write_bytes(bytes(16 * MIB))
        mounted.mkdir()
        sh("mkfs.ext4", "-q", "-F", str(filesystem))
        with loop(filesystem) as other:
            sh("mount", "-o", "ro", other, str(mounted))
            try:
                allowed, output = gate(other)
            finally:
                sh("umount", str(mounted))
        check(allowed is False and "/proc/mounts" in output, "gate: refuses a mounted disk")
        check(gate(device)[0] is True, "gate: allows when every condition holds")
        check(parts() == original and not os.listdir(backup), "gate: nothing was written or saved")

        count, output, gone = write(device, uuid=None)
        check(count == 1 and "REFUSED" in output and parts() == original,
              "write: a refusal counts as a failure and writes nothing")
        for name, change in (("past the end of the device", dict(offset_mib=80)),
                             ("of less than 16 MiB", dict(length_mib=8))):
            count, output, gone = write(device, **change)
            check(count == 1 and parts() == original and not os.listdir(backup),
                  f"write: a region {name} fails and writes nothing")

        count, output, gone = write(device)
        if not check(count == 0 and gone is None and "restored" in output,
                     "write: the test passes on a loop device"):
            print(output)
        check(parts() == original and not os.listdir(backup),
              "write: the file is as it was, and the saved copy is removed")

        count, output, gone = write(device, keep_pattern=True)
        now, saved = parts(), os.listdir(backup)
        check(count == 0 and now == [original[0], wanted, original[2]],
              "write: the file holds the pattern in the region and nothing else changed")
        check(len(saved) == 1 and hashlib.sha256((backup / saved[0]).read_bytes()).hexdigest()
              == original[1], "write: the saved copy is the region as it was")
        restore_by_hand(device, output)
        check(parts() == original, "write: the printed dd command restores the region")

        count, output, gone = write(device, change_at=3)
        check(gone is not None and parts() == original,
              "write: another target in its place before the pattern stops the test, nothing written")
        for name in os.listdir(backup):
            os.unlink(backup / name)

        count, output, gone = write(device, change_at=4)
        check(gone is not None and parts() == [original[0], wanted, original[2]]
              and "THE REGION MAY HOLD TEST DATA" in output,
              "write: another target in its place before the restore stops it and says how to restore")
        restore_by_hand(device, output)
        check(parts() == original, "write: and that dd command restores the region")


def main():
    root = Path(tempfile.mkdtemp(prefix="targetdm-selftest-"))
    try:
        log_checks(root / "log")
        if os.geteuid() == 0:
            write_checks(root / "write")
        else:
            print("skipped the write test on a loop device (run as root)")
    finally:
        shutil.rmtree(root, ignore_errors=True)
    print(f"{failed} failed" if failed else "all passed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
