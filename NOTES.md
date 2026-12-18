# Notes

What this tree was tried on, what it does, and what it leaves out. The laptop and the USB name are also in [README.md](README.md). Install steps are in [README.md](README.md#install) and [SETUP.md](SETUP.md).

## Scope

The driver uses an existing Windows-provisioned key from a file on the host. It does not write a key, firmware, or fingerprint template to the sensor. Password login is left in place. The script does not edit PAM.

A scan that returns a detection measurement does not upload a configuration. If the first detection command times out after the sensor says it has no configuration, the driver reads the OTP, uploads that calibration once for the open, and retries detection. A second timeout in the same open is not followed by another upload.

One laptop was tested. That is not a compatibility list. A few rejected touches are not a false-accept rate.

## What was observed

On this ThinkPad the existing key authenticated TLS without replacing firmware. A 40-image enrollment, a later match, a rejected touch from a different finger, login through the system `fprintd`, and a second finger enrolled from GNOME Settings were observed.

`fprintd` can show one extra duplicate-check attempt before those 40 images. A counter past 40 does not by itself mean enrollment failed.

The power button is one indicator. Each new open clears the on flag. At the first finger wait, the driver tries to send lamp-on (`0xAE` payload `00 01 32`). If the channel is busy, the driver waits 50 ms and retries lamp-on without starting finger-down. If the channel stays busy for the full command timeout, that finger wait stops instead of retrying indefinitely. A failed USB OUT does not count as lamp-on. The driver sets the flag only after USB OUT succeeds, so a lost acknowledgement does not cause a second lamp-on command in the same open.

At close the driver attempts lamp-off (`01 00 32`) once, only if lamp-on succeeded at USB OUT during that open. Neither sleep nor deactivation sends a lamp command or clears the flag. If the previous open could not submit lamp-off, the indicator may still be on, and this open's single lamp-on command can toggle it. The driver does not send a second lamp-on command in the same open to correct this.

On this machine the tested sessions received that acknowledgement: the button blinked green, stayed green while the session waited, and was white after the session closed. A lost acknowledgement was not part of those sessions. A log line `Invalid protocol command: 0xae` after lamp-on is the lamp command's own follow-up message. The scan still completed. This tree does not wait for that message and does not send another lamp payload to silence it.

A version read on this reader returned `GF3268_RTSEC_APP_10062` while detection was completing, and `GF3208_RTSEC_APP_10062` after a boot that left the sensor without that calibration. Both names are stored in the same 10062 firmware image. Do not flash the reader to change the reported name. Readable version, key status, and OTP are not the whole nonvolatile image. The one upload described above is what restored detection after that boot. It does not run again while detection keeps completing.

The driver's id table also contains `27c6:55b4`. That id was not part of this test. `setup.sh` refuses any other Goodix id. Before it installs build packages or compiles, `scripts/preflight.py` reads the firmware version, the existing key status with the driver's 12-byte preset-PSK request, and the OTP length, then starts TLS with the caller's own key file. That TLS server accepts only `PSK-AES128-CBC-SHA256`. The driver allows the TLS 1.2 cipher list `ALL`. A match on those reads is a fit check for this driver, not an image capture, and not a copy of the whole firmware image. The script does not send a key write, a firmware write, or a template.

## Sources

These trees were consulted. Pins are the commits used while working on this reader.

- [jith/goodix-55a4-fingerprint](https://github.com/jith/goodix-55a4-fingerprint) at `e8ee5bca4465f3d93eeb57c3ba91a02bf0ed6bfb`
- [Hydrogell/goodix-27c6-55a4-fingerprint-linux](https://github.com/Hydrogell/goodix-27c6-55a4-fingerprint-linux) at `fe27b4812d60b4709d3dfb2b72f1e1f2704ede18`
- [TheWeirdDev/libfprint](https://github.com/TheWeirdDev/libfprint) at `d1ca62a801aa565e67d1a2a47aaa7a33232b7990`
- [goodix-fp-dump](https://github.com/goodix-fp-linux-dev/goodix-fp-dump) at `cc43bb3b3154a0bccc0412ae024013c7e1923139`
- [goodix-firmware](https://github.com/goodix-fp-linux-dev/goodix-firmware) at `7b9a828d1d14dee587d9c900505233188c23a92d`
- [Sbenazar/goodix-5f10-psk](https://github.com/Sbenazar/goodix-5f10-psk) at `cb2701e2cd505676a16cbeb803a3b52c10f79d0a`
- [libfprint](https://gitlab.freedesktop.org/libfprint/libfprint), version string 1.94.6 in this tree

jith's included source archive identifies upstream libfprint commit `c1937b9`. That commit differs from the Hydrogell pin above.

Upstream libfprint files in this tree, including its readme (`README`), news, and CI definitions, stay attributed to that project. That `README` is historical. Its line calling `27c6:55a4` unsupported is the upstream status. The test record for this package is [README.md](README.md). GitLab CI here is not the test that was run on this laptop. GitHub Actions in `.github/workflows/build.yml` compiles `goodixtls55x4` on Ubuntu 24.04 and checks the OpenCV 4.6 sonames. It does not compare that binary with the laptop library pin. A rebuild gets a different GNU build-id.

`tests/` still contains upstream `.pcapng` and `.ioctl` captures for other libfprint readers. `libfprint/sigfm/tests-embedded.hpp` still contains that project's AES3500 test frame. Those files are not a fingerprint image from this laptop, and they were not produced by this reader.

## Left out

This repository does not contain a key, a Windows backup, a fingerprint image from the test laptop, or a firmware image to flash. The JPEG and PNG sample pictures that upstream libfprint ships under `examples/prints/` and `tests/**/capture.png` are not included. NIST images that would have been under `examples/prints/` are described in that directory and are not shipped here. The upstream test captures and the embedded AES3500 frame named above stay, because they belong to other readers' tests.

The release library, when one is published, is an x86-64 build. On the tested host it links OpenCV 4.6: `libopencv_core.so.406`, `libopencv_imgproc.so.406`, and `libopencv_features2d.so.406`. Another machine needs those sonames, or it should build from source.
