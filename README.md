<img src="assets/logo.svg" alt="" width="88" height="88">

# Apple Thunderbolt Target Disk Mode for Linux

[![ci](https://github.com/arf-io/target-disk-mode/actions/workflows/ci.yml/badge.svg)](https://github.com/arf-io/target-disk-mode/actions/workflows/ci.yml)

This module exposes LUN 0 of a Mac in Thunderbolt Target Disk Mode as a Linux block device. The device name follows the Thunderbolt service and can change when you use another port. For example, service `1-1.0` appears as `/dev/tdm-1-1.0`.

It supports Thunderbolt Target Disk Mode only. The driver binds to a Thunderbolt service and has no USB code path.

## Install

The Omarchy Intel Mac base packages include the driver as `targetdm-dkms`. With that package and headers for your running kernel installed, load it with:

```sh
sudo modprobe targetdm
```

On other Linux installations, install your distribution's compiler, make, and running-kernel headers. The driver needs Thunderbolt kernel APIs that are missing from the 7.0.0-azure kernel headers of the GitHub Ubuntu 24.04 runners (`tb_ring_throttling`, `TB_MAX_FRAME_SIZE`, a `probe` callback that takes the service id). CI compiles it against the Linux 7.3.5 headers and never loads it. Then build and load the module from this checkout:

```sh
make
sudo modprobe thunderbolt
sudo insmod ./targetdm.ko
```

For a persistent install from source, install DKMS and register the module sources:

```sh
sudo install -Dm644 -t /usr/src/targetdm-1.5 targetdm.c Makefile dkms.conf
sudo dkms install targetdm/1.5
sudo modprobe targetdm
```

## Attach and mount

Start the target Mac in Target Disk Mode, connect it over Thunderbolt, and identify the block device:

```sh
lsblk -o NAME,SIZE,FSTYPE,RO,MOUNTPOINTS
```

The module attaches the disk read-write. Load it with `writable=0` for a read-only attach. For example, after confirming which partition is the target's FAT EFI volume, mount it with:

```sh
sudo blkid -p /dev/tdm-1-1.0p1
sudo mkdir -p /mnt/mac-efi
sudo mount -t vfat -o nosuid,nodev,noexec /dev/tdm-1-1.0p1 /mnt/mac-efi
```

Unmount every target volume before unloading the driver or disconnecting the cable:

```sh
sudo umount /mnt/mac-efi
sudo modprobe -r targetdm
```

## Transport

The driver binds to version 1 of the `targetdm` XDomain service. Separate DMA ring pairs carry SCSI commands and status, and data in both directions. New login negotiates 4096-byte frames when the peer advertises them. The legacy login uses 2048-byte frames. The driver starts with the largest read its data ring can hold, up to 8 MiB with 4096-byte frames or 4 MiB with 2048-byte frames. Before publishing the disk, it tests transfers above 1 MiB with a read. If the read fails, the driver drops the session and halves the transfer size, down to 1 MiB. Set a lower ceiling with `max_transfer_kib`. Write commands carry up to 1 MiB, set by `max_write_kib`, and larger write requests go out as several commands. Check both `max_hw_sectors_kb` and `max_sectors_kb` under the block device's sysfs `queue/` directory when selecting a benchmark size.

Login and path-allocation retries follow the recovery kext's five-second retry interval. A retry of the new login uses the original packet format. Each attempt has its own control ID so a late reply cannot be accepted as the response to a newer request.

### Link width

The Thunderbolt core bonds an XDomain link only with a peer that answers the USB4 inter-domain link state requests. With any other peer it switches lane 1 off, and the link runs at half its width. When the link comes up with one lane, the driver switches lane 1 back on and asks the lane adapters to bond before it opens a session. A bonded link carries both lanes, which is 20 Gb/s on 10 Gb/s lanes. Links that come up bonded stay as they are.

The target's lane adapters decide whether the bond completes. If it has not completed after ten seconds, or the target does not log in on the bonded link, the driver returns the link to one lane and attaches there. It does not ask the same target again until the module is reloaded. Load with `bond=0` to skip the request.

Each attach logs the lane speed, the lane count in each direction, the frame size, the transfer size, the write size, and the command depths. The same link figures are in `rx_speed`, `rx_lanes`, `tx_speed` and `tx_lanes` under the XDomain's sysfs directory.

### Write size

The target does not advertise how much payload it takes in one write command. Apple's initiator, `AppleThunderboltUTDM` 3.0.7, sets 1 MiB as the most it sends in one command, for reads and for writes, so a Mac never sends the target more. The driver follows that for writes. A write command carries at most 1 MiB, and a larger write request goes out as several commands, each acknowledged before the next is sent. `max_write_kib` sets the size, from 4 to 8192. Reads stay at up to 8 MiB, because the driver posts their receive buffers itself and tests that size with a read at each attach.

### Command pipeline

The block queue keeps up to eight requests in flight on the host. The driver sends the target one command at a time by default, as Apple's initiator does. `AppleThunderboltUTDM` makes one SCSI command object for a session and takes no second command while that one is out. `read_depth` from 2 to 8 pipelines reads. The driver then sends each read as soon as its receive descriptors are posted, without waiting for the status of the command before it. The receive ring holds descriptors for two full-size reads, 16 MiB with 4096-byte frames, so the next read's buffers are in place while the current one transfers. A session with end-to-end flow control posts one full-size read at a time, because posted descriptors are its credits. The login reply describes frame size and flow control and does not advertise a command queue depth, so the depth is a module parameter. At `read_depth=1` the driver posts a read's descriptors only when that read is next to go and the target owes no status, as version 1.3 did.

Payload frames carry no tags, so each direction's data stream belongs to commands by the order they were sent. Status frames carry tags, and the driver checks that they arrive in that order. A status out of order, or a failed read with other reads behind it, stops the session like any other fault. The first time a session that has overlapped commands stops, the driver resets the target, logs in again, and carries on with one command at a time for the rest of the attach. Reads run again in the new session, and so does any request the target had not received. A write that was sent and not acknowledged fails.

The default was 8 until that ran against a target. A Mac of protocol revision 2 on one 10 Gb/s lane answered the first eight overlapped 8 MiB reads out of order, logged as `SCSI status tag 4 overtook tag 5`. The session recovered, and the same reads matched their checksums one at a time.

Overlapped reads share one untagged stream. If the link loses a whole frame while another read follows, the later read's data fills the gap and the earlier read completes with wrong data. `read_depth=1` sends reads one at a time, and the same loss then times out.

Writes go one at a time by default, with nothing else in flight. A write's payload lands in the target's receive ring without end-to-end credits. If the target drops a frame there while another write's payload follows, it fills the gap from that payload and reports success. Sent alone, the same write times out and fails. `write_depth` from 2 to 8 pipelines writes and lets them overlap reads.

The disk reports its command size as its optimal I/O size, which sets readahead to twice that size. Buffered and filesystem reads then reach the target as full-size commands instead of 128 KiB ones.

### Buffers and faults

The driver prepares DMA for queued requests while earlier commands transfer. Scatter-gather DMA lets the IOMMU combine aligned 4096-byte fragments. Other contiguous ranges share a DMA mapping across multiple frames. Frames that cannot be mapped directly use coherent buffers allocated as needed. A 2048-byte receive frame can use direct DMA when the mapping still covers the controller's 4096-byte receive span.

Linux cache flushes fence queued requests and send SCSI SYNCHRONIZE CACHE. A SCSI error with a complete payload and nothing sent behind it fails the individual request. If a short payload or transport error leaves completion ambiguous, the driver stops the session, fails the outstanding I/O, resets the target and logs in again. Outstanding writes are not replayed. After five faults with no successful command between them the session stays down, as Apple's initiator gives up after five failures in a row. Unmount and reload to start a new one. With `recover=0` a session stays down after its first fault, apart from the single fallback to one command at a time.

The target has 30 seconds to finish a command, the time Apple's driver sets for reads and writes. The time runs from when the command is sent, so requests waiting behind it do not expire. A timeout logs the command's direction, size and sector.

System suspend flushes writable targets and drains block I/O before logging out. On resume, the driver bonds the link again if it had bonded it, and negotiates the paths again. It reopens the existing block queue only if the target still reports the same geometry and transfer limits.

The wire reference is `AppleThunderboltUTDM` 3.0.7 from Catalina 10.15.7 recovery. The original implementation used build 19H15. The queued transport was cross-checked against build 19H2, whose kext executable has SHA-256 `1f3912a19cd217f3a755b62193f1f79975f8b789c498f873408fc3f2de7b8c99`. The single SCSI command object and the values `tests/offline.py --kext` checks were read from a 3.0.7 executable with SHA-256 `d1a3fa05085199c22b12f945050856b84dede6505c067e3208fe9f6296d4cba8`. The Linux module builds without the Apple executable. The driver in macOS 27.2 has the same version number, the same 1 MiB command size and a 30-second read and write timeout.

## Hardware verification

Version 1.3 was tested over Thunderbolt 5, Thunderbolt 4, and USB4, on Apple silicon and Intel Macs. The figures in this section are from versions up to 1.3, which sent one command at a time over one lane.

The 1.5 code has run against one target, from a Titan Ridge host on Linux 7.3.7. The target is a Mac of protocol revision 2 that reports one 10 Gb/s lane in each direction. The build that ran is the one before the write limit, the 30-second timeout and recovery by default. It logged in with the new login and got 4096-byte frames without end-to-end flow control. The bond request timed out after ten seconds with `-110`, and the driver attached on one lane. `tests/live.py` read 24 ranges of 512 bytes to 8 MiB there, each with the same SHA-256 in one command as in several. Eight overlapped 8 MiB reads faulted, as described under Command pipeline, and passed one at a time.

Split writes, the 30-second timeout, recovery by default, a bonded link, the legacy login with its 2048-byte frames, and end-to-end flow control have not run against a target. `tests/offline.py` covers the control packets, the write split and the CDBs without one.

On an x86-64 Linux 7.3.5 T2 host and a Mac reporting one 10 Gb/s lane per direction, the driver matched 384 concurrent direct reads against SHA-256 checksums from the previous 4 KiB driver. Tests covered request sizes from 512 bytes to 1 MiB. The updated driver also wrote and fsynced a 64 MiB plus 512-byte file to the target's EFI volume. The file matched its checksum after unmount and reattach, and was removed.

The previous driver read at 8.9 MB/s in a 64 MiB direct-read test. With the installed DKMS module, three 1 GiB `fio` direct-read runs using 1 MiB I/O reached 510 MB/s at queue depth 1 and 534 MB/s at queue depths 4 and 8.

On the same 10 Gb/s link, 8 MiB reads reached 641 MB/s at queue depth 4. With the 32 µs interrupt moderation interval, a 1 GiB run achieved 636 MB/s and generated about 48,000 controller interrupts, down from 262,000 with moderation disabled. All 224 concurrent baseline checksum comparisons matched.

## Tests

`tests/offline.py` needs no target. It checks the values in `targetdm.c` that Apple's initiator fixes. It also cuts the driver's control packet, write size and CDB functions out of `targetdm.c` and runs them in userspace against `tests/unit.c`. Given a copy of the kext, it checks the instructions those values were read from. `--build` compiles the module for the running kernel.

```sh
python3 tests/offline.py
python3 tests/offline.py --build --kext /path/to/AppleThunderboltUTDM.kext/Contents
```

`tests/live.py` runs against every attached target, as root, and only reads unless told otherwise. It reports the loaded and the installed module, and checks the handshake and the link in the kernel log against sysfs. It then reads ranges from one block to the largest command at the start, middle and end of the disk with direct I/O, in one command and in several, and eight at a time against one at a time. The SHA-256 digests must match, and the driver must log nothing meanwhile, since it logs only when something goes wrong. It exits with status 3 if the target detaches, so a dropped link is not taken for bad data.

```sh
sudo python3 tests/live.py
```

The write test overwrites part of the target. Give it a disk or partition that holds nothing you need. It runs only when all of these hold:

- `--write --scratch` names the disk or partition to write to.
- `TDM_DESTRUCTIVE_WRITE` holds the target's Thunderbolt `unique_id`, which `tests/live.py` prints.
- Nothing on the disk is mounted, held or used as swap.
- It has a terminal, where it asks for the device path to be typed.
- The loaded driver has `max_write_kib`.

It saves the region to `--backup-dir` and prints the `dd` command that restores it. It writes a pattern in commands from one block to the largest request, below, at and above the write limit, and reads it back. It checks that the megabyte on either side is untouched, then restores the region and checks that too.

```sh
sudo TDM_DESTRUCTIVE_WRITE=<unique_id> python3 tests/live.py --write --scratch /dev/tdm-0-1.0p3 --length-mib 64
```

`tests/live_selftest.py` checks `tests/live.py` without a target. It feeds the handshake and fault checks the lines `targetdm.c` logs. As root it also runs the write test against a loop device over a file of its own, and compares the file with what the test reported.

```sh
sudo python3 tests/live_selftest.py
```

## Comparing builds

Record a read-only checksum baseline with the known-good module. Load the candidate with the desired transfer limit, then check the same offsets concurrently and benchmark that size. Keep the target unmounted so its contents and block-request counts stay stable across runs.

```sh
python3 tests/read_target.py record /dev/tdm-1-1.0 baseline.json
python3 tests/read_target.py check /dev/tdm-1-1.0 baseline.json --depth 8
python3 tests/read_target.py bench /dev/tdm-1-1.0 --max-kib 8192 --depth 4
python3 tests/read_target.py bench /dev/tdm-1-1.0 --max-kib 1024 --buffered
```

The benchmark requires `fio` with `libaio`. It prints the receive lane count and speed with each result. Compare the number of fio reads with the kernel's completed request count to catch cases where large userspace reads split into smaller commands. With `--buffered` the reads go through the page cache, and the request count shows the command size that readahead produces.

The data rings default to a 32 µs interrupt moderation interval. To compare intervals, change `data_irq_us` when loading the module. The setting accepts 0 to 128 microseconds.

## Releases

Each push to `main` reads `PACKAGE_VERSION` from `dkms.conf`. If the tag `v<version>` does not exist yet, the release workflow builds the module, tags that commit and publishes a release with a source archive, a DKMS source tarball and SHA-256 checksums; raise `PACKAGE_VERSION` to cut the next one.

## License

Copyright (c) 2026 Damien Heiser. The module and the test tool are licensed under the GNU General Public License, version 2; see [LICENSE](LICENSE).
