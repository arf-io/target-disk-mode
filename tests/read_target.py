#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0 OR MIT
"""Compare raw Target Disk Mode reads across builds and measure throughput."""

import argparse
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import mmap
import os
from pathlib import Path
import random
import stat
import subprocess


def read_number(path):
    return int(path.read_text())


def target_sysfs(device):
    info = os.stat(device)
    if not stat.S_ISBLK(info.st_mode):
        raise ValueError(f"{device} is not a block device")
    path = Path(f"/sys/dev/block/{os.major(info.st_rdev)}:{os.minor(info.st_rdev)}")
    target = path.resolve(strict=True)
    if not target.name.startswith("tdm-") or (target / "partition").exists():
        raise ValueError(f"{device} is not a whole Target Disk Mode disk")
    return target


def payload_digest(fd, offset, length):
    with mmap.mmap(-1, length) as buffer:
        actual = os.preadv(fd, [buffer], offset)
        if actual != length:
            raise OSError(f"short read at {offset}: expected {length}, got {actual}")
        return hashlib.sha256(buffer).hexdigest()


def read_ranges(capacity, logical, maximum):
    sizes = sorted({logical, 4096, 4096 + logical, 65536, 1 << 20,
                    maximum - logical, maximum})
    sizes = [length for length in sizes
             if length > 0 and length <= min(maximum, capacity) and length % logical == 0]
    generator = random.Random(42)
    for length in sizes:
        for offset in (0, logical, 17 << 20, 64 << 20):
            if offset + length <= capacity:
                yield offset, length
        for _ in range(4):
            yield generator.randrange((capacity - length) // logical + 1) * logical, length


def check_reads(args, fd, capacity, logical):
    if args.mode == "record":
        maximum = args.max_kib * 1024
        rows = [(offset, length, payload_digest(fd, offset, length))
                for offset, length in read_ranges(capacity, logical, maximum)]
        with args.manifest.open("x") as output:
            json.dump({"capacity": capacity, "logical": logical, "reads": rows}, output)
        print(f"Recorded {len(rows)} direct-read checksums")
        return

    with args.manifest.open() as source:
        manifest = json.load(source)
    if (manifest["capacity"], manifest["logical"]) != (capacity, logical):
        raise ValueError("target capacity or logical block size changed")
    if not manifest["reads"]:
        raise ValueError("baseline has no recorded reads")
    rows = manifest["reads"] * args.repeat
    random.Random(42).shuffle(rows)

    def verify(row):
        offset, length, expected = row
        if payload_digest(fd, offset, length) != expected:
            raise OSError(f"checksum mismatch at byte {offset} for {length} bytes")

    with ThreadPoolExecutor(max_workers=args.depth) as workers:
        for _ in workers.map(verify, rows):
            pass
    print(f"Matched {len(rows)} direct reads at queue depth {args.depth}")


def controller_interrupts(target):
    for parent in target.parents:
        irqs = {path.name for path in (parent / "msi_irqs").glob("[0-9]*")}
        if irqs:
            break
    else:
        return None
    try:
        lines = Path("/proc/interrupts").read_text().splitlines()
    except OSError:
        return None
    if not lines:
        return None
    cpus = len(lines[0].split())
    counts = [sum(map(int, fields[1:1 + cpus]))
              for line in lines[1:] if (fields := line.split())
              and fields[0].rstrip(":") in irqs]
    return sum(counts) if counts else None


def benchmark(args, target, capacity, logical):
    hardware = read_number(target / "queue/max_hw_sectors_kb")
    effective = read_number(target / "queue/max_sectors_kb")
    block = args.max_kib * 1024
    volume = min(args.mib << 20, capacity) // block * block
    if args.max_kib > min(hardware, effective):
        raise ValueError(f"requested {args.max_kib} KiB exceeds the queue limits "
                         f"of {hardware} KiB hardware and {effective} KiB effective")
    if block % logical or not volume:
        raise ValueError("benchmark size must fit an aligned transfer on the target")

    stats = target / "stat"
    before = int(stats.read_text().split()[0])
    interrupts_before = controller_interrupts(target)
    # A buffered run drops the device's page cache first, so readahead sizes the commands.
    mode = (["--direct=0", "--invalidate=1", "--ioengine=psync"] if args.buffered else
            ["--direct=1", "--invalidate=0", "--ioengine=libaio", f"--iodepth={args.depth}"])
    result = subprocess.run(
        ["fio", "--readonly", "--name=targetdm", f"--filename={args.device}",
         "--rw=read", *mode, f"--bs={block}", f"--size={volume}",
         "--eta=never", "--output-format=json"],
        check=True, stdout=subprocess.PIPE, text=True,
    )
    after = int(stats.read_text().split()[0])
    interrupts_after = controller_interrupts(target)
    job = json.loads(result.stdout)["jobs"][0]
    read = job["read"]
    if job["error"] or read["io_bytes"] != volume:
        raise OSError(f"expected {volume} benchmark bytes, completed {read['io_bytes']}")
    for parent in target.parents:
        if (parent / "rx_speed").is_file() and (parent / "rx_lanes").is_file():
            speed = (parent / "rx_speed").read_text().strip()
            lanes = read_number(parent / "rx_lanes")
            print(f"Thunderbolt receive link: {lanes} lane(s) at {speed}")
            break
    print(f"{read['bw_bytes'] / 1e6:.1f} MB/s at {args.max_kib} KiB, "
          + ("buffered" if args.buffered else f"queue depth {args.depth}"))
    print(f"fio completed {read['total_ios']} reads, kernel completed "
          f"{after - before} block requests")
    if interrupts_before is not None and interrupts_after is not None:
        print(f"Thunderbolt controller delivered {interrupts_after - interrupts_before} "
              "interrupts during the run")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("mode", choices=("record", "check", "bench"))
    parser.add_argument("device")
    parser.add_argument("manifest", type=Path, nargs="?")
    parser.add_argument("--max-kib", type=int, default=8192)
    parser.add_argument("--depth", type=int, default=4)
    parser.add_argument("--repeat", type=int, default=4)
    parser.add_argument("--mib", type=int, default=1024)
    parser.add_argument("--buffered", action="store_true",
                        help="benchmark through the page cache instead of direct I/O")
    args = parser.parse_args()
    if not 4 <= args.max_kib <= 8192 or not 1 <= args.depth <= 32:
        parser.error("use 4-8192 KiB and a queue depth of 1-32")
    if args.repeat < 1 or args.mib < 1:
        parser.error("repeat and MiB count must be positive")
    if args.mode != "bench" and args.manifest is None:
        parser.error("record and check need a manifest path")

    try:
        target = target_sysfs(args.device)
        capacity = read_number(target / "size") * 512
        logical = read_number(target / "queue/logical_block_size")
        if args.mode == "bench":
            benchmark(args, target, capacity, logical)
        else:
            fd = os.open(args.device, os.O_RDONLY | os.O_DIRECT)
            try:
                check_reads(args, fd, capacity, logical)
            finally:
                os.close(fd)
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        parser.exit(1, f"{error}\n")


if __name__ == "__main__":
    main()
