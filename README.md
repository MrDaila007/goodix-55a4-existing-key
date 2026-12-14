# goodix-55a4-existing-key

Linux libfprint driver for a Goodix fingerprint reader that already has a Windows-provisioned key. The driver uses that key on the host. It does not write a key, firmware, or fingerprint template to the sensor.

This tree is a modified libfprint 1.94.6. The Goodix TLS driver in it is the one that enrolled a finger, matched it, and logged in on the laptop below. It is not an unmodified copy of any single upstream commit.

## Notes

- [Notes](NOTES.md) — what was observed, the lamp, the limits, and the sources that were consulted.
- [Setup](SETUP.md) — the same install steps written out, including the package list a source build installs.
- [License](LICENSE) — GNU LGPL version 2.1. `COPYING` is the same text.

## Install

[`setup.sh`](setup.sh) refuses a reader that is not USB `27c6:55a4`. `27c6:55b4` was not part of this test.

`./setup.sh --check` only reads that USB id from sysfs. It does not send a command. The full preflight needs root and your own credentials file. It stops `fprintd`, then runs [`scripts/preflight.py`](scripts/preflight.py): firmware version (`0xA8`), existing key status (`0xE4`), OTP length (`0xA6`), and a TLS handshake with the 32-byte key in your file. It prints the version string and whether the status matched. It does not print the key or the status bytes. It does not write a key, firmware, configuration, or template. If the version is not a `GF32` name containing `_RTSEC_APP_100`, the status does not match your file, or TLS does not finish, the script stops before it installs build packages or compiles. Those reads are not a copy of the whole firmware image.

```bash
./setup.sh --check
sudo ./setup.sh --check --credentials /absolute/path/credentials.bin
sudo ./setup.sh --install --credentials /absolute/path/credentials.bin
```

The command with `--credentials` can install `python3`, `python3-usb`, and `python3-openssl` when they are missing. It then stops `fprintd` and opens the reader. `./setup.sh --check` without a credentials file does neither. The script copies the credentials file once and uses that copy for the preflight and the install. A release checksum file cannot replace the published library pin. Before the drop-in is written, the script checks that OpenCV 4.6 (`libopencv_core.so.406`, `libopencv_imgproc.so.406`, `libopencv_features2d.so.406`) can be loaded.

`--install` runs that preflight first, then asks which source to install:

1. The latest GitHub release, a prebuilt x86-64 `libfprint-2.so.2.0.0`.
2. A build of these sources. That path installs the Ubuntu build packages, then compiles. The package list is in [SETUP.md](SETUP.md#build).

The same two choices without the prompt:

```bash
sudo ./setup.sh --install --release --credentials /absolute/path/credentials.bin
sudo ./setup.sh --install --build --credentials /absolute/path/credentials.bin
```

The credentials file is yours: exactly 64 bytes, mode `0600`, not a symlink. This repository does not include a key. The script does not replace the distro `libfprint` file and does not edit PAM. Password login stays available.

Until a release asset is published, choose 2 or pass `--build`. `--check` without a credentials file can be run without root.

GitHub Actions compiles this tree on Ubuntu 24.04 with those Meson flags and checks the three OpenCV 4.6 sonames. That rebuild is not the tested library: its SHA-256 differs because the build id differs. The pin in `setup.sh` stays the library that was tried on the laptop below.

## Tested laptop

The test was one machine, not a compatibility list.

| | |
| --- | --- |
| Vendor | Lenovo (`LENOVO` in DMI) |
| Marketing name | ThinkPad E14 Gen 1 |
| DMI `product_version` | `ThinkPad E14` |
| DMI `product_name` | `20RA0037RT` |
| Machine type | `20RA` |
| DMI `product_sku` | `LENOVO_MT_20RA_BU_SMB_FM_ThinkPad E14` |
| OS | Ubuntu 24.04.5 LTS, x86_64 |

## Tested reader

The reader is the power button at the upper right of the keyboard.

`lsusb` reports:

```text
ID 27c6:55a4 Shenzhen Goodix Technology Co.,Ltd. Goodix FingerPrint Device
```

| | |
| --- | --- |
| USB idVendor | `27c6` Shenzhen Goodix Technology Co.,Ltd. |
| USB idProduct | `55a4` Goodix FingerPrint Device |
| USB iManufacturer | `Generic` |
| USB iProduct | `Goodix FingerPrint Device` |
| bcdDevice | 1.00 |
| Interface class | 255, vendor specific |
| libfprint driver id | `goodixtls55x4` |
| libfprint device name | `Goodix TLS Fingerprint Sensor 55X4` |
| Scan type | press |

The driver's id table also contains `27c6:55b4`. That id was not part of this test.

The version string, the lamp, the enrollment result, and the source list are in [Notes](NOTES.md). Do not flash the reader to change the reported firmware name.
