#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Check the driver against Apple's initiator without a target.

Three parts, each of which can fail the run:

  contract  the values in targetdm.c that Apple's AppleThunderboltUTDM 3.0.7
            fixes, and, with --kext, the instructions in that kext they come from
  unit      the driver's own control packet, bond, write size and CDB functions,
            cut out of targetdm.c and run in userspace (tests/unit.c)
  build     with --build, the module against the running kernel with -Werror

Nothing here loads a module or opens a block device.
"""

import argparse
import hashlib
from pathlib import Path
import plistlib
import re
import shutil
import subprocess
import sys
import tempfile

TESTS = Path(__file__).resolve().parent

# What the source must say, and where Apple's initiator says it. Addresses are
# in the kext whose SHA-256 is KEXT_SHA256.
CONTRACT = [
    ("new login offers no-E2E and 4 KiB frames (caps 3)",
     r"#define TDM_INITIATOR_CAPS \(TDM_CAP_NO_E2E \| TDM_CAP_FRAME_4K\)",
     "DoLogin 0x7194: mov ecx, 3"),
    ("reply cap bit 1 selects 4096-byte frames, otherwise 2048",
     r"s->frame_size = caps & TDM_CAP_FRAME_4K \? TB_MAX_FRAME_SIZE : TDM_FRAME_2K;",
     "ControlLoginResponseCallback 0x7598/0x75af"),
    ("reply cap bit 0 turns E2E flow control off",
     r"s->e2e = !\(caps & TDM_CAP_NO_E2E\);",
     "ControlLoginResponseCallback 0x7582-0x758d"),
    ("five control attempts, five seconds apart",
     r"#define TDM_CONTROL_RETRIES 5\n#define TDM_CONTROL_RETRY_MS 5000",
     "DoLogin 0x7161, retry timers 0x77ed and 0x7e59 (0x1388 ms)"),
    ("a command has 30 seconds",
     r"#define TDM_IO_TIMEOUT \(30 \* HZ\)",
     "Info.plist Read/Write Time Out Duration = 30000"),
    ("five failures in a row end the session",
     r"#define TDM_MAX_FAULTS 5\b",
     "CompleteCommand 0x928d, Info.plist Retry Count = 5"),
    ("a failed command is recovered by default",
     r"static bool recover = true;",
     "CommandFailureThreadEntry, DoManagementReset"),
    ("a write command carries at most 1 MiB by default",
     r"#define TDM_DEFAULT_WRITE_KIB 1024\b",
     "start 0x2290: IOMaximumByteCountWrite = 0x100000"),
    ("the write limit is a parameter",
     r"module_param\(max_write_kib, uint, 0444\);",
     "start 0x2290"),
    ("a request sends at most write_frames per write command",
     r"wire = req_op\(rq\) == REQ_OP_WRITE \? min\(frames, s->write_frames\) : frames;",
     "start 0x2290"),
    ("the command's byte count is that of the frames it sends",
     r"\.bytes = min_t\(u64, blk_rq_bytes\(rq\), \(u64\)wire \* s->frame_size\),",
     "start 0x2290"),
    ("the rest of a split write is sent as a further command",
     r"blk_update_request\(rq, BLK_STS_OK, io->bytes\)",
     "start 0x2290"),
    ("reads go out one command at a time by default",
     r"static unsigned int read_depth = 1;",
     "CreatePathResources 0x448b: the pool holds one SCSI command"),
    ("writes go out one command at a time by default",
     r"static unsigned int write_depth = 1;",
     "data queues of 0x101 descriptors, 0x68e6 and 0x6d0b"),
    ("the disk is writable unless asked otherwise",
     r"static bool writable = true;(?s:.*)set_disk_ro\(s->disk, !writable\);",
     "Info.plist Force Write Cache Enable"),
    ("a 4096-byte frame is sent as size 0, start 1, end 2",
     r"frame->size = length % TB_MAX_FRAME_SIZE;\n\s*frame->sof = 1;\n\s*frame->eof = 2;",
     "ring_frame.size is 12 bits wide"),
    ("the lanes are bonded at most once per target and module load",
     r"if \(bond_was_declined\(xd->remote_uuid\)\) \{",
     "the kext imports no link width call; bonding is the connection manager's"),
]

KEXT_SHA256 = "d1a3fa05085199c22b12f945050856b84dede6505c067e3208fe9f6296d4cba8"
KEXT_PLIST = {
    "Read Time Out Duration": 30000,
    "Write Time Out Duration": 30000,
    "Retry Count": 5,
    "Force Write Cache Enable": True,
}
# File offset (equal to the address, __TEXT maps at 0), bytes, meaning.
KEXT_CODE = [
    (0x2276, "ba00001000", "IOMaximumByteCountRead = 0x100000"),
    (0x2290, "ba00001000", "IOMaximumByteCountWrite = 0x100000"),
    (0x22ca, "ba00100000", "IOMinimumSegmentAlignmentByteCount = 0x1000"),
    (0x448b, "4983fd02", "two command objects, the reset frame's and one for SCSI"),
    (0x7161, "41c744240405000000", "login attempts = 5"),
    (0x7194, "b903000000", "new login caps = 3"),
    (0x7598, "48c783000200000008", "frame size 0x800 without cap bit 1"),
    (0x75af, "48c783000200000010", "frame size 0x1000 with cap bit 1"),
    (0x77c3, "ba21010000", "login is retried on status -1, 4 or 7"),
    (0x77ed, "be88130000", "login retry after 5000 ms"),
    (0x7e59, "be88130000", "path allocation retry after 5000 ms"),
    (0x928d, "41c787f801000005000000", "five task failures in a row"),
    (0x68e6, "be01010000", "data transmit queue of 0x101 descriptors"),
    (0x6d0b, "be01010000", "data receive queue of 0x101 descriptors"),
    (0xb619, "be15000000", "new login length 0x15"),
    (0xb443, "be10000000", "login length 0x10"),
    (0xb9dd, "be11000000", "path allocation length 0x11"),
    (0xb0a6, "be0e000000", "bare request length 0xe"),
]


class Report:
    def __init__(self):
        self.failed = 0

    def line(self, ok, text):
        self.failed += not ok
        print(f"{'ok    ' if ok else 'FAILED'} {text}")


def check_contract(report, source):
    for name, pattern, origin in CONTRACT:
        report.line(re.search(pattern, source) is not None, f"{name}  [{origin}]")


def check_kext(report, contents):
    with (contents / "Info.plist").open("rb") as stream:
        plist = plistlib.load(stream)
    matches = [p for p in plist["IOKitPersonalities"].values()]
    for key, value in KEXT_PLIST.items():
        # Retry Count is only among the protocol characteristics.
        found = {repr(p.get(key, p["Protocol Characteristics"].get(key))) for p in matches}
        report.line(found == {repr(value)}, f"Info.plist {key} = {value!r}")
    report.line(all(p["IOPropertyMatch"]["Service Key"] == "targetdm" for p in matches),
                "Info.plist matches service key targetdm")
    image = (contents / "MacOS/AppleThunderboltUTDM").read_bytes()
    digest = hashlib.sha256(image).hexdigest()
    if digest != KEXT_SHA256:
        print(f"skip   code checks, this is another build of the kext ({digest})")
        return
    for offset, code, meaning in KEXT_CODE:
        raw = bytes.fromhex(code)
        report.line(image[offset:offset + len(raw)] == raw, f"kext {offset:#06x}: {meaning}")


def cut(source, pattern, end):
    """The text from the line matching pattern through the first line matching end."""
    start = re.search(pattern, source, re.M)
    if not start:
        raise LookupError(f"targetdm.c has no {pattern!r}")
    stop = re.compile(end, re.M).search(source, start.start())
    return source[start.start():stop.end()] + "\n"


def extract(source):
    parts = [line + "\n" for line in source.splitlines() if line.startswith("#define TDM_")]
    parts.append(cut(source, r"^enum tdm_op \{", r"^\};"))
    parts.append(cut(source, r"^struct tdm_control \{", r"^\};"))
    parts.append(cut(source, r"^static const uuid_t utdm_uuid", r";$"))
    parts.append(cut(source, r"^enum link_op \{", r"^\};"))
    parts.append(cut(source, r"^struct link_message \{", r"^\};"))
    parts.append(cut(source, r"^static const uuid_t link_uuid", r";$"))
    for function in ("link_exchange", "request_bond", "bond_link", "exchange", "build_cdb", "write_frames"):
        parts.append(cut(source, rf"^static [a-z_ ]+\b{function}\(", r"^\}"))
    return "\n".join(parts)


def run_unit(report, source):
    with tempfile.TemporaryDirectory() as work:
        try:
            Path(work, "extracted.h").write_text(extract(source))
        except LookupError as error:
            report.line(False, f"unit: {error}")
            return
        binary = Path(work, "unit")
        build = subprocess.run(["cc", "-std=gnu11", "-O1", "-Wall", "-Werror=implicit-function-declaration", "-I", work,
                                "-o", binary, TESTS / "unit.c"], capture_output=True, text=True)
        if build.returncode:
            print(build.stderr, end="")
            report.line(False, "unit: the driver's functions compile in userspace")
            return
        result = subprocess.run([binary], capture_output=True, text=True)
        for line in result.stdout.splitlines():
            if line.startswith(("ok ", "not ok ")):
                report.line(line.startswith("ok "), "unit: " + line.split(" - ", 1)[1])
            else:
                print("       " + line.strip())
        if result.returncode and not result.stdout:
            report.line(False, f"unit: exited {result.returncode}")


def run_build(report, tree):
    with tempfile.TemporaryDirectory() as work:
        for name in ("targetdm.c", "Makefile"):
            shutil.copy(tree / name, work)
        build = subprocess.run(["make", "-C", work, "KCFLAGS=-Werror"],
                               capture_output=True, text=True)
        if build.returncode:
            print(build.stdout[-2000:], build.stderr[-2000:], sep="\n")
        report.line(build.returncode == 0, "build: module compiles with -Werror")
        if build.returncode == 0:
            info = subprocess.run(["modinfo", "-F", "srcversion", Path(work, "targetdm.ko")],
                                  capture_output=True, text=True)
            print(f"       srcversion {info.stdout.strip()}")


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--source", type=Path, default=TESTS.parent / "targetdm.c",
                        help="driver source to check (default: this tree's)")
    parser.add_argument("--kext", type=Path, metavar="CONTENTS",
                        help="AppleThunderboltUTDM.kext/Contents, read and never run")
    parser.add_argument("--build", action="store_true",
                        help="also build the module for the running kernel")
    args = parser.parse_args()

    report = Report()
    source = args.source.read_text()
    print(f"source {args.source} sha256 {hashlib.sha256(source.encode()).hexdigest()[:16]}")
    check_contract(report, source)
    if args.kext:
        check_kext(report, args.kext)
    run_unit(report, source)
    if args.build:
        run_build(report, args.source.resolve().parent)
    print(f"{report.failed} failed" if report.failed else "all passed")
    return 1 if report.failed else 0


if __name__ == "__main__":
    sys.exit(main())
