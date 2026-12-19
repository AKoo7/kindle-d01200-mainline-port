#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Send a file to U-Boot's loady command over YMODEM (serial console).

Assumes the Kindle is already sitting at the stock U-Boot ``bist >`` prompt
with a serial console attached. Requires pyserial.
"""
import argparse
import os
import struct
import sys
import time


def crc16_xmodem(data):
    crc = 0
    for value in data:
        crc ^= value << 8
        for _ in range(8):
            if crc & 0x8000:
                crc = ((crc << 1) ^ 0x1021) & 0xFFFF
            else:
                crc = (crc << 1) & 0xFFFF
    return crc


class Uploader:
    def __init__(self, port, baud):
        import serial

        self.ser = serial.Serial(port, baud, timeout=0.05)
        self.output = bytearray()

    def drain(self, seconds):
        end = time.time() + seconds
        while time.time() < end:
            chunk = self.ser.read(256)
            if chunk:
                self.output.extend(chunk)
                sys.stdout.buffer.write(chunk)
                sys.stdout.buffer.flush()

    def wait_for(self, wanted, timeout):
        end = time.time() + timeout
        seen = bytearray()
        while time.time() < end:
            one = self.ser.read(1)
            if not one:
                continue
            sys.stdout.buffer.write(one)
            sys.stdout.buffer.flush()
            seen.extend(one)
            if wanted in seen:
                return True
        return False

    def send_packet(self, seq, payload, block_size):
        if len(payload) <= 128:
            block_size = 128
        header = 0x01 if block_size == 128 else 0x02
        packet = (
            bytes([header, seq & 0xFF, 255 - (seq & 0xFF)])
            + payload.ljust(block_size, b"\x1a")
        )
        packet += struct.pack(">H", crc16_xmodem(packet[3:]))
        for _ in range(10):
            self.ser.write(packet)
            end = time.time() + 5.0
            while time.time() < end:
                reply = self.ser.read(1)
                if reply == b"\x06":
                    return
                if reply == b"\x15":
                    break
            print("\nretrying block %d" % seq, file=sys.stderr, flush=True)
        raise RuntimeError("no ACK for YMODEM block %d" % seq)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("port", help="serial port, e.g. /dev/ttyUSB0")
    parser.add_argument("file", help="file to upload")
    parser.add_argument("--baud", type=int, default=115200)
    parser.add_argument(
        "--addr",
        default="0x74000000",
        help="loady RAM destination (default: 0x74000000)",
    )
    parser.add_argument(
        "--block-size",
        type=int,
        choices=(128, 1024),
        default=1024,
        help="YMODEM data block size (default: 1024)",
    )
    args = parser.parse_args()

    data = open(args.file, "rb").read()
    size = len(data)
    if not size:
        raise SystemExit("input file is empty")

    up = Uploader(args.port, args.baud)
    time.sleep(0.2)
    up.ser.reset_input_buffer()

    command = "loady %s\r" % args.addr
    up.ser.write(command.encode("ascii"))
    if not up.wait_for(b"C", 10.0):
        raise SystemExit("timed out waiting for U-Boot YMODEM prompt (are you at 'bist >'?)")

    name = os.path.basename(args.file).encode("ascii", "replace")
    header = name + b"\x00" + str(size).encode("ascii") + b" "
    up.send_packet(0, header, 128)

    offset = 0
    seq = 1
    next_report = 0
    while offset < size:
        chunk = data[offset : offset + args.block_size]
        up.send_packet(seq, chunk, args.block_size)
        offset += len(chunk)
        seq = (seq + 1) & 0xFF
        if offset >= next_report or offset == size:
            pct = offset * 100 // size
            print(
                "\r%5.1f%%  %d / %d bytes" % (pct, offset, size),
                end="",
                flush=True,
            )
            next_report = offset + 128 * 1024
    print(flush=True)

    for _ in range(5):
        up.ser.write(b"\x04")
        end = time.time() + 2.0
        while time.time() < end:
            reply = up.ser.read(1)
            if reply == b"\x06":
                break
        else:
            continue
        break
    else:
        raise RuntimeError("no ACK for YMODEM EOT")

    # Some U-Boot builds request another file after EOT; end the batch.
    time.sleep(0.3)
    pending = up.ser.read(256)
    if pending:
        sys.stdout.buffer.write(pending)
        sys.stdout.buffer.flush()
    if b"C" in pending:
        up.send_packet(0, b"", 128)
    up.drain(0.5)
    print("\nUpload complete: %d bytes" % size)


if __name__ == "__main__":
    try:
        main()
    except KeyboardInterrupt:
        raise SystemExit("\ninterrupted")
