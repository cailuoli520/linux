#!/usr/bin/env bash
# Yunluo (Redmi Pad, MT8781/MT6789) mainline 7.3 build + pack script (v2).
#
# Ported from the old yunluo tree's build-yunluo-v2.sh, adapted to:
#   * the MT6895-Mainline 7.3 tree (branch 7.3-mt6895-xiaomi-xaga)
#   * out-of-tree builds, so the source tree stays clean for git
#
# Flow: merge config -> DTB first -> Image.gz (DTB is embedded into the
# image by CONFIG_YUNLUO_EMBEDDED_DTB, so the order matters) -> rebuild the
# external initramfs -> pack boot.img + vendor_boot.img.
set -euo pipefail

WORK_DIR="$(cd "$(dirname "$0")" && pwd)"
BUILD_DIR="${BUILD_DIR:-$WORK_DIR/../build-yunluo-7.3}"
OUT="${OUT:-$WORK_DIR/../out-yunluo}"
JOBS="${JOBS:-8}"

# Stock ROM images used as packing templates.
STOCK_DIR="${STOCK_DIR:-$WORK_DIR/../tools/yunluo_images_OS1.0.8.0.ULYCNXM/yunluo_images_OS1.0.8.0.ULYCNXM_14.0/images}"
STOCK_VENDOR_BOOT="$STOCK_DIR/vendor_boot.img"

# Android clang r547379 from the workspace tools tree.
CLANG_BINDIR="${CLANG_BINDIR:-$WORK_DIR/../tools/clang-r547379/bin}"
export PATH="$CLANG_BINDIR:$PATH"
# Never spill to /tmp: it is a quota-limited tmpfs on this host.
export TMPDIR="${TMPDIR:-$WORK_DIR/../.tmp}"

# External initramfs repository (userspace WMT autostart, ADB stack, ...).
INITRAMFS_REPO="${INITRAMFS_REPO:-$WORK_DIR/../yunluo-initramfs}"
[ -d "$INITRAMFS_REPO" ] || INITRAMFS_REPO="$WORK_DIR/../yunluo-initramfs"
INITRAMFS_CPIO="$INITRAMFS_REPO/out/initramfs.cpio.gz"

mkdir -p "$OUT" "$TMPDIR"

echo "=== Yunluo 7.3 build ==="
echo "  source:    $WORK_DIR"
echo "  build dir: $BUILD_DIR"
echo "  output:    $OUT"
echo "  jobs:      $JOBS"
echo ""

cd "$WORK_DIR"

echo "==> [1/5] Merge kernel config (defconfig + yunluo.config)"
ARCH=arm64 LLVM=1 scripts/kconfig/merge_config.sh -m -O "$BUILD_DIR" \
    arch/arm64/configs/defconfig arch/arm64/configs/yunluo.config > /dev/null
make ARCH=arm64 LLVM=1 O="$BUILD_DIR" olddefconfig
grep -q '^CONFIG_YUNLUO_EMBEDDED_DTB=y' "$BUILD_DIR/.config" || {
    echo "ERROR: CONFIG_YUNLUO_EMBEDDED_DTB missing - the DTB would not be embedded"; exit 1; }

echo "==> [2/5] Build DTB, then Image.gz (DTB is embedded, order matters)"
make ARCH=arm64 LLVM=1 O="$BUILD_DIR" -j"$JOBS" mediatek/mt8781-yunluo.dtb
make ARCH=arm64 LLVM=1 O="$BUILD_DIR" -j"$JOBS" Image.gz

echo "==> [3/5] Rebuild the external initramfs"
if [ -d "$INITRAMFS_REPO" ]; then
    ( cd "$INITRAMFS_REPO" && ./build.sh )
    cp "$INITRAMFS_CPIO" "$OUT/initramfs.cpio.gz"
else
    echo "ERROR: initramfs repo not found at $INITRAMFS_REPO"; exit 1
fi

echo "==> [4/5] Pack boot.img (kernel with embedded DTB)"
python3 tools/pack-yunluo.py boot \
    "$BUILD_DIR/arch/arm64/boot/Image.gz" - "$OUT/boot.img"

echo "==> [5/5] Pack vendor_boot.img (initramfs + stock DTB)"
[ -f "$STOCK_VENDOR_BOOT" ] || { echo "ERROR: stock vendor_boot.img missing: $STOCK_VENDOR_BOOT"; exit 1; }
python3 tools/pack-yunluo.py vendorboot \
    "$STOCK_VENDOR_BOOT" "$OUT/initramfs.cpio.gz" "$OUT/vendor_boot.img"

echo ""
echo "==> Inspecting images"
python3 tools/pack-yunluo.py inspect "$OUT/boot.img" "$OUT/vendor_boot.img"

echo ""
echo "=== Build complete ==="
ls -lh "$OUT/boot.img" "$OUT/vendor_boot.img" "$OUT/initramfs.cpio.gz"
sha256sum "$OUT/boot.img" "$OUT/vendor_boot.img" | sed 's/^/  /'
echo ""
echo "To flash (unlocked bootloader, device in fastboot):"
echo "  fastboot flash boot        $OUT/boot.img"
echo "  fastboot flash vendor_boot $OUT/vendor_boot.img"
echo "  fastboot reboot"
