# ESPHome component `tuya_mesh`

Developer notes for the code in this folder. User documentation (Russian): [../README.md](../README.md); protocol and
pairing stages: [../docs/protocol.md](../docs/protocol.md).

## Layout

| File | Role |
|---|---|
| `tuya-mesh.yaml` | board config: ESP32-S3-DevKitC-1 N16R8, Wi-Fi, API (with the `slot_command` action), 12 light slots, pairing and slot entities, status LED |
| `secrets.yaml.example` | template for `secrets.yaml` (Wi-Fi, `api_key`, `ota_password`), which is git-ignored |
| `components/tuya_mesh/__init__.py` | hub schema (`tuya_mesh:` with `status`, `unprovisioned`, `slots`, `led`) and the sdkconfig options for `esp_ble_mesh` |
| `components/tuya_mesh/light/__init__.py` | light platform (`light: platform: tuya_mesh`, `slot`, `warm_kelvin`, `cold_kelvin`) |
| `components/tuya_mesh/tuya_mesh_core.c/.h` | mesh core in plain C: provisioner, provisioning queue, configuration (AppKey, binds, publication, network transmit), command chains with retries, Tuya vendor model, GATT proxy client, node reset and restore |
| `components/tuya_mesh/tuya_mesh.cpp/.h` | ESPHome hub and light output: slot table and MAC store in preferences, slot commands, kelvin mapping, pairing LED |

The core is C because the `esp_ble_mesh` model macros use compound literals and designated initialisers that do not
compile as C++. Core callbacks run on the Bluetooth task; the hub `defer()`s everything to the ESPHome main loop.

## Build

```bash
python3 -m venv .venv && .venv/bin/pip install -r requirements.txt   # from the repository root
cd esphome && ../.venv/bin/esphome compile tuya-mesh.yaml
../.venv/bin/esphome upload tuya-mesh.yaml --device <port-or-host>
```

Built and tested with ESPHome 2026.10.2 and ESP-IDF 5.5.6 (the framework ESPHome selects). `esphome upload` flashes the
last build, so compile first. First flash over USB: hold BOOT, press RESET, release BOOT, upload, press RESET.

## Things to know

- **Logging.** The ESPHome build compiles ESP-IDF with log level ERROR, so `ESP_LOGI` in the C core is compiled out.
  Use the core's `TLOGI/TLOGW/TLOGE`; the hub uses the usual ESPHome macros. Mesh start-up lines (`provisioner enabled`,
  `NETKEY-FP`) are printed before Wi-Fi is up and are only visible on the USB port.
- **Node table.** The stack sends nothing to a unicast address that is not in the provisioner's node table
  (`ready_to_send()` in `access.c`, "Failed to find Dst"). `tmesh_core_restore_node()` puts a lamp back with
  `bt_mesh_provisioner_provision()` (declared in `pvnr_mgmt.h`, which `esp_ble_mesh_defs.h` includes) and an all-zero
  device key, which marks "no configuration or reset over the mesh".
- **One message per destination.** A second acknowledged message to the same address while one is pending fails with
  -16 (busy). Commands are therefore per-lamp chains (`seq_t` in the core), retried with the same TID.
- **Preferences.** `SlotTable` (`tuya_mesh_table`) holds the AppKey: never change its layout, or the stored table
  (and the AppKey the lamps use) is lost. New per-slot data goes into a separate preference, as `SlotMacs` does.
- **UUID.** With `CONFIG_BLE_MESH_NODE=y` the stack reads `uuid`, not `prov_uuid`; leaving it empty asserts at boot.
- **Status LED.** WS2812 on `GPIO48` (DevKitC-1 v1.0); v1.1 boards use `GPIO38`.

## Credits

The way `esp_ble_mesh` is embedded in ESPHome (sdkconfig options, light output, deferring Bluetooth callbacks to the
main loop) follows [ciriousjoker/esphome_tmallgenie_xr1840wx2](https://github.com/ciriousjoker/esphome_tmallgenie_xr1840wx2) (MIT).
