#!/usr/bin/env python3
"""Check that a Goodix 27c6:55a4 reader answers and accepts an existing key.

Reads the firmware version (0xA8), the preset-PSK status (0xE4, flags
0xbb020007, length 32, offset 0), and the OTP length (0xA6). Then runs a
TLS 1.2 handshake with the 32-byte key from the caller's file. This server
accepts only PSK-AES128-CBC-SHA256. The driver allows the TLS 1.2 cipher
list ALL, so a passing check is not an image capture. Does not send 0x90
or 0xAE. Does not print key bytes or key-status bytes. A matching status
before and after TLS is not a copy of the whole nonvolatile image.
"""
import argparse
import hmac
import os
import stat
import struct
import sys

VERSION_PACKET = bytes.fromhex("a00600a6a803000000ff").ljust(64, b"\x00")
OTP_PACKET = bytes.fromhex("a00600a6a60300000001").ljust(64, b"\x00")
TLS_SETUP_PACKET = bytes.fromhex("a00600a6d003000000d7").ljust(64, b"\x00")
STATUS_FLAGS = 0xBB020007
# The driver reads preset-PSK with flags, a 32-byte length, and offset 0.
STATUS_PAYLOAD = struct.pack("<III", STATUS_FLAGS, 32, 0)


def encode_read(command, payload):
    body = struct.pack("<BH", command, len(payload) + 1) + payload
    body += bytes([(0xAA - sum(body)) & 0xFF])
    header = struct.pack("<BH", 0xA0, len(body))
    return (header + bytes([sum(header) & 0xFF]) + body).ljust(64, b"\x00")


STATUS_PACKET = encode_read(0xE4, STATUS_PAYLOAD)


def decode_reply(packet):
    if len(packet) < 8 or packet[0] != 0xA0:
        raise ValueError("Invalid transport header")
    if sum(packet[:3]) & 0xFF != packet[3]:
        raise ValueError("Invalid transport checksum")
    size = int.from_bytes(packet[1:3], "little")
    body = packet[4:4 + size]
    if len(body) != size or len(body) < 4:
        raise ValueError("Truncated response")
    length = int.from_bytes(body[1:3], "little")
    if length < 1 or len(body) != length + 3:
        raise ValueError("Invalid protocol length")
    if sum(body) & 0xFF != 0xAA:
        raise ValueError("Invalid protocol checksum")
    return body[0], body[3:-1]


def load_credentials(path):
    if not os.path.isabs(path):
        raise ValueError("credentials path must be absolute")
    info = os.lstat(path)
    if stat.S_ISLNK(info.st_mode):
        raise ValueError("credentials path must not be a symlink")
    if not stat.S_ISREG(info.st_mode):
        raise ValueError("credentials path must be a regular file")
    if info.st_size != 64:
        raise ValueError("credentials file must be exactly 64 bytes")
    if info.st_mode & 0o077:
        raise ValueError("credentials file must not be readable by group or other")
    fd = os.open(path, os.O_RDONLY | os.O_CLOEXEC | os.O_NOFOLLOW)
    try:
        data = os.read(fd, 65)
    finally:
        os.close(fd)
    if len(data) != 64:
        raise ValueError("credentials file must be exactly 64 bytes")
    return data[:32], data[32:]


def context_with_key(ssl_module, key, server=True):
    ctx = ssl_module.Context(
        ssl_module.TLS_SERVER_METHOD if server else ssl_module.TLS_CLIENT_METHOD
    )
    ctx.set_min_proto_version(ssl_module.TLS1_2_VERSION)
    ctx.set_max_proto_version(ssl_module.TLS1_2_VERSION)
    ctx.set_cipher_list(b"PSK-AES128-CBC-SHA256:@SECLEVEL=0")
    if server:
        @ssl_module._ffi.callback(
            "unsigned int(SSL *, const char *, unsigned char *, unsigned int)"
        )
        def callback(ssl, identity, psk, capacity):
            if capacity < len(key):
                return 0
            ssl_module._ffi.memmove(psk, key, len(key))
            return len(key)

        ssl_module._lib.SSL_CTX_set_psk_server_callback(ctx._context, callback)
    else:
        @ssl_module._ffi.callback(
            "unsigned int(SSL *, const char *, char *, unsigned int, "
            "unsigned char *, unsigned int)"
        )
        def callback(ssl, hint, identity, identity_capacity, psk, key_capacity):
            name = b"Client_identity\x00"
            if identity_capacity < len(name) or key_capacity < len(key):
                return 0
            ssl_module._ffi.memmove(identity, name, len(name))
            ssl_module._ffi.memmove(psk, key, len(key))
            return len(key)

        ssl_module._lib.SSL_CTX_set_psk_client_callback(ctx._context, callback)
    ctx._goodix_psk_callback_reference = callback
    return ctx


