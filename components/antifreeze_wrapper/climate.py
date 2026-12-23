"""Climate entity that sits in front of an aux_ac climate and runs anti-freeze and destratify.

The aux_ac climate is made internal; this entity mirrors it to Home Assistant, except while
anti-freeze or destratify is running the unit, when it shows off. Their own binary sensors
say when they're running. Commands from Home Assistant pass straight through.
"""

import esphome.codegen as cg
from esphome.components import binary_sensor, climate, number, sensor, switch
import esphome.config_validation as cv
from esphome.const import CONF_INITIAL_VALUE, DEVICE_CLASS_TEMPERATURE

from . import antifreeze_wrapper_ns

DEPENDENCIES = ["climate"]

AntifreezeWrapper = antifreeze_wrapper_ns.class_("AntifreezeWrapper", climate.Climate, cg.Component)
WrapperNumber = antifreeze_wrapper_ns.class_("WrapperNumber", number.Number)
WrapperSwitch = antifreeze_wrapper_ns.class_("WrapperSwitch", switch.Switch)

CONF_AC = "ac"
CONF_ACTUAL_FAN_SPEED = "actual_fan_speed"
CONF_INVERTER_POWER = "inverter_power"
CONF_HEAT_FLOOR = "heat_floor"
CONF_ANTIFREEZE_DEADBAND = "antifreeze_deadband"
CONF_ANTIFREEZE_OVERRUN = "antifreeze_overrun"
CONF_HEATING_READING_OFFSET = "heating_reading_offset"
CONF_ANTIFREEZE_MIN_RUN_TIME = "antifreeze_min_run_time"
CONF_ANTIFREEZE_MIN_OFF_TIME = "antifreeze_min_off_time"
CONF_ANTIFREEZE_SETPOINT = "antifreeze_setpoint"
CONF_ANTIFREEZE_STATE = "antifreeze_state"
CONF_DESTRATIFY = "destratify"
CONF_DESTRATIFY_MINUTES = "destratify_minutes"
CONF_DESTRATIFY_STATE = "destratify_state"

# Anti-freeze setpoint, °F. Setpoint + overrun must stay below the heat floor (16 °C = 60.8 °F).
SETPOINT_MIN_F = 40.0
SETPOINT_MAX_F = 56.0
SETPOINT_STEP_F = 0.5


def _check_overrun(config):
    max_c = (SETPOINT_MAX_F - 32.0) / 1.8
    if max_c + config[CONF_ANTIFREEZE_OVERRUN] >= config[CONF_HEAT_FLOOR]:
        raise cv.Invalid(
            f"{SETPOINT_MAX_F} °F + antifreeze_overrun must be below heat_floor, or "
            "anti-freeze could never turn the unit off"
        )
    return config


