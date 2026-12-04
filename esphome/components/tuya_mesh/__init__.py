"""ESPHome component: SIG Mesh provisioner for Tuya BLE-mesh lights.

Built and tested with ESPHome 2026.10.2 / ESP-IDF 5.5.6 on ESP32-S3. The sdkconfig option names follow
ciriousjoker/esphome_tmallgenie_xr1840wx2 (MIT), which builds esp_ble_mesh inside ESPHome with esp-idf.
"""
import gzip
from pathlib import Path

import esphome.codegen as cg
import esphome.config_validation as cv
from esphome.components import light, logger, socket, text_sensor, web_server_base
from esphome.components.esp32 import add_idf_sdkconfig_option, request_bluetooth
from esphome.config_helpers import filter_source_files_from_defines
from esphome.const import CONF_ID, CONF_PASSWORD, CONF_PORT, CONF_USERNAME, ENTITY_CATEGORY_DIAGNOSTIC

CODEOWNERS = []
DEPENDENCIES = ["esp32"]
MULTI_CONF = False

CONF_STATUS = "status"
CONF_UNPROVISIONED = "unprovisioned"
CONF_SLOTS = "slots"
CONF_LED = "led"
CONF_LED_BRIGHTNESS = "led_brightness"
CONF_WEB = "web"


def AUTO_LOAD(config=None):
    base = ["text_sensor", "light"]
    # A falsy config is a tooling probe for the maximal set (as in the api component).
    if not config or CONF_WEB in config:
        base.append("web_server_base")
    return base


# Without "web:" none of the web page code is built (the option is meant to be left out by those who do not want it).
FILTER_SOURCE_FILES = filter_source_files_from_defines(
    {"web.cpp": "USE_TUYA_MESH_WEB", "web_hub.cpp": "USE_TUYA_MESH_WEB", "web_logic.cpp": "USE_TUYA_MESH_WEB"}
)

tuya_mesh_ns = cg.esphome_ns.namespace("tuya_mesh")
TuyaMeshHub = tuya_mesh_ns.class_("TuyaMeshHub", cg.Component)
TuyaMeshWeb = tuya_mesh_ns.class_("TuyaMeshWeb", cg.Component)


def _consume_web_sockets(config):
    # Browsers keep their connections open (keep-alive) and httpd allows up to 7, so reserve as many as ESPHome's own
    # web_server does: too few would leave Sprut.Hub's API reconnect without a socket. The listening socket is counted
    # by web_server_base.
    socket.consume_sockets(5, "tuya_mesh_web")(config)
    return config


WEB_SCHEMA = cv.All(
    cv.Schema(
        {
            cv.GenerateID(): cv.declare_id(TuyaMeshWeb),
            cv.GenerateID(web_server_base.CONF_WEB_SERVER_BASE_ID): cv.use_id(web_server_base.WebServerBase),
            cv.Optional(CONF_PORT, default=80): cv.port,
            cv.Optional(CONF_USERNAME, default="admin"): cv.All(cv.string_strict, cv.Length(min=1)),
            cv.Required(CONF_PASSWORD): cv.All(cv.string_strict, cv.Length(min=1)),
        }
    ),
    _consume_web_sockets,
)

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
            # Web page on the board (esphome/web.yaml); leave out to build without it.
            cv.Optional(CONF_WEB): WEB_SCHEMA,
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
    add_idf_sdkconfig_option("CONFIG_BLE_MESH_MAX_PROV_NODES", 12)  # TMESH_MAX_NODES in tuya_mesh_core.h
    # Replay protection list: one entry per source address that sends to the board. The default 10 was full with 10
    # lamps, and every message of an 11th lamp was dropped as a replay ("BLE_MESH: RPLFull", 2026-12-04). 12 lamps,
    # type A lamps have 6 elements.
    add_idf_sdkconfig_option("CONFIG_BLE_MESH_CRPL", 72)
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
    if CONF_WEB in config:
        await _web_to_code(var, config[CONF_WEB])


async def _web_to_code(hub, web):
    cg.add_define("USE_TUYA_MESH_WEB")
    # Digest auth of the shared ESPHome HTTP server (web_server_idf); the web_server component itself is not used.
    cg.add_define("USE_WEBSERVER_AUTH")
    cg.add_define("USE_WEBSERVER_AUTH_DIGEST")
    base = await cg.get_variable(web[web_server_base.CONF_WEB_SERVER_BASE_ID])
    cg.add(base.set_port(web[CONF_PORT]))
    cg.add(base.set_auth_username(web[CONF_USERNAME]))
    cg.add(base.set_auth_password(web[CONF_PASSWORD]))
    logger.request_log_listener()
    page = gzip.compress((Path(__file__).parent / "web" / "index.html").read_bytes(), mtime=0)
    cg.add_global(
        cg.RawExpression(
            f"static const uint8_t TUYA_MESH_WEB_PAGE[{len(page)}] = {{{', '.join(str(b) for b in page)}}}"
        )
    )
    var = cg.new_Pvariable(web[CONF_ID])
    await cg.register_component(var, web)
    cg.add(var.set_hub(hub))
    cg.add(var.set_base(base))
    cg.add(var.set_page(cg.RawExpression("TUYA_MESH_WEB_PAGE"), len(page)))
