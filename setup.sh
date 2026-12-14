#!/bin/bash
# Install the existing-key Goodix 27c6:55a4 library beside the distro libfprint.
# Does not replace the packaged library and does not edit PAM.
# --check alone reads the USB id and does not open the reader.
# --install, and --check with --credentials, open the reader for the
# read-only preflight in scripts/preflight.py. That preflight does not
# write a key, firmware, configuration, or template.
set -euo pipefail
umask 077

repo=https://github.com/MrDaila007/goodix-55a4-existing-key
asset=libfprint-2.so.2.0.0
# SHA-256 of the release build from this tree. A source rebuild will differ; use --build.
pin=e76255a4e5720bffec8d42b4ee50c734ad1eb987ef54f31e187502d0314bc675
root=$(cd -- "$(dirname -- "$0")" && pwd)
libdir=/usr/local/lib/goodix-fprint
cred_dir=/var/lib/goodix-55a4
cred_dest=$cred_dir/credentials.bin
dropin_dir=/etc/systemd/system/fprintd.service.d
dropin=$dropin_dir/goodix-55a4.conf
packaged=/lib/x86_64-linux-gnu/libfprint-2.so.2
# Packages the tested Ubuntu 24.04 build linked. Installed only for --build,
# and only after the reader preflight succeeds.
build_packages=(
    meson ninja-build pkg-config gcc g++
    libglib2.0-dev libgusb-dev libgudev-1.0-dev libnss3-dev
    libpixman-1-dev libcairo2-dev libssl-dev libopencv-dev doctest-dev
)
# Used only to talk to the reader before any driver build.
preflight_packages=(python3 python3-usb python3-openssl)

action=help
want_build=no
want_release=no
force=no
credentials=
binary=
remove_credentials=no

usage() {
    cat <<EOF
Usage:
  sudo $0 --install --credentials /path/to/credentials.bin
  sudo $0 --install --release --credentials FILE
  sudo $0 --install --build --credentials FILE
  sudo $0 --install --binary /path/to/$asset --credentials FILE
  $0 --check
  sudo $0 --check --credentials FILE
  sudo $0 --remove

--install asks for one of two sources when neither --release nor --build
is given:

  1) the latest GitHub release library
  2) a build of these sources

Before that choice, --install stops fprintd and runs scripts/preflight.py.
The preflight reads the firmware version, the existing key status, and the
OTP length, then starts TLS with the key in the credentials file. It does
not write a key, firmware, configuration, or template. If the reader is not
USB 27c6:55a4, the version is not a GF32 _RTSEC_APP_100 name, the status
does not match the file, or TLS does not finish, the script stops. It does
not install the driver build packages and it does not compile.

--check without --credentials only looks at the USB id in sysfs and does
not send a command. sudo --check --credentials FILE runs the same preflight
and does not install the library. --force skips the sysfs id check only.
The preflight still runs.

The release library is x86-64 and must match SHA-256
$pin
A release checksum file has to name that same hash. It cannot replace the pin.
The library is installed only when this system can load OpenCV 4.6:
libopencv_core.so.406, libopencv_imgproc.so.406, and
libopencv_features2d.so.406.

The credentials file is yours. It must be a regular file of exactly 64
bytes: 32-byte TLS-PSK, then 32-byte key status. This script does not
recover a key and does not write one to the sensor.

--remove deletes the drop-in and $libdir only.
--remove-credentials also deletes $cred_dest when it is a regular file.
Prints in /var/lib/fprint, PAM, and the packaged libfprint file stay.
EOF
}

die() {
    echo "$0: $*" >&2
    exit 2
}

need_root() {
    if [[ $EUID -ne 0 ]]; then
        die "run as root"
    fi
}

sha256_of() {
    sha256sum -- "$1" | awk '{print $1}'
}

is_elf() {
    local magic
    magic=$(od -An -t x1 -N 4 -- "$1" | tr -d ' \n')
    [[ $magic == 7f454c46 ]]
}

