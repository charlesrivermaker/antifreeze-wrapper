# Antifreeze wrapper

An ESPHome external component that adds **anti-freeze** and **destratify** to an AUX-built
mini-split controlled by [GrKoR's `aux_ac` component](https://github.com/GrKoR/esphome_aux_ac_component),
without modifying it.

The `aux_ac` climate is made internal. The `antifreeze_wrapper` climate sits in front of it and
is what Home Assistant sees:

- It mirrors the unit, **except while anti-freeze or destratify is running it, when it shows off.**
  The *Anti-Freeze State* and *Destratify State* binary sensors say when they're running, so
  scripts, scenes and dashboards never mistake an anti-freeze run for normal heating.
- Commands from Home Assistant pass straight through. Turning the unit on during a run hands it
  back to you; "off" during a run does nothing (it already shows off); other changes made during a
  run (setpoint, fan...) are kept and applied when you next turn it on.

## Anti-freeze

Always on; only the setpoint (°F) is adjustable. Below *setpoint − deadband* (default 1 °C) the
unit heats at its lowest setpoint (`heat_floor`, default 16 °C); above *setpoint + overrun*
(default 2 °C) it is turned off, with minimum run and off times (default 5 min). It keeps turning
the unit off until the fan and compressor have stopped. If the unit is already heating to your
own setpoint, it's left alone.

Some units read the room lower while in heat mode (an 18k and a 12k AUX unit both read exactly
3 °C lower), which would make anti-freeze overheat the room by that much. Set
`heating_reading_offset` to the difference to correct for it. To find yours, watch the indoor
temperature as you turn heat off: it jumps up within seconds. Only anti-freeze uses the corrected
reading; the temperature shown in Home Assistant is the unit's own.

## Destratify

When switched on, runs the indoor fan (fan only, medium) for the first N minutes of each hour,
but only while the unit is otherwise off and anti-freeze isn't heating.

## Workarounds for `aux_ac`

- Commands sent close together overwrite each other, so they're sent at least 2 s apart.
- A setpoint sent while the unit is in fan mode (or off after it) is dropped, so 15 s after each
  command (including yours from Home Assistant) the unit is checked and anything it didn't take
  is resent, up to 4 times.
- After a reboot `aux_ac` says the room is at 0 °C until the unit's temperature report arrives, so
  that reading is ignored for up to a minute.

## Remote control and reboots

If the unit is changed with the remote during a run, it's handed back to you and anti-freeze
waits 5 minutes before taking it again. The running state isn't saved (to spare the flash); after
a reboot it's worked out from the unit: heating at the heat floor means anti-freeze, fan mode with
destratify on means destratify.

## Example

```yaml
external_components:
  - source:
      type: git
      url: https://github.com/GrKoR/esphome_aux_ac_component
    components: [aux_ac]
  - source:
      type: git
      url: https://github.com/charlesrivermaker/antifreeze-wrapper
      ref: v1.0.1
    components: [antifreeze_wrapper]

esp8266:
  board: esp12e
  restore_from_flash: true   # keep the settings across power cuts

climate:
  - platform: aux_ac
    id: aux_id
    name: Mini-split AUX
    internal: true
    actual_fan_speed:
      name: Actual Fan Speed
      id: fan_speed
    inverter_power:
      name: Inverter Power
      id: inverter_power
    # ... the rest of your aux_ac options

  - platform: antifreeze_wrapper
    name: Mini-split            # use the old aux_ac name to keep the HA entity
    ac: aux_id
    actual_fan_speed: fan_speed     # optional: wait for the fan to stop
    inverter_power: inverter_power  # optional: wait for the compressor to stop
    # heat_floor: 16 °C
    # antifreeze_deadband: 1 °C
    # antifreeze_overrun: 2 °C
    # heating_reading_offset: 0 °C  # see Anti-freeze above
    # antifreeze_min_run_time: 5min
    # antifreeze_min_off_time: 5min
    antifreeze_setpoint:
      name: Anti-Freeze Setpoint
      initial_value: 54.5       # °F, 40-56
    antifreeze_state:
      name: Anti-Freeze State
    destratify:
      name: Destratify
    destratify_minutes:
      name: Destratify Minutes Per Hour
      initial_value: 10
    destratify_state:
      name: Destratify State
```

Written for ESPHome 2026.11 and later on an ESP8266 (SLWF-01pro).

## Changes

- **v1.0.1**: don't start anti-freeze from the 0 °C reported just after a reboot; add
  `heating_reading_offset`.
- **v1.0.0**: first version.