CONFIG_SCHEMA = cv.All(
    climate.climate_schema(AntifreezeWrapper)
    .extend(
        {
            cv.Required(CONF_AC): cv.use_id(climate.Climate),
            cv.Optional(CONF_ACTUAL_FAN_SPEED): cv.use_id(sensor.Sensor),
            cv.Optional(CONF_INVERTER_POWER): cv.use_id(sensor.Sensor),
            # the AC's lowest heat setpoint, which anti-freeze heats at
            cv.Optional(CONF_HEAT_FLOOR, default="16 °C"): cv.temperature,
            # start heating below setpoint - deadband, stop above setpoint + overrun
            cv.Optional(CONF_ANTIFREEZE_DEADBAND, default="1 °C"): cv.temperature_delta,
            cv.Optional(CONF_ANTIFREEZE_OVERRUN, default="2 °C"): cv.temperature_delta,
            # how much lower the unit reads the room while in heat mode
            cv.Optional(CONF_HEATING_READING_OFFSET, default="0 °C"): cv.temperature_delta,
            cv.Optional(
                CONF_ANTIFREEZE_MIN_RUN_TIME, default="5min"
            ): cv.positive_time_period_milliseconds,
            cv.Optional(
                CONF_ANTIFREEZE_MIN_OFF_TIME, default="5min"
            ): cv.positive_time_period_milliseconds,
            cv.Required(CONF_ANTIFREEZE_SETPOINT): number.number_schema(
                WrapperNumber,
                device_class=DEVICE_CLASS_TEMPERATURE,
                unit_of_measurement="°F",
                icon="mdi:snowflake-thermometer",
            ).extend(
                {
                    cv.Optional(CONF_INITIAL_VALUE, default=54.5): cv.float_range(
                        min=SETPOINT_MIN_F, max=SETPOINT_MAX_F
                    ),
                }
            ),
            cv.Required(CONF_ANTIFREEZE_STATE): binary_sensor.binary_sensor_schema(
                icon="mdi:snowflake-alert",
            ),
            cv.Required(CONF_DESTRATIFY): switch.switch_schema(
                WrapperSwitch,
                icon="mdi:fan-clock",
                default_restore_mode="RESTORE_DEFAULT_OFF",
            ),
            cv.Required(CONF_DESTRATIFY_MINUTES): number.number_schema(
                WrapperNumber,
                unit_of_measurement="min",
                icon="mdi:fan-clock",
            ).extend(
                {
                    cv.Optional(CONF_INITIAL_VALUE, default=10): cv.int_range(
                        min=1, max=59
                    ),
                }
            ),
            cv.Required(CONF_DESTRATIFY_STATE): binary_sensor.binary_sensor_schema(
                icon="mdi:fan",
            ),
        }
    )
    .extend(cv.COMPONENT_SCHEMA),
    _check_overrun,
)


async def to_code(config):
    var = await climate.new_climate(config)
    await cg.register_component(var, config)

    cg.add(var.set_ac(await cg.get_variable(config[CONF_AC])))
    if CONF_ACTUAL_FAN_SPEED in config:
        cg.add(var.set_fan_speed_sensor(await cg.get_variable(config[CONF_ACTUAL_FAN_SPEED])))
    if CONF_INVERTER_POWER in config:
        cg.add(var.set_inverter_power_sensor(await cg.get_variable(config[CONF_INVERTER_POWER])))

    cg.add(var.set_heat_floor(config[CONF_HEAT_FLOOR]))
    cg.add(var.set_antifreeze_deadband(config[CONF_ANTIFREEZE_DEADBAND]))
    cg.add(var.set_antifreeze_overrun(config[CONF_ANTIFREEZE_OVERRUN]))
    cg.add(var.set_heating_reading_offset(config[CONF_HEATING_READING_OFFSET]))
    cg.add(var.set_antifreeze_min_run_time(config[CONF_ANTIFREEZE_MIN_RUN_TIME]))
    cg.add(var.set_antifreeze_min_off_time(config[CONF_ANTIFREEZE_MIN_OFF_TIME]))

    conf = config[CONF_ANTIFREEZE_SETPOINT]
    num = await number.new_number(
        conf, min_value=SETPOINT_MIN_F, max_value=SETPOINT_MAX_F, step=SETPOINT_STEP_F
    )
    cg.add(num.set_initial_value(conf[CONF_INITIAL_VALUE]))
    cg.add(var.set_antifreeze_setpoint(num))

    conf = config[CONF_DESTRATIFY_MINUTES]
    num = await number.new_number(conf, min_value=1, max_value=59, step=1)
    cg.add(num.set_initial_value(conf[CONF_INITIAL_VALUE]))
    cg.add(var.set_destratify_minutes(num))

    sw = await switch.new_switch(config[CONF_DESTRATIFY])
    cg.add(var.set_destratify(sw))

    cg.add(var.set_antifreeze_state(await binary_sensor.new_binary_sensor(config[CONF_ANTIFREEZE_STATE])))
    cg.add(var.set_destratify_state(await binary_sensor.new_binary_sensor(config[CONF_DESTRATIFY_STATE])))
