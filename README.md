# Apple Thunderbolt Target Disk Mode for Linux

This out-of-tree module exposes LUN 0 of a Mac in Thunderbolt Target Disk Mode as a Linux block device. On the tested Thunderbolt 3 host and Thunderbolt 2 peer, Linux creates `/dev/tdm-1-1.0` and three partition devices. The name follows the Thunderbolt service, so it can change when you use another port.

## Build and use

Build against the headers for the running kernel. For read/write access, run these commands from this directory after booting Linux.

```sh
make
sudo insmod ./targetdm.ko writable=1
lsblk -o NAME,SIZE,RO,MOUNTPOINTS
```

Omit `writable=1` to attach read-only. On this machine, the target's EFI partition is `/dev/tdm-1-1.0p1`, labeled `ARCHMAC`. To work with its files after identifying it with `blkid`:

```sh
sudo blkid -p /dev/tdm-1-1.0p1
sudo mkdir -p /mnt/mac-efi
sudo mount -t vfat -o nosuid,nodev,noexec /dev/tdm-1-1.0p1 /mnt/mac-efi
```

Unmount every target partition before ending the session. With just the EFI mounted:

```sh
sudo umount /mnt/mac-efi
sudo rmmod targetdm
```

## Transport

The module binds to the XDomain service `targetdm`, protocol ID 1, version 1, revision 2. It sends the new-login request and negotiates two outgoing and two incoming paths. One pair carries SCSI command and status frames. The other pair carries payloads. Control traffic uses the kernel XDomain configuration API. The four DMA rings use protocol-defined frame markers 1 and 2. Linux documents the service in its [Thunderbolt sysfs ABI](https://github.com/torvalds/linux/blob/master/Documentation/ABI/testing/sysfs-bus-thunderbolt).

The reference was `AppleThunderboltUTDM` 3.0.7 from this host's Catalina 10.15.7 recovery image, build 19H15. The executable's SHA-256 is `d1a3fa05085199c22b12f945050856b84dede6505c067e3208fe9f6296d4cba8`. The Linux module implements the protocol in C and builds without the Apple executable.

The block queue serializes requests and transfers up to 4096 bytes per command. It translates Linux cache flushes to SCSI SYNCHRONIZE CACHE. A failed transport command stops subsequent I/O for that session so a delayed completion cannot be attributed to another write. To recover, unmount the target, unload the module, and establish a new session.

## Hardware verification

Tested on this host's x86-64 7.3.5 T2 kernel. The peer reported 1,953,525,168 logical sectors of 512 bytes. Linux read its GPT and exposed all three partitions. On the FAT32 EFI partition, two newly created files of 16,421 and 1,048,583 bytes survived fsync and unmount. The larger file matched byte for byte after unloading and reloading the driver. Its SHA-256 on both sides of the test was `66d1360aed69c7c86a1acc3641614e54ebdec0cba59ba952be6c73b40c7c6718`. Both files were removed.

The EFI volume had its FAT dirty bit set before testing. The read-only filesystem checks before and after testing reported the same boot-sector difference, file count, and allocated cluster count. Testing covered orderly session teardown and reattachment on this particular Mac. Physical hot-unplug during I/O, suspend/resume, larger disks requiring 16-byte SCSI commands, and other protocol revisions are unverified.
