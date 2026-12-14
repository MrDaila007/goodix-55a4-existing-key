# Setup

[`setup.sh`](setup.sh) is the install path. It checks the reader before it installs the driver build packages or compiles.

```bash
./setup.sh --check
sudo ./setup.sh --check --credentials /absolute/path/credentials.bin
sudo ./setup.sh --install --credentials /absolute/path/credentials.bin
```

`--check` alone reads the USB id from sysfs and does not open the reader. The root form can install `python3`, `python3-usb`, and `python3-openssl` when they are missing. It then stops `fprintd` and opens the reader. [`scripts/preflight.py`](scripts/preflight.py) reads the firmware version (`0xA8`), the existing key status (`0xE4`, flags `0xbb020007`, length 32, offset 0), and the OTP length (`0xA6`). It then starts TLS with the 32-byte key in your file, accepting only `PSK-AES128-CBC-SHA256`. The driver allows the TLS 1.2 cipher list `ALL`, and this check does not capture an image. It prints the version string and whether the status matched. It does not print the key or the status bytes. If the version is not a `GF32` name containing `_RTSEC_APP_100`, the status does not match your file, or TLS does not finish, the script stops. A matching status is not a copy of the whole firmware image.

`--build` then installs the longer package list below, including `libcairo2-dev`. The script copies your credentials file once and uses that copy for both the preflight and the install. A release checksum cannot replace the published library pin. The drop-in is written only after OpenCV 4.6 (`libopencv_core.so.406`, `libopencv_imgproc.so.406`, and `libopencv_features2d.so.406`) is present.

The script does not replace the packaged `libfprint` file and does not edit PAM. Password login stays available. If the key file is missing, or the status in that file does not match the sensor, activation fails. It does not fall back to provisioning a new key.

Use `setup.sh`. The commands below are the later steps it runs after the preflight. They do not repeat that check. The key file is installed before the `fprintd` drop-in.

## Build

Install the build dependencies. On that host the libfprint dependencies were already present, and `libopencv-dev` and `doctest-dev` were added. OpenCV is required because this driver matches with SIGFM.

```bash
sudo apt install meson ninja-build pkg-config gcc g++ \
  libglib2.0-dev libgusb-dev libgudev-1.0-dev libnss3-dev \
  libpixman-1-dev libcairo2-dev libssl-dev libopencv-dev doctest-dev
```

From the repository root:

```bash
meson setup build --buildtype=release \
  -Ddrivers=goodixtls55x4 -Dintrospection=false -Ddoc=false
ninja -C build libfprint/libfprint-2.so.2.0.0
```

Do not run `ninja install`. That would replace the distro library.

## Install the library beside the distro copy

```bash
sudo install -d -m 755 /usr/local/lib/goodix-fprint
sudo install -m 755 build/libfprint/libfprint-2.so.2.0.0 \
  /usr/local/lib/goodix-fprint/libfprint-2.so.2
```

Do this only after the preflight has passed, and only when `libopencv_core.so.406`, `libopencv_imgproc.so.406`, and `libopencv_features2d.so.406` are installed. Do not write the drop-in yet.

## Your key file

`GOODIX55X4_CREDENTIALS_FILE` must be an absolute path to a regular file you own on that machine. The tested service runs as root and cannot read a file under a home directory.

The file is exactly 64 bytes:

1. 32 bytes: the TLS-PSK already provisioned on the reader by Windows.
2. 32 bytes: the key-status value the reader returns for a preset-PSK read with flags `0xbb020007`.

Mode `0600`. Not a symlink. Owner is root, or the same user `fprintd` runs as. No extra bytes.

This repository does not include a key, a Windows backup, or a program that recovers one. You supply the file from your own machine. The driver never writes those bytes back to the sensor.

Place it at the path named in the drop-in, or change that one environment line to your path:

```bash
sudo install -d -m 755 /var/lib/goodix-55a4
sudo install -m 600 /path/to/your-credentials.bin /var/lib/goodix-55a4/credentials.bin
```

## Point fprintd at that library

Write the drop-in only after the library and the key file are both in place.

```bash
sudo install -d -m 755 /etc/systemd/system/fprintd.service.d
sudo tee /etc/systemd/system/fprintd.service.d/goodix-55a4.conf >/dev/null <<'EOF'
[Service]
Environment=LD_LIBRARY_PATH=/usr/local/lib/goodix-fprint
Environment=GOODIX55X4_CREDENTIALS_FILE=/var/lib/goodix-55a4/credentials.bin
EOF
sudo systemctl daemon-reload
sudo systemctl stop fprintd.service
```

`fprintd` is a D-Bus activated service. The next client starts it with the drop-in. Stopping it does not remove your password.

## Enroll and check

Use the normal `fprintd` client after the service has been restarted by the drop-in. The driver enrolls 40 images. `fprintd` can show one extra duplicate-check attempt before those images. A counter past 40 does not by itself mean enrollment failed.

```bash
fprintd-list "$USER"
fprintd-enroll
```

Confirm password login still works before relying on the new print.

## Remove this library

This does not touch the sensor and does not restore a firmware name.

```bash
sudo systemctl stop fprintd.service
sudo rm /etc/systemd/system/fprintd.service.d/goodix-55a4.conf
sudo rm -rf /usr/local/lib/goodix-fprint
sudo systemctl daemon-reload
```

Delete `/var/lib/goodix-55a4/credentials.bin` yourself if you want the key file gone. Prints already stored by `fprintd` stay until you delete them with the normal client. The distro `libfprint` package file is not modified by the install above, so removing the drop-in returns the service to that package.
