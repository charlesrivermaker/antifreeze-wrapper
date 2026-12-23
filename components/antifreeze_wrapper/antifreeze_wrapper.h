#pragma once

// Anti-freeze and destratify for an AUX mini-split, in front of the stock aux_ac climate.
//
// The aux_ac climate is internal. This climate mirrors it to Home Assistant, except while
// anti-freeze or destratify is running the unit, when it shows off; the Anti-Freeze State and
// Destratify State binary sensors say when they're running. Commands from Home Assistant pass
// through to the unit; turning the unit on during a run hands it back to you.
//
// Workarounds for the AUX component, which stays stock:
//  - commands sent close together overwrite each other, so they're sent at least 2 s apart;
//  - a setpoint sent while the unit is in fan mode (or off after it) is dropped, so 15 s after
//    each command the unit is checked and anything it didn't take is resent (up to 4 times).

#include <string>

#include "esphome/components/binary_sensor/binary_sensor.h"
#include "esphome/components/climate/climate.h"
#include "esphome/components/number/number.h"
#include "esphome/components/sensor/sensor.h"
#include "esphome/components/switch/switch.h"
#include "esphome/core/component.h"
#include "esphome/core/optional.h"
#include "esphome/core/preferences.h"

namespace esphome::antifreeze_wrapper {

class AntifreezeWrapper;

/// A number setting owned by the wrapper, saved to flash when changed.
class WrapperNumber : public number::Number {
 public:
  void set_parent(AntifreezeWrapper *parent) { this->parent_ = parent; }
  void set_initial_value(float value) { this->initial_value_ = value; }
  void restore();

 protected:
  void control(float value) override;

  AntifreezeWrapper *parent_{nullptr};
  float initial_value_{NAN};
  ESPPreferenceObject pref_;
};

/// The Destratify on/off switch.
class WrapperSwitch : public switch_::Switch {
 public:
  void set_parent(AntifreezeWrapper *parent) { this->parent_ = parent; }

 protected:
  void write_state(bool state) override;

  AntifreezeWrapper *parent_{nullptr};
};

/// Who is running the AC.
enum class Control : uint8_t {
  NORMAL,               ///< you, the remote or a script (including off)
  ANTIFREEZE,           ///< anti-freeze has the unit heating at the heat floor
  ANTIFREEZE_STOPPING,  ///< anti-freeze is done; turning the unit off until it has stopped
  DESTRATIFY,           ///< destratify has the unit in fan mode
  DESTRATIFY_STOPPING,  ///< destratify is done; turning the unit off until the fan has stopped
};

/// A set of changes to send to the unit; unset fields are left alone.
struct Command {
  optional<climate::ClimateMode> mode;
  optional<float> target;
  optional<climate::ClimateFanMode> fan_mode;
  std::string custom_fan_mode;
  optional<climate::ClimateSwingMode> swing_mode;
  optional<climate::ClimatePreset> preset;
  std::string custom_preset;

  bool empty() const;
  /// Apply the changes in `newer` on top of these.
  void merge(const Command &newer);
};

class AntifreezeWrapper : public climate::Climate, public Component {
 public:
  void set_ac(climate::Climate *ac) { this->ac_ = ac; }
  void set_fan_speed_sensor(sensor::Sensor *s) { this->fan_speed_ = s; }
  void set_inverter_power_sensor(sensor::Sensor *s) { this->inverter_power_ = s; }
  void set_heat_floor(float c) { this->heat_floor_ = c; }
  void set_antifreeze_deadband(float c) { this->af_deadband_ = c; }
  void set_antifreeze_overrun(float c) { this->af_overrun_ = c; }
  void set_heating_reading_offset(float c) { this->heating_offset_ = c; }
  void set_antifreeze_min_run_time(uint32_t ms) { this->af_min_run_ms_ = ms; }
  void set_antifreeze_min_off_time(uint32_t ms) { this->af_min_off_ms_ = ms; }
  void set_antifreeze_setpoint(WrapperNumber *n) {
    this->af_setpoint_ = n;
    n->set_parent(this);
  }
  void set_destratify_minutes(WrapperNumber *n) {
    this->destrat_minutes_ = n;
    n->set_parent(this);
  }
  void set_destratify(WrapperSwitch *s) {
    this->destrat_ = s;
    s->set_parent(this);
  }
  void set_antifreeze_state(binary_sensor::BinarySensor *b) { this->af_state_ = b; }
  void set_destratify_state(binary_sensor::BinarySensor *b) { this->destrat_state_ = b; }