def outgoing(ssl_module, conn):
    data = bytearray()
    while True:
        try:
            data.extend(conn.bio_read(65536))
        except ssl_module.WantReadError:
            return bytes(data)


def self_test():
    from OpenSSL import SSL

    key = os.urandom(32)
    server = SSL.Connection(context_with_key(SSL, key), None)
    client = SSL.Connection(context_with_key(SSL, key, server=False), None)
    server.set_accept_state()
    client.set_connect_state()
    done = [False, False]
    for _ in range(20):
        for index, conn in enumerate((client, server)):
            try:
                conn.do_handshake()
                done[index] = True
            except SSL.WantReadError:
                pass
            data = outgoing(SSL, conn)
            if data:
                (server, client)[index].bio_write(data)
        if all(done):
            print("In-memory TLS self-test passed. No USB device opened.")
            return 0
    raise RuntimeError("In-memory TLS self-test did not finish")


def dry_run():
    if encode_read(0xA8, bytes(2)) != VERSION_PACKET:
        raise RuntimeError("version request bytes changed")
    expected_status = bytes.fromhex("a01000b0e40d00070002bb2000000000000000d5").ljust(64, b"\x00")
    if STATUS_PACKET != expected_status:
        raise RuntimeError("key-status request bytes changed")
    if encode_read(0xA6, bytes(2)) != OTP_PACKET:
        raise RuntimeError("OTP request bytes changed")
    if encode_read(0xD0, bytes(2)) != TLS_SETUP_PACKET:
        raise RuntimeError("TLS setup request bytes changed")
    print("Dry run: commands 0xA8, 0xE4, 0xA6, and TLS 0xD0.")
    print("No USB device opened. No key file read.")
    return 0


class Reader:
    def __init__(self):
        import usb.core
        import usb.util

        self.core = usb.core
        self.util = usb.util
        self.dev = usb.core.find(idVendor=0x27C6, idProduct=0x55A4)
        self.interface = None
        if self.dev is None:
            raise RuntimeError("USB 27c6:55a4 is not connected")
        for candidate in self.dev.get_active_configuration():
            if candidate.bInterfaceClass not in (0x0A, 0xFF):
                continue
            bulk = [
                ep for ep in candidate
                if usb.util.endpoint_type(ep.bmAttributes) == 2
            ]
            incoming = [
                ep for ep in bulk
                if usb.util.endpoint_direction(ep.bEndpointAddress) == 0x80
            ]
            outgoing = [
                ep for ep in bulk
                if usb.util.endpoint_direction(ep.bEndpointAddress) == 0
            ]
            if incoming and outgoing:
                self.interface = candidate.bInterfaceNumber
                self.ep_in, self.ep_out = incoming[0], outgoing[0]
                break
        if self.interface is None:
            raise RuntimeError("USB bulk interface not found")
        if self.dev.is_kernel_driver_active(self.interface):
            raise RuntimeError("A kernel driver holds the reader. Refusing to detach it.")
        try:
            usb.util.claim_interface(self.dev, self.interface)
        except usb.core.USBError as error:
            raise RuntimeError(
                "The reader is busy. Stop fprintd and retry. "
                "This check does not detach a kernel driver."
            ) from error

    def drain(self):
        for _ in range(8):
            try:
                self.ep_in.read(0x10000, timeout=100)
            except self.core.USBTimeoutError:
                return
        raise RuntimeError("USB input remains busy")

    def write_packet(self, packet):
        padded = packet + bytes((-len(packet)) % 64)
        for offset in range(0, len(padded), 64):
            chunk = padded[offset:offset + 64]
            if self.ep_out.write(chunk, timeout=1500) != 64:
                raise RuntimeError("Short USB write")

    def read_command(self, command, packet):
        self.drain()
        self.write_packet(packet)
        for _ in range(4):
            raw = bytes(self.ep_in.read(0x10000, timeout=1500))
            reply, payload = decode_reply(raw)
            if reply == 0xB0:
                if len(payload) < 2 or payload[0] != command or not payload[1] & 1:
                    raise RuntimeError("Unexpected or negative ACK")
                continue
            if reply != command:
                raise RuntimeError("Unexpected reply command 0x%02x" % reply)
            return payload
        raise RuntimeError("Missing reply for command 0x%02x" % command)

    def receive_transport(self):
        raw = bytes(self.ep_in.read(0x10000, timeout=2000))
        if len(raw) < 4 or sum(raw[:3]) & 0xFF != raw[3]:
            raise ValueError("Invalid transport header")
        length = int.from_bytes(raw[1:3], "little")
        if length > 16384:
            raise ValueError("Unexpected TLS input size")
        while len(raw) < 4 + length:
            raw += bytes(self.ep_in.read(0x10000, timeout=2000))
        return raw[:4 + length]

    def close(self):
        if self.interface is not None:
            self.util.release_interface(self.dev, self.interface)
        self.util.dispose_resources(self.dev)


