# AGENTS.md

Instructions for AI coding agents working in this repository. Human documentation: [README.md](README.md) (Russian),
protocol: [docs/protocol.md](docs/protocol.md), Home Assistant: [docs/home-assistant.md](docs/home-assistant.md),
code layout: [esphome/README.md](esphome/README.md).

## Project

ESPHome external component `tuya_mesh` for an ESP32-S3 (DevKitC-1 N16R8). The board is a Bluetooth SIG Mesh
provisioner: it pairs Tuya mesh lamps (CID `0x07D0`) itself, configures them, and exposes up to 12 lamps ("slots") over
the ESPHome native API to Sprut.Hub or Home Assistant. No Tuya cloud, no MQTT.

- `esphome/tuya-mesh.yaml`: board config (entities, API action `slot_command`, status LED).
- `esphome/components/tuya_mesh/tuya_mesh_core.c|h`: mesh core in **C** (provisioner, configuration, command chains,
  vendor model, proxy, node reset/restore). Runs on the Bluetooth task.
- `esphome/components/tuya_mesh/tuya_mesh.cpp|h`: ESPHome hub and light output (slots, MAC store, slot commands,
  kelvin mapping, LED). Runs on the ESPHome main loop.
- `esphome/components/tuya_mesh/__init__.py`, `light/__init__.py`: config schema and sdkconfig options.
- Optional web interface (`esphome/web.yaml`, `tuya_mesh: web:`, macro `USE_TUYA_MESH_WEB`): `web_logic.*` (plain
  C++17, host-tested), `web_hub.cpp` (hub side, main loop), `web.*` (HTTP handlers, httpd task), `web/index.html`.
- `tools/*.py`: scripts that talk to the board over the API (`aioesphomeapi`), key from `esphome/secrets.yaml`;
  `tools/web_mock.py` serves the web page without a board.

## Commands

Run from the repository root; the board's host is `tuya-mesh-bridge.local` unless the user gives an IP.

```bash
python3 -m venv .venv && .venv/bin/pip install -r requirements.txt     # once
cd esphome && ../.venv/bin/esphome compile tuya-mesh.yaml               # build (~1–3 min after the first)
cd esphome && ../.venv/bin/esphome upload tuya-mesh.yaml --device <host> # OTA flash of the LAST build
.venv/bin/python tools/logcap.py <host> <seconds> <file.log>            # capture logs (reconnects)
.venv/bin/python tools/states.py <host>                                 # Mesh status, Slots, Provision MAC
.venv/bin/python tools/lights.py <host> ["Light 2" on|off [kelvin]]     # light states / switch a lamp
.venv/bin/python tools/slot.py <host> "<slot command>"                  # e.g. "5=0x0028", "free 5", "swap 2 5"
tests/run.sh                                                            # host tests of the web logic + mock contract
python3 tools/web_mock.py [port]                                        # the web page on made-up lamps (:8099)
```

- **Always `compile` before `upload`**: `upload` flashes whatever was built last.
- Prefer `upload` plus `tools/logcap.py` in the background over `esphome run` / `esphome logs`, which block.
- Logs printed before the API client connects (boot, the 8 s initial query) are lost; check results through state
  (`tools/states.py`) or trigger the action again while capturing.
- Host tests cover only the web page's board-independent logic (`tests/run.sh`). Everything else: verification =
  clean compile + behaviour on the board + the human's eyes on the lamps.
- The web page runs on the mock in the browser pane (`tools/web_mock.py`); check it there before flashing.

## Hard rules

- **Never print, log, commit or send `esphome/secrets.yaml` values** (Wi-Fi, `api_key`, `ota_password`) or anything
  under `tuya/` (cloud credentials, device keys; git-ignored). Do not put the user's IPs or lamp MACs in published files;
  use placeholders such as `DC:23:4F:70:12:34`.
- **Never change the layout of `SlotTable`** (preference `tuya_mesh_table`): it holds the AppKey the lamps use, and a
  size or magic change wipes it, leaving every paired lamp unreachable. Store new per-slot data in a separate
  preference (as `SlotMacs` / `tuya_mesh_macs` does).
