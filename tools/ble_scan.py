"""Passive BLE Mesh scan from the Mac: which lamps advertise what, how often, how loud.
Run in your OWN Terminal (macOS asks Bluetooth permission for the app that starts it):
  .venv/bin/python tools/ble_scan.py [seconds]
Shows: unprovisioned beacons (service 0x1827, device UUID), proxy adverts (0x1828: Network ID or
Node Identity). macOS hides real MAC addresses: devices are shown by a per-Mac id; Tuya device UUIDs
usually start with the lamp's MAC, so the UUID is the way to tell lamps apart."""
import asyncio, sys, time
from bleak import BleakScanner

SECONDS = float(sys.argv[1]) if len(sys.argv) > 1 else 30
U1827, U1828 = "00001827-0000-1000-8000-00805f9b34fb", "00001828-0000-1000-8000-00805f9b34fb"
seen = {}


def cb(dev, adv):
    now = time.time()
    for uuid, data in adv.service_data.items():
        if uuid == U1827:
            kind, key = "UNPROVISIONED", data[:16].hex()
            extra = f"uuid={data[:16].hex()} oob={data[16:18].hex()}"
        elif uuid == U1828:
            t = data[0] if data else 255
            kind = {0: "PROXY network-id", 1: "PROXY node-identity"}.get(t, f"PROXY type{t}")
            key = f"{dev.address}"
            extra = f"data={data[1:].hex()}"
        else:
            continue
        e = seen.setdefault((kind, key), {"n": 0, "first": now, "rssi": [], "extra": extra, "dev": dev.address, "name": dev.name})
        e["n"] += 1
        e["rssi"].append(adv.rssi)
        e["last"] = now


async def main():
    async with BleakScanner(cb):
        await asyncio.sleep(SECONDS)
    if not seen:
        print("no mesh adverts heard")
    for (kind, key), e in sorted(seen.items()):
        avg = sum(e["rssi"]) / len(e["rssi"])
        print(f"{kind:20s} n={e['n']:4d} rssi~{avg:5.0f} last={SECONDS - (e['last'] - e['first']):.0f}s-ago-ish  id={e['dev']}  {e['extra']}")


asyncio.run(main())
