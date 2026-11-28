"""ESPHome component: SIG Mesh provisioner for Tuya BLE-mesh lights.

Built and tested with ESPHome 2026.10.2 / ESP-IDF 5.5.6 on ESP32-S3. The sdkconfig option names follow
ciriousjoker/esphome_tmallgenie_xr1840wx2 (MIT), which builds esp_ble_mesh inside ESPHome with esp-idf.
"""
import esphome.codegen as cg
import esphome.config_validation as cv
from esphome.components import light, text_sensor
from esphome.components.esp32 import add_idf_sdkconfig_option, request_bluetooth
from esphome.const import CONF_ID, ENTITY_CATEGORY_DIAGNOSTIC

CODEOWNERS = []
DEPENDENCIES = ["esp32"]
AUTO_LOAD = ["text_sensor", "light"]
MULTI_CONF = False

CONF_STATUS = "status"
CONF_UNPROVISIONED = "unprovisioned"
CONF_SLOTS = "slots"
CONF_LED = "led"
CONF_LED_BRIGHTNESS = "led_brightness"

tuya_mesh_ns = cg.esphome_ns.namespace("tuya_mesh")
TuyaMeshHub = tuya_mesh_ns.class_("TuyaMeshHub", cg.Component)

CONFIG_SCHEMA = cv.All(
    cv.Schema(
        {
            cv.GenerateID(): cv.declare_id(TuyaMeshHub),
            cv.Optional(CONF_STATUS): text_sensor.text_sensor_schema(
                entity_category=ENTITY_CATEGORY_DIAGNOSTIC, icon="mdi:bluetooth-connect"
            ),
            cv.Optional(CONF_UNPROVISIONED): text_sensor.text_sensor_schema(
                entity_category=ENTITY_CATEGORY_DIAGNOSTIC, icon="mdi:bluetooth-search"
            ),
            # Which mesh address (and lamp MAC) each light slot controls.
            cv.Optional(CONF_SLOTS): text_sensor.text_sensor_schema(
                entity_category=ENTITY_CATEGORY_DIAGNOSTIC, icon="mdi:format-list-numbered"
            ),
            # Optional RGB light used as a pairing indicator (off when idle).
            cv.Optional(CONF_LED): cv.use_id(light.LightState),
            cv.Optional(CONF_LED_BRIGHTNESS, default=0.08): cv.percentage,
        }
    ).extend(cv.COMPONENT_SCHEMA),
    cv.only_with_framework("esp-idf"),
)


async def to_code(config):
    request_bluetooth()

    options = {
        "CONFIG_BT_ENABLED": True,
        "CONFIG_BT_BLUEDROID_ENABLED": True,
        "CONFIG_BT_NIMBLE_ENABLED": False,
        "CONFIG_BT_BLE_ENABLED": True,
        "CONFIG_BLE_MESH": True,
        "CONFIG_BLE_MESH_NODE": True,
        "CONFIG_BLE_MESH_PROVISIONER": True,
        "CONFIG_BLE_MESH_PB_ADV": True,
        "CONFIG_BLE_MESH_PB_GATT": True,
        "CONFIG_BLE_MESH_GATT_PROXY_CLIENT": True,
        "CONFIG_BLE_MESH_GATT_PROXY_SERVER": False,  # cannot coexist with the proxy client
        "CONFIG_BLE_MESH_CFG_CLI": True,
        "CONFIG_BLE_MESH_GENERIC_ONOFF_CLI": True,
        "CONFIG_BLE_MESH_LIGHT_LIGHTNESS_CLI": True,
        "CONFIG_BLE_MESH_LIGHT_CTL_CLI": True,
        "CONFIG_BLE_MESH_SETTINGS": True,
        "CONFIG_BLE_MESH_SUPPORT_BLE_ADV": True,
        "CONFIG_BLE_MESH_SUPPORT_BLE_SCAN": True,
        "CONFIG_MBEDTLS_CCM_C": True,
    }
    for option, value in options.items():
        add_idf_sdkconfig_option(option, value)
    add_idf_sdkconfig_option("CONFIG_BLE_MESH_MAX_PROV_NODES", 12)
    # Default 1: a Tuya time push (segmented) would collide with an AppKey Add or another push.
    add_idf_sdkconfig_option("CONFIG_BLE_MESH_TX_SEG_MSG_COUNT", 4)
    add_idf_sdkconfig_option("CONFIG_BLE_MESH_RX_SEG_MSG_COUNT", 4)

    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)

    if CONF_STATUS in config:
        sens = await text_sensor.new_text_sensor(config[CONF_STATUS])
        cg.add(var.set_status_sensor(sens))
    if CONF_UNPROVISIONED in config:
        sens = await text_sensor.new_text_sensor(config[CONF_UNPROVISIONED])
        cg.add(var.set_unprov_sensor(sens))
    if CONF_SLOTS in config:
        sens = await text_sensor.new_text_sensor(config[CONF_SLOTS])
        cg.add(var.set_slots_sensor(sens))
    if CONF_LED in config:
        led = await cg.get_variable(config[CONF_LED])
        cg.add(var.set_led(led))
        cg.add(var.set_led_brightness(config[CONF_LED_BRIGHTNESS]))