check_reader() {
    local d vendor product name found=0 other=""
    [[ -d /sys/bus/usb/devices ]] || die "sysfs USB devices are not available"
    for d in /sys/bus/usb/devices/*; do
        [[ -f $d/idVendor && -f $d/idProduct ]] || continue
        vendor=$(tr -d '[:space:]' < "$d/idVendor")
        product=$(tr -d '[:space:]' < "$d/idProduct")
        [[ $vendor == 27c6 ]] || continue
        name=
        if [[ -f $d/product ]]; then
            name=$(tr -d '\n' < "$d/product")
        fi
        if [[ $product == 55a4 ]]; then
            found=1
            echo "Reader: USB 27c6:55a4 ${name:-<no product string>} (${d##*/})"
            if [[ -n $name && $name != "Goodix FingerPrint Device" ]]; then
                echo "Warning: this 27c6:55a4 product string is not the tested 'Goodix FingerPrint Device'."
            fi
        else
            other+=" ${product}${name:+ ($name)}"
        fi
    done
    if [[ $found -eq 0 ]]; then
        echo "No USB 27c6:55a4 Goodix FingerPrint Device is connected." >&2
        if [[ -n $other ]]; then
            echo "Other Goodix devices:${other}" >&2
        fi
        echo "The tested reader is 27c6:55a4. 27c6:55b4 was not part of that test." >&2
        die "refusing to install or build for a reader this tree was not tested on"
    fi
}

check_host() {
    if [[ $force == yes ]]; then
        echo "Reader check skipped because --force was set."
        return 0
    fi
    check_reader
    if [[ ! -x /usr/libexec/fprintd ]] && ! command -v fprintd >/dev/null 2>&1; then
        die "fprintd is not installed. Install the distro fprintd package first. This script does not change PAM."
    fi
}

choose_source() {
    local answer
    if [[ -n $binary ]]; then
        return 0
    fi
    if [[ $want_build == yes && $want_release == yes ]]; then
        die "pass only one of --release or --build"
    fi
    if [[ $want_build == yes || $want_release == yes ]]; then
        return 0
    fi
    echo "Install from:"
    echo "  1) the latest GitHub release (prebuilt x86-64 library)"
    echo "  2) these sources (installs the Ubuntu build packages, then compiles)"
    if [[ ! -r /dev/tty ]]; then
        die "pass --release or --build"
    fi
    read -r -p "Choose 1 or 2: " answer </dev/tty
    case $answer in
        1) want_release=yes ;;
        2) want_build=yes ;;
        *) die "choose 1 or 2, or pass --release or --build" ;;
    esac
}