  void setup() override;
  void dump_config() override;
  // after aux_ac (DATA), which fills in its traits in setup()
  float get_setup_priority() const override { return setup_priority::DATA - 10.0f; }

  /// A setting changed (setpoint, destratify switch or minutes): act on it now.
  void on_settings_changed();
  /// Destratify was switched on: start a new hourly cycle now.
  void restart_destratify_cycle() { this->destrat_cycle_start_ms_ = millis(); }

 protected:
  climate::ClimateTraits traits() override;
  void control(const climate::ClimateCall &call) override;

  // the regular check, every 5 s and whenever the unit reports
  void tick_();
  void update_antifreeze_demand_();
  bool destratify_wants_fan_() const;
  void check_after_boot_();
  void run_normal_();
  void run_antifreeze_();
  void run_antifreeze_stopping_();
  void run_destratify_();
  void run_destratify_stopping_();

  void start_antifreeze_();
  void start_destratify_();
  void stop_(Control stopping);
  void hand_back_(const char *why);
  void set_control_(Control c);

  // sending commands to the unit
  void send_(const Command &cmd, bool is_resend = false);
  void flush_();
  void verify_();
  bool busy_() const { return this->has_pending_ || this->verifying_; }
  /// Resend `cmd` if the last command from the wrapper was long enough ago (for the stopping states).
  void retry_(const Command &cmd);

  // state shown to Home Assistant
  void publish_from_ac_();
  bool masked_() const { return this->control_ != Control::NORMAL; }

  bool at_heat_floor_() const;
  bool fan_stopped_() const;
  bool compressor_stopped_() const;

  climate::Climate *ac_{nullptr};
  sensor::Sensor *fan_speed_{nullptr};
  sensor::Sensor *inverter_power_{nullptr};
  WrapperNumber *af_setpoint_{nullptr};
  WrapperNumber *destrat_minutes_{nullptr};
  WrapperSwitch *destrat_{nullptr};
  binary_sensor::BinarySensor *af_state_{nullptr};
  binary_sensor::BinarySensor *destrat_state_{nullptr};

  float heat_floor_{16.0f};
  float af_deadband_{1.0f};
  float af_overrun_{2.0f};
  float heating_offset_{0.0f};  // how much lower the unit reads the room in heat mode
  uint32_t af_min_run_ms_{300000};
  uint32_t af_min_off_ms_{300000};

  Control control_{Control::NORMAL};
  bool booted_{false};  // the unit has reported and the state after a reboot is worked out

  bool reported_{false};
  uint32_t first_report_ms_{0};

  // heat mode shifts the room reading; see update_antifreeze_demand_()
  bool was_heating_{false};
  bool settling_{false};
  uint32_t heating_changed_ms_{0};

  // anti-freeze thermostat: whether the room needs heat
  bool af_demand_{false};
  uint32_t af_demand_changed_ms_{0};
  bool af_demand_ever_changed_{false};
  // the unit has accepted the anti-freeze setpoint (until then any setpoint is expected)
  bool af_floor_confirmed_{false};

  uint32_t destrat_cycle_start_ms_{0};

  // after someone takes the unit over with the remote, wait before taking it back
  bool taken_over_{false};
  uint32_t taken_over_ms_{0};

  // commands
  Command pending_;
  bool has_pending_{false};
  uint32_t last_send_ms_{0};
  bool sent_once_{false};
  optional<climate::ClimateMode> expected_mode_;
  optional<float> expected_target_;
  bool verifying_{false};
  uint8_t resends_{0};
  uint32_t last_retry_ms_{0};
  // changes made in HA while a run is showing as off, applied when the unit is yours again
  Command deferred_;
};

}  // namespace esphome::antifreeze_wrapper
