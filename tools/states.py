"""Print the board's text entities and sensors (Provision MAC, Mesh status, Last unprovisioned device, ...).
Usage: .venv/bin/python tools/states.py <host>     (reads api_key from esphome/secrets.yaml)"""
import asyncio, pathlib, re, sys

from aioesphomeapi import APIClient, TextInfo, TextSensorInfo, TextSensorState, TextState

KEY = re.search(r'^api_key:\s*"(.*)"', (pathlib.Path(__file__).parent.parent / "esphome/secrets.yaml").read_text(), re.M).group(1)


async def main(host):
    c = APIClient(host, 6053, None, noise_psk=KEY)
    await c.connect(login=True)
    entities, _ = await c.list_entities_services()
    names = {e.key: e.name for e in entities if isinstance(e, (TextInfo, TextSensorInfo))}
    states = {}
    c.subscribe_states(lambda s: states.__setitem__(s.key, s.state) if isinstance(s, (TextState, TextSensorState)) else None)
    await asyncio.sleep(2)
    for k, n in sorted(names.items(), key=lambda kv: kv[1]):
        print(f"{n}: {states.get(k, '(no state)')}")
    await c.disconnect()


asyncio.run(main(sys.argv[1]))
