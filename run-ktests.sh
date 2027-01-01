#!/usr/bin/env bash
#
# Test the kernel module in a VM, so it can't harm the host.
# Run ./build.sh before this.

set -euo pipefail

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
KERNEL_RELEASE="${KERNEL_RELEASE:-$(uname -r)}"
BUILD_DIR="$ROOT_DIR/build/$(uname -m)-linux-$KERNEL_RELEASE"
QEMU="${QEMU:-qemu-system-x86_64}"
TIMEOUT="${TIMEOUT:-600}"

usage() {
    cat <<EOF
Usage: ./run-ktests.sh [test]

Runs all tests, or only these with [test] in their name.

Environment variables:
  KERNEL_RELEASE  Kernel version to test, like in "uname -r". The same as the
                  one that was used for ./build.sh.
  KERNEL          Path of the kernel image, if it can't be found.
  QEMU            QEMU executable (default: qemu-system-x86_64).
  TIMEOUT         Stop the VM after this many seconds (default: 600).
EOF
}

die() {
    echo "Error: $*" >&2
    exit 1
}

case "${1:-}" in
    -h|--help)
        usage
        exit 0
        ;;
    *[!a-z_]*)
        die "invalid test name: $1"
        ;;
esac
FILTER="${1:-}"

[[ "$(uname -m)" == x86_64 ]] || die "only x86_64 is supported currently"
for tool in "$QEMU" cpio gzip modprobe; do
    command -v "$tool" > /dev/null || die "$tool is not installed"
done

for file in kmod/ufedm.ko user/ktests/ufedm_ktest user/testd/testd; do
    [[ -f "$BUILD_DIR/$file" ]] ||
        die "$BUILD_DIR/$file doesn't exist, run ./build.sh"
done

if [[ -z "${KERNEL:-}" ]]; then
    for path in "/boot/vmlinuz-$KERNEL_RELEASE" \
        "/lib/modules/$KERNEL_RELEASE/vmlinuz"; do
        if [[ -e "$path" ]]; then
            KERNEL="$path"
            [[ ! -r "$path" ]] || break
        fi
    done
    [[ -n "${KERNEL:-}" ]] ||
        die "can't find the image of kernel $KERNEL_RELEASE, set KERNEL"
fi
# Ubuntu allows only root to read it
[[ -r "$KERNEL" ]] ||
    die "can't read $KERNEL, try: sudo install -m 644 $KERNEL /tmp/vmlinuz" \
        "&& KERNEL=/tmp/vmlinuz $0"

WORK="$(mktemp -d)"
trap 'rm -rf "$WORK"' EXIT
mkdir -p "$WORK/root"/{bin,modules}

# ------------------------------------------------
# Kernel modules
# ------------------------------------------------

# Copy a kernel module, decompressed
copy_module() {
    local name
    name="$(basename "$1")"
    name="${name%%.ko*}"

    case "$1" in
        *.zst) zstd -dcq "$1" > "$WORK/root/modules/$name.ko" ;;
        *.xz)  xz -dc "$1" > "$WORK/root/modules/$name.ko" ;;
        *.gz)  gzip -dc "$1" > "$WORK/root/modules/$name.ko" ;;
        *)     cp "$1" "$WORK/root/modules/$name.ko" ;;
    esac
    echo "$name"
}

# Print the files that are needed for a module, in the order of loading. The
# last one is the module itself. Built-in modules aren't printed.
module_files() {
    modprobe -S "$KERNEL_RELEASE" --show-depends "$1" |
        awk '$1 == "insmod" { print $2 }'
}

FILES="$(module_files nandsim)" ||
    die "kernel $KERNEL_RELEASE has no nandsim module"
[[ -n "$FILES" ]] || die "nandsim has to be a module, and not built-in"

# The tests load nandsim on their own
touch "$WORK/root/modules/dependencies"
for file in $FILES; do
    name="$(copy_module "$file")"
    [[ "$name" == nandsim ]] ||
        echo "$name" >> "$WORK/root/modules/dependencies"
done

# ufedm could need more than nandsim does, like support for SPI NAND
for dep in $(modinfo -F depends "$BUILD_DIR/kmod/ufedm.ko" | tr ',' ' '); do
    for file in $(module_files "$dep"); do
        name="$(copy_module "$file")"
        grep -qx "$name" "$WORK/root/modules/dependencies" ||
            echo "$name" >> "$WORK/root/modules/dependencies"
    done
done

# Some tests are skipped without this one
for file in $(module_files cmdlinepart 2> /dev/null || true); do
    name="$(copy_module "$file")"
done

cp "$BUILD_DIR/kmod/ufedm.ko" "$WORK/root/modules/"
cp "$BUILD_DIR/user/testd/testd" "$WORK/root/bin/"
cp "$BUILD_DIR/user/ktests/ufedm_ktest" "$WORK/root/init"

(cd "$WORK/root" && find . | cpio --quiet -o -H newc | gzip -1) \
    > "$WORK/initramfs.gz"

# ------------------------------------------------
# VM
# ------------------------------------------------

# slub_debug finds usage of freed memory, and panic=-1 with -no-reboot stops
# the VM after a crash.
CMDLINE="console=ttyS0 loglevel=3 panic=-1 oops=panic slub_debug=FZPU"
[[ -z "$FILTER" ]] || CMDLINE+=" KTEST_FILTER=$FILTER"

if [[ -w /dev/kvm ]]; then
    ACCEL=(-enable-kvm -cpu host)
else
    echo "KVM is not available, so this is going to be slower"
    ACCEL=(-accel tcg)
fi

echo "Testing with kernel $KERNEL_RELEASE"
timeout --foreground "$TIMEOUT" "$QEMU" "${ACCEL[@]}" \
    -m 1024 -smp 2 -nographic -no-reboot -nic none \
    -kernel "$KERNEL" -initrd "$WORK/initramfs.gz" -append "$CMDLINE" \
    < /dev/null 2>&1 |
    sed -u 's/\r//g; s/\x1b\[[0-9;?]*[A-Za-z]//g; s/\x1bc//g' | tee "$WORK/output" || true

# A crash of the kernel doesn't print this line
grep -qx "KTESTS SUCCEEDED" "$WORK/output" || die "the tests failed"
