<img src="assets/logo.svg" alt="" width="88" height="88">

# Apple Thunderbolt Target Disk Mode for Linux

[![ci](https://github.com/arf-io/target-disk-mode/actions/workflows/ci.yml/badge.svg)](https://github.com/arf-io/target-disk-mode/actions/workflows/ci.yml)

This module exposes LUN 0 of an Intel Mac in Thunderbolt Target Disk Mode as a Linux block device. The device name follows the Thunderbolt service and can change when you use another port. For example, service `1-1.0` appears as `/dev/tdm-1-1.0`.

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
sudo install -Dm644 -t /usr/src/targetdm-1.3 targetdm.c Makefile dkms.conf
sudo dkms install targetdm/1.3
sudo modprobe targetdm
```

## Attach and mount

Start the target Mac in Target Disk Mode, connect it over Thunderbolt, and identify the block device:

```sh
lsblk -o NAME,SIZE,FSTYPE,RO,MOUNTPOINTS
```

The module attaches read-only by default. To enable writes with the installed module, unmount any target volumes before reloading:

```sh
sudo modprobe -r targetdm
sudo modprobe targetdm writable=1
```

When loading a build directly, pass `writable=1` to `insmod ./targetdm.ko`. For example, after confirming which partition is the target's FAT EFI volume, mount it with:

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

The driver binds to version 1 of the `targetdm` XDomain service. Separate DMA ring pairs carry SCSI commands and status, and data in both directions. New login negotiates 4096-byte frames when the peer advertises them. The legacy login uses 2048-byte frames. The driver starts with the largest transfer its data ring can hold, up to 8 MiB with 4096-byte frames or 4 MiB with 2048-byte frames. Before publishing the disk, it tests transfers above 1 MiB with a read. If the read fails, the driver drops the session and halves the transfer size, down to 1 MiB. Set a lower ceiling with `max_transfer_kib`. Check both `max_hw_sectors_kb` and `max_sectors_kb` under the block device's sysfs `queue/` directory when selecting a benchmark size.

Login and path-allocation retries follow the recovery kext's five-second retry interval. A retry of the new login uses the original packet format. Each attempt has its own control ID so a late reply cannot be accepted as the response to a newer request.

The block queue keeps up to eight requests in flight on the host. It prepares DMA for queued requests while the current command transfers and uses status tags to associate responses with commands. The tested peer can drop commands sent before the preceding status, so a status frame gates the next command. The driver can then submit the next command while retiring the previous request's DMA completions. Scatter-gather DMA lets the IOMMU combine aligned 4096-byte fragments. Other contiguous ranges share a DMA mapping across multiple frames. Frames that cannot be mapped directly use coherent buffers allocated as needed. A 2048-byte receive frame can use direct DMA when the mapping still covers the controller's 4096-byte receive span.

The login reply describes frame size and flow control. It does not advertise command queue depth. For peers that can overlap reads and writes, `duplex=1` allows one unacknowledged command per direction. Each direction keeps its own status fence because its payload frames carry no tags.

Linux cache flushes fence queued requests and send SCSI SYNCHRONIZE CACHE. A SCSI error with a complete payload fails the individual request. If a short payload or transport error leaves completion ambiguous, the driver stops the rings and fails outstanding I/O. Unmount and reload to start a new session. The experimental `recover=1` option attempts one management reset and a fresh login. Outstanding writes are not replayed automatically.

System suspend flushes writable targets and drains block I/O before logging out. On resume, the driver negotiates the paths again. It reopens the existing block queue only if the target still reports the same geometry and transfer limits.

The wire reference is `AppleThunderboltUTDM` 3.0.7 from Catalina 10.15.7 recovery. The original implementation used build 19H15. The queued transport was cross-checked against build 19H2, whose kext executable has SHA-256 `1f3912a19cd217f3a755b62193f1f79975f8b789c498f873408fc3f2de7b8c99`. The Linux module builds without the Apple executable.

## Hardware verification

Every measurement and checksum count in this section is the author's own, taken on one Linux host and one Mac. Nobody else has reproduced them.

On an x86-64 Linux 7.3.5 T2 host and a Mac reporting one 10 Gb/s lane per direction, the driver matched 384 concurrent direct reads against SHA-256 checksums from the previous 4 KiB driver. Tests covered request sizes from 512 bytes to 1 MiB. The updated driver also wrote and fsynced a 64 MiB plus 512-byte file to the target's EFI volume. The file matched its checksum after unmount and reattach, and was removed.

The previous driver read at 8.9 MB/s in a 64 MiB direct-read test. With the installed DKMS module, three 1 GiB `fio` direct-read runs using 1 MiB I/O reached 510 MB/s at queue depth 1 and 534 MB/s at queue depths 4 and 8. These are host throughput measurements for this peer and workload.

To compare builds, record a read-only checksum baseline with the known-good module. Load the candidate with the desired transfer limit, then check the same offsets concurrently and benchmark that size. Keep the target unmounted so its contents and block-request counts stay stable across runs.

```sh
python3 tests/read_target.py record /dev/tdm-1-1.0 baseline.json
python3 tests/read_target.py check /dev/tdm-1-1.0 baseline.json --depth 8
python3 tests/read_target.py bench /dev/tdm-1-1.0 --max-kib 8192 --depth 4
```

The benchmark requires `fio` with `libaio`. Compare the number of fio reads with the kernel's completed request count to catch cases where large userspace reads split into smaller commands.

The data rings default to a 32 µs interrupt moderation interval. To compare intervals, change `data_irq_us` when loading the module. The setting accepts 0 to 128 microseconds.

On the same 10 Gb/s link, 8 MiB reads reached 641 MB/s at queue depth 4. With the 32 µs interval, a 1 GiB run achieved 636 MB/s and generated about 48,000 controller interrupts, down from 262,000 with moderation disabled. All 224 concurrent baseline checksum comparisons matched.

The 8 MiB results are from the fast build before automatic transfer downshift and duplex mode were added. Those features passed simulated checks. Legacy 2048-byte frames, live recovery, suspend/resume, and throughput on faster Thunderbolt and USB4 links still need hardware validation.

## Releases

Each push to `main` reads `PACKAGE_VERSION` from `dkms.conf`. If the tag `v<version>` does not exist yet, the release workflow builds the module, tags that commit and publishes a release with a source archive, a DKMS source tarball and SHA-256 checksums; raise `PACKAGE_VERSION` to cut the next one.

## License

The module and the test tool are MIT licensed and may alternatively be used under GPL-2.0; see [LICENSE](LICENSE). The module declares `Dual MIT/GPL`, so loading it does not taint the kernel.
