#!/usr/bin/env bash
# Build pstar (Motorola edge s pro, kona, MMI-S1RAA32.54-37-4) kernel Image with KernelSU-Next legacy (manual hooks).
set -euo pipefail
HERE=$(cd "$(dirname "$0")" && pwd)
W=${W:-$HOME/w}; mkdir -p "$W"; cd "$W"
# tag MMI-S1RAA32.54-37-4 = 4dae1f33 adds "fuse: Porting fuse passthrough" which the stock (Jun 2022) kernel does NOT have
# (stock fuse_* GPL export CRCs differ, no passthrough strings in stock Image) -> build its parent.
KCOMMIT=7006fb9a2ac46c6bb7758e4c426cbcacd548d7eb
KSU_REF=${KSU_REF:-aff55cb161b41be6668079b32db9b8609c7640fa}   # KernelSU-Next 'legacy' branch
OUTDIR=${OUTDIR:-$GITHUB_WORKSPACE/out-artifacts}; mkdir -p "$OUTDIR"

echo "::group::toolchains"
mkdir -p tc/clang tc/gcc64 tc/gcc32
[ -x tc/clang/bin/clang ] || curl -fsSL --retry 5 "https://android.googlesource.com/platform/prebuilts/clang/host/linux-x86/+archive/refs/heads/android11-release/clang-r383902b.tar.gz" | tar xz -C tc/clang
[ -x tc/gcc64/bin/aarch64-linux-android-ld ] || curl -fsSL --retry 5 "https://android.googlesource.com/platform/prebuilts/gcc/linux-x86/aarch64/aarch64-linux-android-4.9/+archive/refs/heads/android11-release.tar.gz" | tar xz -C tc/gcc64
[ -x tc/gcc32/bin/arm-linux-androideabi-ld ] || curl -fsSL --retry 5 "https://android.googlesource.com/platform/prebuilts/gcc/linux-x86/arm/arm-linux-androideabi-4.9/+archive/refs/heads/android11-release.tar.gz" | tar xz -C tc/gcc32
export PATH="$W/tc/clang/bin:$W/tc/gcc64/bin:$W/tc/gcc32/bin:$PATH"
clang --version | head -1; aarch64-linux-android-ld --version | head -1
echo "::endgroup::"

echo "::group::sources"
if [ ! -f k/Makefile ]; then
  mkdir -p k
  curl -fsSL --retry 5 "https://codeload.github.com/MotorolaMobilityLLC/kernel-msm/tar.gz/$KCOMMIT" | tar xz -C k --strip-components=1
fi
# Qualcomm techpacks built into the stock Image (display/SDE, camera, video) live in separate MMI repos
for tp in display camera video; do
  if [ ! -f k/techpack/$tp/Makefile ]; then
    mkdir -p k/techpack/$tp
    curl -fsSL --retry 5 "https://codeload.github.com/MotorolaMobilityLLC/kernel-msm-techpack-$tp/tar.gz/refs/tags/MMI-S1RAA32.54-37-4" | tar xz -C k/techpack/$tp --strip-components=1
  fi
done
ls k/techpack
if [ ! -d k/KernelSU-Next/.git ]; then
  git clone https://github.com/KernelSU-Next/KernelSU-Next k/KernelSU-Next
fi
git -C k/KernelSU-Next checkout -q "$KSU_REF"
# 4.19.157 has no strscpy_pad (added in 5.3); KSU's version gate assumes 4.14.222+ has it
git -C k/KernelSU-Next log -1 --format='KSU-Next %H %cd %s'
echo "KSU commit count: $(git -C k/KernelSU-Next rev-list --count HEAD)  tag: $(git -C k/KernelSU-Next describe --tags --abbrev=0)"
# setup.sh equivalent (symlink + Makefile/Kconfig entries)
cd k
ln -sfn ../KernelSU-Next/kernel drivers/kernelsu
grep -q kernelsu drivers/Makefile || printf '\nobj-$(CONFIG_KSU) += kernelsu/\n' >> drivers/Makefile
grep -q 'source "drivers/kernelsu/Kconfig"' drivers/Kconfig || sed -i '/endmenu/i\source "drivers/kernelsu/Kconfig"' drivers/Kconfig
grep -q ksu_handle_sys_reboot kernel/reboot.c || python3 "$HERE/apply_hooks.py" .
if ! grep -q strscpy_pad include/linux/string.h; then
  sed -i 's/#if LINUX_VERSION_CODE >= KERNEL_VERSION(4, 14, 222)/#if 0 \/* no strscpy_pad in this 4.19 tree *\//' KernelSU-Next/kernel/compat/kernel_compat.h
  grep -n "no strscpy_pad" KernelSU-Next/kernel/compat/kernel_compat.h
fi
echo "::endgroup::"

MK=(make -C "$W/k" O="$W/out" ARCH=arm64 CC=clang CLANG_TRIPLE=aarch64-linux-gnu- \
    CROSS_COMPILE=aarch64-linux-android- CROSS_COMPILE_ARM32=arm-linux-androideabi- \
    LOCALVERSION=+ KBUILD_BUILD_USER=nobody KBUILD_BUILD_HOST=android-build)

echo "::group::config"
mkdir -p "$W/out"
cp "$HERE/stock.config" "$W/out/.config"
cd "$W/k"
scripts/config --file "$W/out/.config" -e KSU -e KSU_MANUAL_HOOK -d KSU_DEBUG -d MODULE_SIG_FORCE
"${MK[@]}" olddefconfig
cp "$W/out/.config" "$OUTDIR/config-ksu"
diff -u "$HERE/stock.config" "$W/out/.config" > "$OUTDIR/config.diff" || true
cat "$OUTDIR/config.diff"
REL=$("${MK[@]}" -s kernelrelease | tail -1)
echo "kernelrelease=$REL"; echo "$REL" > "$OUTDIR/kernelrelease.txt"
[ "$REL" = "4.19.157-perf+" ] || { echo "WRONG kernelrelease"; exit 1; }
echo "::endgroup::"

echo "::group::build"
rc=0; "${MK[@]}" -k -j"$(nproc)" Image > "$OUTDIR/build.log" 2>&1 || rc=$?
grep -E "error:|KernelSU|KSU|Hook mode" "$OUTDIR/build.log" | head -200 || true
if [ $rc != 0 ]; then tail -150 "$OUTDIR/build.log"; exit 1; fi
echo "::endgroup::"

cp "$W/out/arch/arm64/boot/Image" "$OUTDIR/Image"
gzip -9 -k -c "$W/out/arch/arm64/boot/Image" > "$OUTDIR/Image.gz"
cp "$W/out/System.map" "$OUTDIR/System.map"
# exported-symbol CRCs of the new vmlinux (absolute __crc_ symbols)
aarch64-linux-android-nm "$W/out/vmlinux" | awk '$3 ~ /^__crc_/ {sub("__crc_","",$3); print $3, "0x"$1}' | sort > "$OUTDIR/vmlinux_crcs.txt"
wc -l "$OUTDIR/vmlinux_crcs.txt"
grep -a -o "Linux version 4.19[^\n]*" "$OUTDIR/Image" | head -1 || true
cd "$OUTDIR" && sha256sum Image Image.gz config-ksu > SHA256SUMS && cat SHA256SUMS