- **Never delete a node that has a slot** from the provisioner's node table. The stack refuses to send to an address
  without a node entry (`Failed to find Dst`, `access.c` `ready_to_send`), so the lamp stops responding. Use
  `tmesh_core_restore_node()` if an entry was lost.
- **Keep the core in C** (esp_ble_mesh macros do not compile as C++) and use `TLOGI/TLOGW/TLOGE` there: ESPHome builds
  ESP-IDF at log level ERROR, so `ESP_LOGI` is compiled out. Core callbacks run on the Bluetooth task: anything touching
  ESPHome entities must go through the hub's `defer()`.
- **Flashing reboots the board.** A reboot makes all lamps briefly unavailable in the smart-home hub, which can fire the
  user's automations. Say so before flashing unless the user already accepted it for this session.

## Protocol invariants (see docs/protocol.md before changing these)

- Tuya type-B lamps drop the pairing ~30 s after provisioning unless configured in time, in this order: AppKey Add →
  Composition Data Get → Model App Bind (vendor model first, every model above `0x0003`) → **Model Publication Set**
  (vendor `07D0:0004` and Generic OnOff → `0x0001`) → **Network Transmit Set** → Composition Data Get. Publication and
  Network Transmit are required. Keep the config retry timeout short (1.2 s): the first send is often lost.
- During the provisioning queue make no GATT proxy connection attempts: while one is in progress the stack hears no
  ADV replies.
- One acknowledged message per destination at a time (`Busy sending message`, -16). Lamp commands are per-lamp chains
  (`seq_t`): OnOff, Lightness, CTL Temperature Set, CTL Set only as fallback (lamps apply it but never ack). Retries
  reuse the **same TID**. Do not go back to a single global chain: group commands would cut each other off.
- Colour temperature: the light's warm..cold kelvin scale maps linearly onto CTL 800..20000 (the lamps' range; they do
  not answer CTL Temperature Range Get). 20000 is the coldest white.
- Provisioning skips MACs already in a slot; only leftover nodes from failed attempts may be deleted.

## Working with real hardware

- **Lamp resets and power cycles are physical actions only the human can do.** Prepare everything first (firmware
  flashed, log capture running), then ask once, precisely: which lamps (MACs), what to do, and to reply when done.
- Ask the human to confirm visible results (on/off, colour) instead of inferring them from logs: some lamps execute
  commands but their replies do not reach the board.
- Do not hammer the board with API connections; one capture plus short tool calls is enough. If the API closes
  connections immediately or OTA fails with "Device closed connection without responding", the board needs a power
  cycle by the human.
- Reading state is fine without asking; switching lamps changes the user's lights: do it only as part of a test the
  user agreed to, and say which lamps will change.

## Code and docs conventions

- Comments explain why (with the observed evidence, e.g. "2026-11-27: with 3 s the window ran out"), not what.
- User documentation is Russian (README, docs/); code, comments and this file are English.
- When behaviour changes, update `docs/protocol.md` (protocol facts), `README.md` (user steps, slot commands) and,
  if entities change, `docs/home-assistant.md`. Also raise `esphome: project: version:` in `tuya-mesh.yaml` (shown on
  the web page and in the API device info): patch for fixes, minor for new features.
- The web interface is optional: code only it needs goes under `#ifdef USE_TUYA_MESH_WEB`, and the build without it
  must behave as before.
- Keep `README.md` free of personal data (see Hard rules); `TODO.md` is private and git-ignored.

## Before you finish

1. `esphome compile` passes without new warnings in `tuya_mesh*` (the `send_rel` / `msg_role` deprecation warnings are
   known), both with the web interface and without it (comment out the `packages:` line in `tuya-mesh.yaml`, then
   restore it and compile again, so that the last build is the usual one). `tests/run.sh` prints `OK`.
2. If the change affects pairing or control: flashed, log captured, the relevant log lines checked (table in
   docs/protocol.md → «Диагностика»), and the human confirmed what they see.
3. `git status` shows no secrets, `tuya/`, logs or build output.
