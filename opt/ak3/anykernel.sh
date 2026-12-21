### AnyKernel3 Ramdisk Mod Script
## osm0sis @ xda-developers
## OnePlus 13 (SM8750) Linux 6.18 GKI + embedded zstd driver layer

### AnyKernel setup
# global properties
properties() { '
kernel.string=OnePlus 13 Linux 6.18 (__KERNEL_RELEASE__)
do.devicecheck=1
do.modules=0
do.systemless=0
do.cleanup=1
do.cleanuponabort=0
device.name1=OP5D55L1
device.name2=CPH2653
device.name3=CPH2649
device.name4=CPH2655
device.name5=PJZ110
device.name6=dodge
device.name7=OP5CF9L1
supported.versions=
supported.patchlevels=
supported.vendorpatchlevels=
'; } # end properties

### AnyKernel install
# boot partition (header v4, ramdisk=0; preserves live OTA AVB VBMeta props)
BLOCK=boot;
IS_SLOT_DEVICE=1;
RAMDISK_COMPRESSION=auto;
PATCH_VBMETA_FLAG=0;
NO_MAGISK_CHECK=1;
NO_VBMETA_PARTITION_PATCH=1;

# import functions/variables and setup patching - see for reference (DO NOT REMOVE)
. tools/ak3-core.sh;

K618_CMDLINE='__K618_CMDLINE__';

# boot header v4 has no ramdisk (initramfs lives inside Image via CONFIG_INITRAMFS_SOURCE)
split_boot;

if [ -f "$SPLITIMG/header" ] && [ -n "$K618_CMDLINE" ]; then
  grep -v '^cmdline=' "$SPLITIMG/header" > "$SPLITIMG/header.tmp" || true;
  printf 'cmdline=%s\n' "$K618_CMDLINE" >> "$SPLITIMG/header.tmp";
  mv -f "$SPLITIMG/header.tmp" "$SPLITIMG/header";
fi;

flash_boot;
## end boot install
