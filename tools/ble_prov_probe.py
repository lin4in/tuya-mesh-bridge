"""Probe PB-GATT of one lamp from the Mac: connect, send Provisioning Invite, print what comes back.
Does NOT provision anything (stops after Capabilities). Run in your own Terminal (Bluetooth permission):
  .venv/bin/python tools/ble_prov_probe.py [uuid-prefix-hex, default dc234f70] [scan-seconds]
The lamp must be in pairing mode (reset it: 5 fast power cycles) and idle: stop the ESP provisioning first."""
import asyncio, sys, time
from bleak import BleakScanner, BleakClient

PREFIX = (sys.argv[1] if len(sys.argv) > 1 else "dc234f70").lower()
SCAN = float(sys.argv[2]) if len(sys.argv) > 2 else 20
U1827 = "00001827-0000-1000-8000-00805f9b34fb"
DATA_IN = "00002adb-0000-1000-8000-00805f9b34fb"
DATA_OUT = "00002adc-0000-1000-8000-00805f9b34fb"
found = {}


def on_adv(dev, adv):
    d = adv.service_data.get(U1827)
    if d and d[:16].hex().startswith(PREFIX):
        found[d[:16].hex()] = dev


async def main():
    print(f"scanning {SCAN:.0f} s for unprovisioned lamps with uuid prefix {PREFIX} ...")
    async with BleakScanner(on_adv):
        await asyncio.sleep(SCAN)
    if not found:
        print("no unprovisioned lamp heard (reset the lamp and try again)")
        return
    for uuid, dev in found.items():
        print(f"\nlamp uuid={uuid} id={dev.address}")
        t0 = time.time()
        async with BleakClient(dev, timeout=20) as c:
            print(f"connected in {time.time() - t0:.1f} s, mtu={getattr(c, 'mtu_size', '?')}")
            for s in c.services:
                print("  service", s.uuid, [ch.uuid[4:8] for ch in s.characteristics])

            def on_notify(_, data):
                print(f"  +{time.time() - t0:5.1f}s notify len={len(data)}: {bytes(data).hex()}")

            await c.start_notify(DATA_OUT, on_notify)
            print(f"  +{time.time() - t0:5.1f}s sending Provisioning Invite (attention 0)")
            await c.write_gatt_char(DATA_IN, bytes([0x03, 0x00, 0x00]), response=False)
            await asyncio.sleep(8)
            print("done (expected: Capabilities 03 01 ...)")


asyncio.run(main())
