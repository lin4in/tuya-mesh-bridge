import esphome.codegen as cg
import esphome.config_validation as cv
from esphome.components import light
from esphome.const import CONF_OUTPUT_ID

from .. import TuyaMeshHub, tuya_mesh_ns

CONF_TUYA_MESH_ID = "tuya_mesh_id"
CONF_SLOT = "slot"
CONF_WARM_KELVIN = "warm_kelvin"
CONF_COLD_KELVIN = "cold_kelvin"

TuyaMeshLight = tuya_mesh_ns.class_("TuyaMeshLight", light.LightOutput)

CONFIG_SCHEMA = light.light_schema(
    TuyaMeshLight,
    light.LightType.BINARY,  # traits are overridden in C++ (COLOR_TEMPERATURE), as in tmallgenie
    default_restore_mode="RESTORE_DEFAULT_OFF",
).extend(
    {
        cv.GenerateID(CONF_TUYA_MESH_ID): cv.use_id(TuyaMeshHub),
        cv.Required(CONF_SLOT): cv.int_range(min=1, max=12),
        cv.Optional(CONF_WARM_KELVIN, default=2700): cv.int_range(min=800, max=20000),
        cv.Optional(CONF_COLD_KELVIN, default=6500): cv.int_range(min=800, max=20000),
    }
)


async def to_code(config):
    var = cg.new_Pvariable(config[CONF_OUTPUT_ID])
    await light.register_light(var, config)
    hub = await cg.get_variable(config[CONF_TUYA_MESH_ID])
    cg.add(var.set_hub(hub))
    cg.add(var.set_slot(config[CONF_SLOT]))
    cg.add(var.set_kelvin_range(config[CONF_WARM_KELVIN], config[CONF_COLD_KELVIN]))
    cg.add(hub.register_light(config[CONF_SLOT], var))