def version_name(payload):
    text = payload.split(b"\x00", 1)[0].decode("ascii")
    if not text or not all(32 <= ord(ch) < 127 for ch in text):
        raise ValueError("Firmware version is not a printable string")
    if not text.startswith("GF32") or "_RTSEC_APP_100" not in text:
        raise ValueError(
            "Firmware version %s is outside the GF32 _RTSEC_APP_100 names "
            "this driver accepts" % text
        )
    return text


def status_bytes(payload):
    if len(payload) < 9 or payload[0] != 0:
        raise ValueError("Key-status read was rejected")
    flags, length = struct.unpack("<II", payload[1:9])
    if flags != STATUS_FLAGS or length != 32 or len(payload) != 9 + length:
        raise ValueError("Key-status reply is not the 32-byte preset-PSK status")
    return payload


def tls_handshake(reader, ssl_module, key):
    conn = ssl_module.Connection(context_with_key(ssl_module, key), None)
    conn.set_accept_state()
    reader.drain()
    reader.write_packet(TLS_SETUP_PACKET)
    for _ in range(12):
        raw = reader.receive_transport()
        if raw[0] == 0xA0:
            command, payload = decode_reply(raw)
            if command != 0xB0 or len(payload) < 2 or payload[0] != 0xD0 or not payload[1] & 1:
                raise ValueError("Unexpected reply during TLS setup")
            continue
        if raw[0] != 0xB0:
            raise ValueError("Expected TLS transport")
        conn.bio_write(raw[4:])
        complete = False
        try:
            conn.do_handshake()
            complete = True
        except ssl_module.WantReadError:
            pass
        data = outgoing(ssl_module, conn)
        if data:
            if len(data) > 4096:
                raise ValueError("Unexpected TLS output length")
            header = struct.pack("<BH", 0xB0, len(data))
            reader.write_packet(header + bytes([sum(header) & 0xFF]) + data)
        if complete:
            return
    raise RuntimeError("TLS handshake did not finish")


def run(credentials_path):
    from OpenSSL import SSL

    key, expected_status = load_credentials(credentials_path)
    reader = Reader()
    try:
        version = version_name(reader.read_command(0xA8, VERSION_PACKET))
        before = status_bytes(reader.read_command(0xE4, STATUS_PACKET))
        if not hmac.compare_digest(before[9:], expected_status):
            raise ValueError("Device key status does not match the credentials file")
        otp = reader.read_command(0xA6, OTP_PACKET)
        if not otp:
            raise ValueError("OTP read was empty")
        tls_handshake(reader, SSL, key)
        after = status_bytes(reader.read_command(0xE4, STATUS_PACKET))
        if not hmac.compare_digest(before, after):
            raise ValueError("Key status changed during the preflight")
    finally:
        reader.close()
    print("firmware_version=%s" % version)
    print("key_status_matches=yes")
    print("otp_bytes=%d" % len(otp))
    print("tls_ok=yes")
    print("key_status_unchanged=yes")
    print("commands=0xA8,0xE4,0xA6,0xD0")
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--dry-run", action="store_true")
    parser.add_argument("--self-test", action="store_true")
    parser.add_argument("--credentials")
    args = parser.parse_args()
    if args.dry_run:
        return dry_run()
    if args.self_test:
        return self_test()
    if not args.credentials:
        parser.error("--credentials is required unless --dry-run or --self-test is used")
    if os.geteuid() != 0:
        raise RuntimeError("USB reads require root")
    return run(args.credentials)


if __name__ == "__main__":
    try:
        sys.exit(main())
    except Exception as error:
        print("ERROR: %s: %s" % (type(error).__name__, error), file=sys.stderr)
        sys.exit(1)
