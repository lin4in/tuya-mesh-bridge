"""List the board's lights and their states; optionally switch one.
Usage: .venv/bin/python tools/lights.py <host>                      list lights
       .venv/bin/python tools/lights.py <host> "<name>" on|off [kelvin]   switch a light, then list again
Reads api_key from esphome/secrets.yaml."""
import asyncio, pathlib, re, sys

from aioesphomeapi import APIClient, LightInfo, LightState

KEY = re.search(r'^api_key:\s*"(.*)"', (pathlib.Path(__file__).parent.parent / "esphome/secrets.yaml").read_text(), re.M).group(1)


async def main(host, name=None, action=None, kelvin=None):
    c = APIClient(host, 6053, None, noise_psk=KEY)
    await c.connect(login=True)
    entities, _ = await c.list_entities_services()
    lights = {e.key: e for e in entities if isinstance(e, LightInfo)}
    states = {}

    def on_state(s):
        if isinstance(s, LightState) and s.key in lights:
            states[s.key] = s

    c.subscribe_states(on_state)
    await asyncio.sleep(2)
    if name:
        key = next(k for k, e in lights.items() if e.name == name)
        extra = {"color_temperature": 1000000 / float(kelvin)} if kelvin else {}
        c.light_command(key=key, state=(action == "on"), **extra)
        print(f"sent {action} {kelvin or ''} to {name}")
        await asyncio.sleep(4)
    for k, e in sorted(lights.items(), key=lambda kv: kv[1].object_id):
        s = states.get(k)
        if s is None:
            print(f"{e.name:10} no state")
        else:
            print(f"{e.name:10} on={s.state} brightness={s.brightness:.2f} ct={s.color_temperature:.0f}")
    await c.disconnect()


asyncio.run(main(*sys.argv[1:]))
