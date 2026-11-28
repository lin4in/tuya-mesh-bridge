"""Run a slot command on the board (same as the "Slot command" field + "Run slot command" button) and print the result.
Usage: .venv/bin/python tools/slot.py <host> "<command>"
  "5=0x0028"            put mesh address 0x0028 into slot 5 (moves it from its old slot)
  "2=0x0025 DC:23:4F:70:12:34"   same, with the lamp MAC (for lamps the board has no node entry for)
  "free 5" / "reset 5"  free the slot (lamp stays paired) / reset the lamp over the mesh and free the slot
  several commands separated by ";"
Reads api_key from esphome/secrets.yaml."""
import asyncio, pathlib, re, sys

from aioesphomeapi import APIClient, TextSensorInfo, TextSensorState

KEY = re.search(r'^api_key:\s*"(.*)"', (pathlib.Path(__file__).parent.parent / "esphome/secrets.yaml").read_text(), re.M).group(1)


async def main(host, command):
    c = APIClient(host, 6053, None, noise_psk=KEY)
    await c.connect(login=True)
    entities, services = await c.list_entities_services()
    names = {e.key: e.name for e in entities if isinstance(e, TextSensorInfo)}
    states = {}
    c.subscribe_states(lambda s: states.__setitem__(names[s.key], s.state) if isinstance(s, TextSensorState) and s.key in names else None)
    await asyncio.sleep(1)
    svc = next(s for s in services if s.name == "slot_command")
    await c.execute_service(svc, {"command": command})
    await asyncio.sleep(2)
    print("Mesh status:", states.get("Mesh status"))
    print("Slots:", states.get("Slots"))
    await c.disconnect()


asyncio.run(main(sys.argv[1], sys.argv[2]))
