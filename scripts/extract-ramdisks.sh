#!/usr/bin/env bash
set -euo pipefail

# Extract boot.img and vendor.img ramdisks for Samsung Galaxy Tab A9+ Wi-Fi (SM-X210) from the user's own stock images.

usage() {
  cat << 'EOF'
Usage: extract-ramdisks.sh --boot <boot.img> --vendor_boot <vendor_boot.img> --out <ramdisk_dir>

Options:
  --boot <path>   Path to stock boot.img (e.g. /path/to/boot.img)
  --vendor_boot <path> Path to stock vendor_boot.img (EROFS or ext4)
  --out <dir>     Target ramdisk directory (e.g. /mnt/rootfs/ramdisks)
  -h, --help      Show this help
EOF
}

BOOT_IMG=""
VENDOR_BOOT_IMG=""
OUT_DIR=""

while [ $# -gt 0 ]; do
  case "$1" in
    --boot) BOOT_IMG="$2"; shift 2 ;;
    --vendor_boot) VENDOR_BOOT_IMG="$2"; shift 2 ;;
    --out) OUT_DIR="$2"; shift 2 ;;
    -h|--help) usage; exit 0 ;;
    *) echo "Unknown argument: $1" >&2; usage; exit 1 ;;
  esac
done

if [ -z "$BOOT_IMG" ] || [ -z "$VENDOR_BOOT_IMG" ] || [ -z "$OUT_DIR" ]; then
  usage; exit 1
fi

WORK="$(mktemp -d)"

# Extract the boot and vendor_boot ramdisks
echo "[1/2] Extracting boot ramdisk files..."
unpack_bootimg --boot_img "$BOOT_IMG" --out "$WORK/boot"
if [ -f "$WORK/boot/ramdisk" ]; then
    gunzip -c "$WORK/boot/ramdisk" > "$WORK/boot/ramdisk.uncompressed"
fi
mkdir -p "$WORK/boot/ramdisk_extracted"
(cd "$WORK/boot/ramdisk_extracted" && cpio -idm < "$WORK/boot/ramdisk.uncompressed" || true)
cp -r "$WORK/boot/ramdisk_extracted/avb" "$OUT_DIR"
cp "$WORK/boot/ramdisk_extracted/dpolicy" "$OUT_DIR"

echo "[2/2] Extracting vendor_boot ramdisk..."
unpack_bootimg --boot_img "$VENDOR_BOOT_IMG" --out "$WORK/vendor_boot"
cp "$WORK/vendor_boot/vendor_ramdisk" "$OUT_DIR"

echo "Done. Ramdisk files extracted to:"
echo "  $OUT_DIR"
