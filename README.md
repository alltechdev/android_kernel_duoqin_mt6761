# Qin F21 Pro kernel

Linux 4.19.127 for the MediaTek MT6761, based on
[Jami Kettunen’s F21 Pro kernel](https://github.com/JamiKettunen/android_kernel_duoqin_mt6761/tree/b25d98b9f6cc7f39097bd3eea257b04ada7757b9),
which includes patches from the Nokia MT6761 kernel.

The kernel, all 17 modules and the GSL3680 touchscreen firmware build
from source. The Wi-Fi, Bluetooth and GPS drivers use MediaTek WMT.
The radios require vendor firmware.

Both cameras, the JPEG encoder and Awinic speaker routing are included.
The amplifier selects AW87359 or AW87391 firmware by chip ID.

Tested on revision 1. Revision 2 and GPS position fixes remain unverified.

## Build

Use Bash with Python 3, LLVM with SPARC support, Android Clang r383902,
AArch64 GNU binutils, GCC, make, bc, bison, flex, cpio and OpenSSL
development headers. Put the Clang toolchain’s `bin` first on `PATH`.

```bash
out="$PWD/out"
# Keep the stock module release string in Git checkouts.
touch .scmversion
python3 -B firmware/f21-gsl3680/build.py "$out/touch"
args=(O="$out" CONFIG_EXTRA_FIRMWARE_DIR="$out/touch" ARCH=arm64
      CROSS_COMPILE=aarch64-linux-gnu-
      CLANG_TRIPLE=aarch64-linux-gnu- CC=clang LD=ld.lld AR=llvm-ar
      NM=llvm-nm OBJCOPY=llvm-objcopy OBJDUMP=llvm-objdump STRIP=llvm-strip)
make "${args[@]}" k61v1_64_bsp_defconfig
bash scripts/kconfig/merge_config.sh -m -O "$out" "$out/.config" \
    arch/arm64/configs/duoqin_f21pro.config
make "${args[@]}" olddefconfig
make "${args[@]}" -j"$(nproc)" Image.gz dtbs
make "${args[@]}" -j"$(nproc)" modules
```

The kernel image is `out/arch/arm64/boot/Image.gz`. It needs a compatible
Android boot image and device tree before flashing.
