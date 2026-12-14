# JB-Reborn kernel for the Samsung GT-I8200 (Galaxy S III mini VE, goldenve3g)

Fork of `zvihell/android_kernel_samsung_goldenve3g` (Linux 3.4.5, Marvell PXA988). The **source is unmodified**; the JB-Reborn
changes are one defconfig, `arch/arm/configs/jbr_goldenve3g_defconfig` (= `cyanogenmod_goldenve3g_defconfig` plus):

| option | why |
|---|---|
| `CONFIG_KSM=y` | kernel samepage merging for the JB-Reborn memory tuner (`jbr_memtune`) |
| `CONFIG_SWAP, ZRAM, ZSMALLOC, ZRAM_FOR_ANDROID, ZRAM_FOR_RTCC2 = y` | compressed swap + Samsung RTCC trigger (the stock kernel has them, the cyanogen defconfig does not) |
| `CONFIG_LOCALVERSION="-2848715"`, `LOCALVERSION_AUTO` off | the prebuilt Vivante `galcore.ko` of the stock firmware has vermagic `3.4.5-2848715`; any other version string makes `insmod` fail and SurfaceFlinger crashes |

Build (AOSP `arm-eabi-4.6` toolchain, copy the tree out of a dirty git checkout first, `O=` builds refuse dirty trees):

    make ARCH=arm CROSS_COMPILE=arm-eabi- jbr_goldenve3g_defconfig
    make ARCH=arm CROSS_COMPILE=arm-eabi- -j8 zImage

Pack `arch/arm/boot/zImage` with a ramdisk into a boot.img (page 2048, kernel 0x10008000, ramdisk 0x11000000, tags 0x10000100) and flash
it with Heimdall (`--KERNEL`). Never use `make oldconfig` on a defconfig that depends on `ZRAM && ANDROID`: run it twice
(the dependent options default to `n` on the first pass). Project: https://github.com/FurkanDemirhan/jb-reborn
