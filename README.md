# JB-Reborn kernel for the Samsung GT-I8200 / GT-I8200Q (goldenve3g)

Linux kernel for the Galaxy S III mini VE (Marvell PXA988), used by the [JB-Reborn](https://github.com/FurkanDemirhan/jb-reborn)
Android 4.2.2 ROM. **Only for GT-I8200 and GT-I8200Q. Never flash it on a GT-I8190** (different SoC).

Base: [`zvihell/android_kernel_samsung_goldenve3g`](https://github.com/zvihell/android_kernel_samsung_goldenve3g) (Linux 3.4.5,
commit `a74bf172`).

## Branches

* `master`: Linux 3.4.113 plus the fixes below. **Known problem:** without commit `3014c440` (branch `wip-vibrator`) the video
  engine cannot map its memory and every photo is an empty file.
* `wip-vibrator`: `master`'s kernel source plus that uio fix and an unfinished vibrator change.
* The earlier 3.4.5 kernel of this repository (vermagic `3.4.5-2848715`, works with the stock modules) is commit `69446848`.

## What was changed and why

* **Update to Linux 3.4.113:** three-way merge of kernel.org 3.4.5 → 3.4.113 onto the vendor tree. The conflict decisions are in
  `patches/kernel/samsung/goldenve3g/CONFLICTS.md` of the main repository.
* **Later security fixes:** binder use-after-free (CVE-2019-2215), ashmem locking (CVE-2017-13216 class and a pin ioctl race),
  socket multicast list inheritance (CVE-2017-8890, CVE-2017-9076/9077 class), CVE-2018-9568, ping locking (CVE-2017-2671),
  timerfd (CVE-2017-10661), ION handle races (CVE-2016-9120).
* **Hardening:** the Bluetooth/FM driver no longer makes its device nodes world-writable; `physrw.ko` and `hwmap.ko`
  (raw physical memory access) are not built.
* **`jbr_goldenve3g_defconfig`:** KSM, swap, zram, zsmalloc and Samsung's RTCC2 trigger (used by `jbr_memtune` in the main
  repository), `LOCALVERSION="-jbr1"`.

**Still open:** CVE-2016-3841, SACK panic (CVE-2019-11477), stack clash. ION and the GPU driver stay open to apps because graphics
needs them. There is no seccomp, getrandom or memfd_create. This is an old kernel; do not treat it as secure.

## Build

Toolchain: AOSP `arm-eabi-4.6` (`prebuilts/gcc/linux-x86/arm/arm-eabi-4.6`). The upstream tree carries build leftovers, so work
on a copy without `.git` and remove them first (this is what `scripts/kernel/build-kernel.sh` of the main repository does, with
the same options taken from `config-3.4.113-jbr1`):

    rm -rf include/config .config
    export ARCH=arm CROSS_COMPILE=arm-eabi-
    make jbr_goldenve3g_defconfig
    make -j3 zImage modules

## Vermagic and modules

The kernel is `3.4.113-jbr1`. **Kernel and `/system/lib/modules` must come from the same build**: all modules (including Wi-Fi,
Bluetooth and the GPU's `galcore.ko`) are built from this tree. The stock `3.4.5-2848715` modules do not load into it, and these
do not load into the stock kernel; without `galcore.ko` the screen does not come up.

## Use with the main repository

Put this tree at `kernel/samsung/goldenve3g`. The boot image is this `zImage` plus the ramdisk of the ROM (page size 2048, kernel
`0x10008000`, ramdisk `0x11000000`, tags `0x10000100`). `scripts/cycle/flash-boot.sh boot.img <modules-dir>` in the main
repository writes the KERNEL partition and the modules together from a running ROM.

## Tested / not tested

Tested on a GT-I8200Q: the JB-Reborn boot image labelled `3.4.113-jbr1`, **built with the two `wip-vibrator` commits included**;
ROM self-test, Wi-Fi, Bluetooth on/off, photo and video recording. `master` without those two commits was not tested as a
finished image.

**Not tested:** calls, SMS and mobile data (never tested with a SIM), USB host, GPS fix, compass direction. The vibrator motor
does not move on the test phone, with or without the vibrator commit.

## Warning

Flashing a kernel can leave the phone unable to start. Back up the KERNEL partition first and make sure you can restore it
(`heimdall flash --KERNEL boot.img` from download mode). Never touch the EFS partition. No warranty.

## Licence and credits

GPL-2.0, see `COPYING`. Linux kernel developers; Samsung and Marvell (vendor sources); `zvihell`, whose tree and commits are the
base of this repository.
