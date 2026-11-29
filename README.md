# Apple Thunderbolt Target Disk Mode for Linux

This module exposes LUN 0 of an Intel Mac in Thunderbolt Target Disk Mode as a Linux block device. The device name follows the Thunderbolt service and can change when you use another port. For example, service `1-1.0` appears as `/dev/tdm-1-1.0`.

## Install

The Omarchy Intel Mac base packages include the driver as `targetdm-dkms`. With that package and headers for your running kernel installed, load it with:

```sh
sudo modprobe targetdm
```

On other Linux installations, install your distribution's compiler, make, and running-kernel headers. Then build and load the module from this checkout:

```sh
make
sudo modprobe thunderbolt
sudo insmod ./targetdm.ko
```

For a persistent install from source, install DKMS and register the module sources:

```sh
sudo install -Dm644 -t /usr/src/targetdm-1.1 targetdm.c Makefile dkms.conf
sudo dkms install targetdm/1.1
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

The driver binds to version 1 of the `targetdm` XDomain service. Separate DMA ring pairs carry SCSI commands and status, and data in both directions. New login negotiates 4096-byte frames when the peer advertises them. The legacy login uses 2048-byte frames. One block command can span 256 frames, up to 1 MiB with 4096-byte frames.

The block queue keeps up to eight requests in flight on the host. It prepares DMA for queued requests while the current command transfers and uses status tags to associate responses with commands. The tested peer can drop commands sent before the preceding status, so a status frame gates the next command. The driver can then submit the next command while retiring the previous request's DMA completions. Aligned payload frames map block pages directly for DMA. Partial or discontiguous frames use coherent buffers.

Linux cache flushes fence queued requests and send SCSI SYNCHRONIZE CACHE. If a transport error leaves DMA or write completion ambiguous, the driver stops the rings and fails outstanding I/O. Unmount and reload to start a new session. Outstanding writes are not replayed automatically.

The wire reference is `AppleThunderboltUTDM` 3.0.7 from Catalina 10.15.7 recovery. The original implementation used build 19H15. The queued transport was cross-checked against build 19H2, whose kext executable has SHA-256 `1f3912a19cd217f3a755b62193f1f79975f8b789c498f873408fc3f2de7b8c99`. The Linux module builds without the Apple executable.

## Hardware verification

On an x86-64 Linux 7.3.5 T2 host and a Mac reporting one 10 Gb/s lane per direction, the driver matched 384 concurrent direct reads against SHA-256 checksums from the previous 4 KiB driver. Tests covered request sizes from 512 bytes to 1 MiB. The updated driver also wrote and fsynced a 64 MiB plus 512-byte file to the target's EFI volume. The file matched its checksum after unmount and reattach, and was removed.

The previous driver read at 8.9 MB/s in a 64 MiB direct-read test. With the installed DKMS module, three 1 GiB `fio` direct-read runs using 1 MiB I/O reached 510 MB/s at queue depth 1 and 534 MB/s at queue depths 4 and 8. These are host throughput measurements for this peer and workload.

The test host had one Target Disk Mode peer. The 2048-byte legacy mode, faster Thunderbolt and USB4 links, hot-unplug during active I/O, and suspend/resume still need hardware validation.
