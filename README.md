# goodix-55a4-existing-key

Linux libfprint driver for the Goodix USB fingerprint reader `27c6:55a4` that already has a Windows-provisioned key.

This commit contains only this readme and the license. The driver sources are not in the repository yet.

The driver uses that existing key on the host. It does not write a key, firmware, or fingerprint template to the sensor. Password login stays available.

## License

The driver is derived from [libfprint](https://gitlab.freedesktop.org/libfprint/libfprint). libfprint and the driver sources that will be added here are licensed under the GNU Lesser General Public License, version 2.1 or later. `LICENSE` is the version 2.1 text.

## Sources

These trees were consulted. Pins are the commits used during the work on this reader.

- [jith/goodix-55a4-fingerprint](https://github.com/jith/goodix-55a4-fingerprint) at `e8ee5bca4465f3d93eeb57c3ba91a02bf0ed6bfb`
- [Hydrogell/goodix-27c6-55a4-fingerprint-linux](https://github.com/Hydrogell/goodix-27c6-55a4-fingerprint-linux) at `fe27b4812d60b4709d3dfb2b72f1e1f2704ede18`
- [TheWeirdDev/libfprint](https://github.com/TheWeirdDev/libfprint) at `d1ca62a801aa565e67d1a2a47aaa7a33232b7990`
- [goodix-fp-dump](https://github.com/goodix-fp-linux-dev/goodix-fp-dump) at `cc43bb3b3154a0bccc0412ae024013c7e1923139`
- [goodix-firmware](https://github.com/goodix-fp-linux-dev/goodix-firmware) at `7b9a828d1d14dee587d9c900505233188c23a92d`
- [Sbenazar/goodix-5f10-psk](https://github.com/Sbenazar/goodix-5f10-psk) at `cb2701e2cd505676a16cbeb803a3b52c10f79d0a`

jith's included source archive identifies upstream libfprint commit `c1937b9`. That commit differs from the Hydrogell pin above.
