"""Send an EchoSync application .bin over the Hardware FF05/FF06 BLE OTA protocol."""
import argparse
import asyncio
import hashlib
from pathlib import Path
import struct
import zlib

from bleak import BleakClient, BleakScanner


def uuid(short):
    return f"0000{short:04x}-0000-1000-8000-00805f9b34fb"


SERVICE, CTRL, DATA = map(uuid, (0x00FF, 0xFF05, 0xFF06))


async def connect_device(address):
    device = await BleakScanner.find_device_by_filter(
        lambda dev, adv: dev.address.lower() == address.lower(), timeout=25
    )
    if not device:
        raise RuntimeError("EchoSync address not found in current BLE scan")
    return BleakClient(device, services=[SERVICE], winrt={"use_cached_services": False}, timeout=25)


async def transfer(address, image, raw=False, probe_only=False, abort_after_start=False,
                   bad_hash=False, arm_port=None):
    wire = image if raw else zlib.compress(image, 6)
    digest = hashlib.sha256(image).digest()
    if bad_hash:
        digest = bytes([digest[0] ^ 1]) + digest[1:]
    events = asyncio.Queue()

    async def event(kind, timeout=20):
        async with asyncio.timeout(timeout):
            while True:
                msg = await events.get()
                if len(msg) >= 2 and msg[0] == kind:
                    return msg

    async with await connect_device(address) as client:
        await client.start_notify(CTRL, lambda _, data: events.put_nowait(bytes(data)))
        await client.write_gatt_char(CTRL, b"\x05", response=True)
        info = await event(0x84)
        mtu = struct.unpack_from("<H", info, 2)[0]
        data = client.services.get_characteristic(DATA)
        chunk = min(508, mtu - 7, data.max_write_without_response_size - 4)
        if chunk <= 0:
            raise RuntimeError("Invalid negotiated OTA packet size")
        print(f"MTU {mtu}; data chunks up to {chunk} bytes", flush=True)
        if not probe_only:
            if arm_port:
                import serial
                link = serial.Serial(port=None, baudrate=115200, timeout=1, write_timeout=2)
                link.dtr = link.rts = False
                link.port = arm_port
                with link:
                    link.write(b"ECHO-OTA-ARM\n")
                    link.flush()
                    await asyncio.sleep(0.65)
            else:
                await asyncio.to_thread(input, "With USB plugged in, hold BOOT for 0.5 s and release, then press Enter: ")
        request = struct.pack("<BBHII32s", 1, 6 if raw else 7, 8192, len(image), len(wire), digest)
        await client.write_gatt_char(CTRL, request, response=True)
        ready = await event(0x81, 35)
        if probe_only:
            if ready[1] != 6:
                if ready[1] == 0:
                    await client.write_gatt_char(CTRL, b"\x04", response=True)
                raise RuntimeError(f"Expected NOT_ARMED, got {ready[1]:#x}")
            print("Not armed: update was rejected", flush=True)
            return
        if ready[1] != 0:
            raise RuntimeError(f"START rejected: {ready[1]:#x} (0x06 means not locally armed)")
        window = struct.unpack_from("<H", ready, 4)[0]
        print(f"READY: window {window}, wire {len(wire)}, image {len(image)}", flush=True)
        if abort_after_start:
            await client.write_gatt_char(CTRL, b"\x04", response=True)
            if (await event(0x82))[1] != 0xfe:
                raise RuntimeError("Expected ABORTED")
            print("ABORT accepted; boot target not changed", flush=True)
            return
        if not window:
            raise RuntimeError("Invalid OTA window")
        sent = 0
        progress = 0
        retries = 0
        while sent < len(wire):
            end = min(sent + window, len(wire))
            for pos in range(sent, end, chunk):
                await client.write_gatt_char(DATA, struct.pack("<I", pos) + wire[pos:min(end, pos + chunk)],
                                             response=False)
                await asyncio.sleep(0.002)
            try:
                ack = await event(0x82, 5)
            except TimeoutError:
                await client.write_gatt_char(CTRL, b"\x03", response=True)
                ack = await event(0x82)
            offset = struct.unpack_from("<I", ack, 2)[0]
            if ack[1] not in (0, 1) or not sent <= offset <= end:
                raise RuntimeError(f"Transfer failed: status {ack[1]:#x}, position {offset}")
            retries = retries + 1 if offset == sent else 0
            if retries >= 4:
                raise RuntimeError("Transfer stalled after four recovery attempts")
            sent = offset
            if sent >= progress or sent == len(wire):
                print(f"ACK: {sent}/{len(wire)} bytes", flush=True)
                progress = sent + 65536
        await client.write_gatt_char(CTRL, b"\x02", response=True)
        done = await event(0x83, 35)
        if bad_hash:
            if done[1] != 0x10:
                raise RuntimeError(f"Expected SHA mismatch, got {done[1]:#x}")
            print("Wrong SHA-256 rejected; boot target not changed", flush=True)
        elif done[1] != 0:
            raise RuntimeError(f"FINISH rejected: {done[1]:#x}")
        else:
            print("Image verified, device will reboot. Confirm its new build/partition after reconnecting.",
                  flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("address", help="BLE device address (Windows/Linux) or UUID (macOS)")
    parser.add_argument("image", type=Path, help="EchoSync app .bin, not a merged flash image")
    parser.add_argument("--arm-port", help="Arm via the connected device USB serial port instead of BOOT")
    parser.add_argument("--raw", action="store_true", help="Send firmware without zlib compression")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--probe-only", action="store_true")
    mode.add_argument("--abort-after-start", action="store_true")
    mode.add_argument("--bad-hash", action="store_true")
    args = parser.parse_args()
    image = args.image.read_bytes()
    # The app descriptor follows the 24-byte image header and 8-byte segment header.
    if not (288 <= len(image) <= 0x300000 and image[0] == 0xE9 and
            image[32:36] == b"\x32\x54\xcd\xab"):
        parser.error("not an ESP application image fitting the OTA slot")
    if image[80:112].split(b"\0", 1)[0] != b"EchoSync":
        parser.error("application image is not built for EchoSync")
    if args.bad_hash:
        image = image[:4096]  # Exercise checksum rejection promptly; never boot this partial image.
    asyncio.run(transfer(args.address, image, args.raw, args.probe_only,
                         args.abort_after_start, args.bad_hash, args.arm_port))


if __name__ == "__main__":
    main()