check_credentials() {
    local src=$1 size mode
    [[ -n $src && $src == /* ]] || die "credentials path must be absolute"
    [[ -L $src ]] && die "credentials path must not be a symlink"
    [[ -f $src ]] || die "credentials path must be a regular file"
    size=$(stat -c %s -- "$src")
    [[ $size -eq 64 ]] || die "credentials file must be exactly 64 bytes"
    mode=$(stat -c %a -- "$src")
    [[ $((8#$mode & 8#077)) -eq 0 ]] || die "credentials file must not be readable by group or other"
}

verify_hash() {
    local file=$1 sums=$2 got line
    got=$(sha256_of "$file")
    [[ $got == "$pin" ]] || die "library SHA-256 does not match the published pin $pin"
    if [[ -f $sums ]]; then
        line=$(awk -v name="$asset" '$2 == name { print $1; exit }' "$sums")
        [[ -n $line ]] || die "release checksum file has no line for $asset"
        [[ $line == "$pin" ]] || die "release checksum file does not match the published pin"
        [[ $got == "$line" ]] || die "release library does not match its checksum"
    fi
    echo "Library matches the published pin."
}

obtain_release() {
    local dest=$1 sums=$2
    [[ $(uname -m) == x86_64 ]] || die "the release library is x86-64. Pass --build on $(uname -m)"
    command -v curl >/dev/null 2>&1 || die "curl is required to download the release"
    curl -fsSL --retry 2 -o "$dest" \
        "$repo/releases/latest/download/$asset" \
        || die "no release library at $repo/releases/latest . Pass --build to compile the sources"
    if ! curl -fsSL --retry 2 -o "$sums" \
        "$repo/releases/latest/download/SHA256SUMS"; then
        rm -f -- "$sums"
    fi
    verify_hash "$dest" "$sums"
    echo "Using the latest GitHub release library."
}

ensure_preflight_packages() {
    local missing=() pkg
    if python3 -c 'import usb.core, OpenSSL.SSL' >/dev/null 2>&1; then
        return 0
    fi
    for pkg in "${preflight_packages[@]}"; do
        if ! dpkg -s "$pkg" >/dev/null 2>&1; then
            missing+=("$pkg")
        fi
    done
    [[ ${#missing[@]} -gt 0 ]] || missing=("${preflight_packages[@]}")
    [[ -x /usr/bin/apt-get ]] || die "missing Python USB and TLS modules. Install: ${missing[*]}"
    echo "Installing preflight packages: ${missing[*]}"
    DEBIAN_FRONTEND=noninteractive apt-get update
    DEBIAN_FRONTEND=noninteractive apt-get install -y "${missing[@]}"
    python3 -c 'import usb.core, OpenSSL.SSL' >/dev/null 2>&1 \
        || die "python3 still cannot import usb.core and OpenSSL.SSL"
}

run_preflight() {
    local sealed=$1
    [[ -f $root/scripts/preflight.py ]] || die "scripts/preflight.py is missing"
    [[ -f $sealed && ! -L $sealed ]] || die "sealed credentials file is missing"
    ensure_preflight_packages
    python3 "$root/scripts/preflight.py" --self-test
    echo "Stopping fprintd so the preflight can open the reader."
    systemctl stop fprintd.service || true
    python3 "$root/scripts/preflight.py" --credentials "$sealed"
    echo "Preflight passed. fprintd stays stopped until the next client starts it."
}

seal_credentials() {
    local src=$1 dest=$2
    check_credentials "$src"
    command -v python3 >/dev/null 2>&1 || die "python3 is required to copy the credentials file"
    python3 - "$src" "$dest" <<'PY'
import os, sys
src, dest = sys.argv[1], sys.argv[2]
fd = os.open(src, os.O_RDONLY | os.O_CLOEXEC | os.O_NOFOLLOW)
try:
    data = os.read(fd, 65)
finally:
    os.close(fd)
if len(data) != 64:
    sys.stderr.write("credentials file changed while it was being copied\n")
    raise SystemExit(2)
out = os.open(dest, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_CLOEXEC, 0o600)
try:
    written = os.write(out, data)
finally:
    os.close(out)
if written != 64:
    sys.stderr.write("sealed credentials file is short\n")
    raise SystemExit(2)
PY
    [[ $(stat -c %s -- "$dest") -eq 64 ]] || die "sealed credentials file is not 64 bytes"
}

soname_present() {
    local soname=$1 ldconfig_bin
    if [[ -e /lib/x86_64-linux-gnu/$soname || -e /usr/lib/x86_64-linux-gnu/$soname ]]; then
        return 0
    fi
    ldconfig_bin=$(command -v ldconfig || true)
    if [[ -z $ldconfig_bin && -x /sbin/ldconfig ]]; then
        ldconfig_bin=/sbin/ldconfig
    fi
    [[ -n $ldconfig_bin ]] || return 1
    "$ldconfig_bin" -p 2>/dev/null | grep -F -q "$soname"
}

require_runtime_deps() {
    local file=$1 soname tool
    tool=
    if command -v readelf >/dev/null 2>&1; then
        tool=readelf
    elif command -v llvm-readelf >/dev/null 2>&1; then
        tool=llvm-readelf
    else
        die "readelf is required before the library is installed"
    fi
    for soname in libopencv_core.so.406 libopencv_imgproc.so.406 libopencv_features2d.so.406; do
        "$tool" -d "$file" | grep -F -q "[$soname]" \
            || die "library is missing $soname. The tested build needs OpenCV 4.6"
        soname_present "$soname" \
            || die "this system cannot load $soname. Install OpenCV 4.6, or build on a machine that has it"
    done
    echo "OpenCV 4.6 runtime libraries are present."
}

restore_partial_install() {
    if [[ ${dropin_written:-no} == yes ]]; then
        if [[ -f $tmp/backup/dropin ]]; then
            mv -fT -- "$tmp/backup/dropin" "$dropin" || true
        else
            rm -f -- "$dropin" || true
        fi
    fi
    if [[ ${cred_written:-no} == yes ]]; then
        if [[ -f $tmp/backup/cred ]]; then
            install -m 600 -- "$tmp/backup/cred" "$cred_dest" || true
        else
            rm -f -- "$cred_dest" || true
        fi
    fi
    if [[ ${lib_written:-no} == yes ]]; then
        if [[ -f $tmp/backup/lib ]]; then
            install -m 755 -- "$tmp/backup/lib" "$libdir/libfprint-2.so.2" || true
        else
            rm -f -- "$libdir/libfprint-2.so.2" || true
        fi
    fi
}

cleanup_install() {
    local status=$?
    if [[ $status -ne 0 && ${install_done:-no} != yes ]]; then
        if [[ ${lib_written:-no} == yes || ${cred_written:-no} == yes || ${dropin_written:-no} == yes ]]; then
            echo "Install stopped. Restoring files this run wrote." >&2
            restore_partial_install
        fi
    fi
    if [[ -n ${tmp:-} && -d $tmp ]]; then
        rm -rf -- "$tmp"
    fi
}

install_build_packages() {
    local missing=() pkg
    [[ -x /usr/bin/apt-get ]] || die "apt-get is required to install build packages. On this distribution install: ${build_packages[*]}"
    for pkg in "${build_packages[@]}"; do
        if ! dpkg -s "$pkg" >/dev/null 2>&1; then
            missing+=("$pkg")
        fi
    done
    if [[ ${#missing[@]} -eq 0 ]]; then
        echo "Build packages are already installed."
        return 0
    fi
    echo "Installing build packages: ${missing[*]}"
    DEBIAN_FRONTEND=noninteractive apt-get update
    DEBIAN_FRONTEND=noninteractive apt-get install -y "${missing[@]}"
}

build_library() {
    local dest=$1
    install_build_packages
    command -v meson >/dev/null 2>&1 || die "meson is not installed"
    command -v ninja >/dev/null 2>&1 || die "ninja is not installed"
    if [[ ! -f $root/build/build.ninja ]]; then
        meson setup "$root/build" --buildtype=release \
            -Ddrivers=goodixtls55x4 -Dintrospection=false -Ddoc=false
    fi
    ninja -C "$root/build" libfprint/libfprint-2.so.2.0.0
    [[ -f $root/build/libfprint/$asset ]] || die "build did not produce $asset"
    cp -- "$root/build/libfprint/$asset" "$dest"
    echo "Built $asset from this tree. SHA-256 $(sha256_of "$dest")"
}

refuse_symlink() {
    local path=$1 label=$2
    if [[ -L $path ]]; then
        die "$label must not be a symlink"
    fi
}

same_file() {
    [[ -e $1 && -e $2 && $(stat -c %d:%i -- "$1") == $(stat -c %d:%i -- "$2") ]]
}

install_library() {
    local src=$1 dest=$libdir/libfprint-2.so.2
    is_elf "$src" || die "library is not an ELF file"
    [[ -f $src && ! -L $src ]] || die "library source must be a regular file"
    [[ $src != "$packaged" ]] || die "refusing to copy the packaged library onto itself"
    refuse_symlink "$libdir" "library directory"
    refuse_symlink "$dest" "library destination"
    if same_file "$dest" "$packaged"; then
        die "refusing to overwrite the packaged library"
    fi
    install -d -m 755 -- "$libdir"
    refuse_symlink "$libdir" "library directory"
    refuse_symlink "$dest" "library destination"
    if same_file "$dest" "$packaged"; then
        die "refusing to overwrite the packaged library"
    fi
    if [[ -f $dest && ! -L $dest ]]; then
        cp -a -- "$dest" "$tmp/backup/lib"
    fi
    install -m 755 -- "$src" "$dest"
    lib_written=yes
    refuse_symlink "$dest" "library destination"
    [[ $(sha256_of "$dest") == $(sha256_of "$src") ]] \
        || die "installed library hash does not match the file that was copied"
    if same_file "$dest" "$packaged"; then
        die "refusing to overwrite the packaged library"
    fi
}

write_dropin() {
    local dropin_tmp
    refuse_symlink "$dropin_dir" "drop-in directory"
    refuse_symlink "$dropin" "drop-in"
    install -d -m 755 -- "$dropin_dir"
    refuse_symlink "$dropin_dir" "drop-in directory"
    refuse_symlink "$dropin" "drop-in"
    if [[ -f $dropin && ! -L $dropin ]]; then
        cp -a -- "$dropin" "$tmp/backup/dropin"
    fi
    dropin_tmp=$(mktemp "$dropin_dir/.goodix-55a4.conf.XXXXXX")
    cat > "$dropin_tmp" <<EOF
[Service]
Environment=LD_LIBRARY_PATH=$libdir
Environment=GOODIX55X4_CREDENTIALS_FILE=$cred_dest
EOF
    chmod 644 -- "$dropin_tmp"
    mv -fT -- "$dropin_tmp" "$dropin"
    dropin_written=yes
}

install_credentials() {
    local src=$1 owner mode
    refuse_symlink "$cred_dir" "credential directory"
    refuse_symlink "$cred_dest" "credential destination"
    if [[ -e $cred_dest && ! -f $cred_dest ]]; then
        die "credential destination must be a regular file"
    fi
    if [[ -e $cred_dest && $src -ef $cred_dest ]]; then
        owner=$(stat -c %u -- "$cred_dest")
        mode=$(stat -c %a -- "$cred_dest")
        [[ $owner -eq 0 ]] || die "credentials already at the destination must be owned by root"
        [[ $((8#$mode & 8#077)) -eq 0 ]] || die "credentials already at the destination must not be readable by group or other"
        [[ $(stat -c %s -- "$cred_dest") -eq 64 ]] || die "credential destination is not 64 bytes"
        return 0
    fi
    install -d -m 755 -- "$cred_dir"
    refuse_symlink "$cred_dir" "credential directory"
    refuse_symlink "$cred_dest" "credential destination"
    if [[ -f $cred_dest && ! -L $cred_dest ]]; then
        cp -a -- "$cred_dest" "$tmp/backup/cred"
    fi
    install -m 600 -- "$src" "$cred_dest"
    cred_written=yes
    refuse_symlink "$cred_dest" "credential destination"
    [[ -f $cred_dest ]] || die "credential destination is not a regular file"
    [[ $(stat -c %u -- "$cred_dest") -eq 0 ]] || die "credential destination is not owned by root"
    [[ $(stat -c %s -- "$cred_dest") -eq 64 ]] || die "credential destination is not 64 bytes"
}

do_install() {
    local lib sealed
    need_root
    check_host
    [[ -n $credentials ]] || die "--credentials is required"
    check_credentials "$credentials"
    tmp=$(mktemp -d)
    mkdir -p -- "$tmp/backup"
    lib_written=no
    cred_written=no
    dropin_written=no
    install_done=no
    trap cleanup_install EXIT
    sealed=$tmp/credentials.bin
    seal_credentials "$credentials" "$sealed"
    run_preflight "$sealed"
    choose_source
    lib=$tmp/$asset
    if [[ -n $binary ]]; then
        [[ -f $binary && ! -L $binary ]] || die "--binary must be a regular file"
        cp -- "$binary" "$lib"
        echo "Using --binary. SHA-256 $(sha256_of "$lib")"
    elif [[ $want_build == yes ]]; then
        build_library "$lib"
    else
        obtain_release "$lib" "$tmp/SHA256SUMS"
    fi
    require_runtime_deps "$lib"
    install_library "$lib"
    install_credentials "$sealed"
    write_dropin
    systemctl daemon-reload
    install_done=yes
    systemctl stop fprintd.service || true
    echo "Installed $libdir/libfprint-2.so.2"
    echo "fprintd will load it on the next client. PAM was not edited."
    echo "The preflight sent 0xA8, 0xE4, 0xA6, and TLS. Key status matched before and after TLS."
    echo "It did not send a key write, a firmware write, or a template."
}

do_remove() {
    need_root
    systemctl stop fprintd.service || true
    rm -f -- "$dropin"
    rm -rf -- "$libdir"
    if [[ $remove_credentials == yes && -f $cred_dest && ! -L $cred_dest ]]; then
        rm -f -- "$cred_dest"
    fi
    systemctl daemon-reload
    echo "Removed the drop-in and $libdir. The packaged library, PAM, and stored prints were left in place."
}

while [[ $# -gt 0 ]]; do
    case $1 in
        --install) action=install ;;
        --release) action=install; want_release=yes ;;
        --build) action=install; want_build=yes ;;
        --check) action=check ;;
        --force) force=yes ;;
        --remove) action=remove ;;
        --remove-credentials) remove_credentials=yes ;;
        --credentials)
            shift
            [[ $# -gt 0 ]] || die "--credentials needs a path"
            credentials=$1
            ;;
        --binary)
            shift
            [[ $# -gt 0 ]] || die "--binary needs a path"
            binary=$1
            action=install
            ;;
        -h|--help) action=help ;;
        *) die "unknown argument: $1" ;;
    esac
    shift
done

case $action in
    help) usage ;;
    check)
        check_reader
        if [[ -n $credentials ]]; then
            need_root
            check_credentials "$credentials"
            tmp=$(mktemp -d)
            trap cleanup_install EXIT
            seal_credentials "$credentials" "$tmp/credentials.bin"
            run_preflight "$tmp/credentials.bin"
            echo "Preflight passed. No library was installed."
        else
            echo "USB id check passed. No command was sent to the reader."
            echo "The key preflight is: sudo $0 --check --credentials /absolute/path/credentials.bin"
        fi
        ;;
    install) do_install ;;
    remove) do_remove ;;
esac
