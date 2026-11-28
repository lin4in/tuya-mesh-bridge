"""Test the pairing LED without a light: opens a provisioning window for a fake MAC, waits, cancels.
Expected: slow blue pulse, off after Cancel, then a red flash (bad MAC) and off.
Usage: .venv/bin/python tools/led_test.py [host-or-ip] [seconds]   (key from esphome/secrets.yaml)"""
import asyncio, pathlib, re, sys

from aioesphomeapi import APIClient

KEY = re.search(
    r'^api_key:\s*"(.*)"', (pathlib.Path(__file__).parent.parent / "esphome/secrets.yaml").read_text(), re.M
).group(1)
HOST = sys.argv[1] if len(sys.argv) > 1 else "tuya-mesh-bridge.local"
SECONDS = float(sys.argv[2]) if len(sys.argv) > 2 else 10


async def main():
    c = APIClient(HOST, 6053, None, noise_psk=KEY)
    await c.connect(login=True)
    ents, _ = await c.list_entities_services()
    by = {e.name: e for e in ents}
    c.text_command(by["Provision MAC"].key, "AA:BB:CC:DD:EE:FF")
    c.button_command(by["Start provisioning"].key)
    print(f"Start provisioning sent: LED should pulse blue slowly for {SECONDS:.0f} s")
    await asyncio.sleep(SECONDS)
    c.button_command(by["Cancel provisioning"].key)
    print("Cancel sent: LED should be off")
    await asyncio.sleep(4)
    c.text_command(by["Provision MAC"].key, "bad")
    c.button_command(by["Start provisioning"].key)
    print("Bad MAC sent: LED should flash RED (bright) for 4 s, then go off")
    await asyncio.sleep(6)
    await c.disconnect()


asyncio.run(main())
