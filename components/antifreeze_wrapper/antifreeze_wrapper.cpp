#include "antifreeze_wrapper.h"

#include <cmath>
#include <vector>

#include "esphome/core/hal.h"
#include "esphome/core/log.h"

namespace esphome::antifreeze_wrapper {

static const char *const TAG = "antifreeze_wrapper";

static constexpr uint32_t TICK_MS = 5000;
static constexpr uint32_t COMMAND_GAP_MS = 2000;     // commands closer than this overwrite each other
static constexpr uint32_t VERIFY_DELAY_MS = 15000;   // the unit reports every 7 s
static constexpr uint8_t MAX_RESENDS = 4;
static constexpr uint32_t RETRY_MS = 60000;          // turning the unit off (or the fan on) again
static constexpr uint32_t TAKEOVER_HOLD_MS = 300000; // after a takeover, before taking the unit back
static constexpr uint32_t BOOT_TEMP_WAIT_MS = 60000; // for a real room temperature after a reboot
static constexpr uint32_t HEAT_SETTLE_MS = 120000;   // for the room reading to shift after heat goes on or off
static constexpr uint32_t HOUR_MS = 3600000;
static constexpr float SETPOINT_TOLERANCE = 0.25f;

static float f_to_c(float f) { return (f - 32.0f) / 1.8f; }

static const char *control_name(Control c) {
  switch (c) {
    case Control::NORMAL:
      return "Normal";
    case Control::ANTIFREEZE:
      return "Anti-freeze";
    case Control::ANTIFREEZE_STOPPING:
      return "Anti-freeze (stopping)";
    case Control::DESTRATIFY:
      return "Destratify";
    case Control::DESTRATIFY_STOPPING:
      return "Destratify (stopping)";
  }
  return "?";
}

static const char *mode_name(climate::ClimateMode m) { return LOG_STR_ARG(climate::climate_mode_to_string(m)); }

// ---- settings ----

void WrapperNumber::restore() {
  this->pref_ = this->make_entity_preference<float>();
  float value;
  if (!this->pref_.load(&value) || std::isnan(value) || value < this->traits.get_min_value() ||
      value > this->traits.get_max_value())
    value = this->initial_value_;
  this->publish_state(value);
}

void WrapperNumber::control(float value) {
  this->publish_state(value);
  this->pref_.save(&value);
  if (this->parent_ != nullptr)
    this->parent_->on_settings_changed();
}

void WrapperSwitch::write_state(bool state) {
  bool turned_on = state && !this->state;
  this->publish_state(state);
  if (this->parent_ == nullptr)
    return;
  if (turned_on)
    this->parent_->restart_destratify_cycle();
  this->parent_->on_settings_changed();
}

// ---- Command ----

bool Command::empty() const {
  return !this->mode.has_value() && !this->target.has_value() && !this->fan_mode.has_value() &&
         this->custom_fan_mode.empty() && !this->swing_mode.has_value() && !this->preset.has_value() &&
         this->custom_preset.empty();
}

void Command::merge(const Command &newer) {
  if (newer.mode.has_value())
    this->mode = newer.mode;
  if (newer.target.has_value())
    this->target = newer.target;
  if (newer.fan_mode.has_value()) {
    this->fan_mode = newer.fan_mode;
    this->custom_fan_mode.clear();
  }
  if (!newer.custom_fan_mode.empty()) {
    this->custom_fan_mode = newer.custom_fan_mode;
    this->fan_mode.reset();
  }
  if (newer.swing_mode.has_value())
    this->swing_mode = newer.swing_mode;
  if (newer.preset.has_value()) {
    this->preset = newer.preset;
    this->custom_preset.clear();
  }
  if (!newer.custom_preset.empty()) {
    this->custom_preset = newer.custom_preset;
    this->preset.reset();
  }
}

// ---- setup ----

void AntifreezeWrapper::setup() {
  // offer Home Assistant the same custom fan modes and presets as the unit
  auto ac_traits = this->ac_->get_traits();
  const auto &fans = ac_traits.get_supported_custom_fan_modes();
  this->set_supported_custom_fan_modes(std::vector<const char *>(fans.begin(), fans.end()));
  const auto &presets = ac_traits.get_supported_custom_presets();
  this->set_supported_custom_presets(std::vector<const char *>(presets.begin(), presets.end()));

  this->af_setpoint_->restore();
  this->destrat_minutes_->restore();
  this->destrat_cycle_start_ms_ = millis();
  this->destrat_->restore();
  this->af_state_->publish_initial_state(false);
  this->destrat_state_->publish_initial_state(false);

  // Don't act inside the unit's callback: a command from here would publish (optimistic mode)
  // and call back in. Run the check right after instead.
  this->ac_->add_on_state_callback([this](climate::Climate & /*ac*/) {
    this->publish_from_ac_();
    this->defer("tick_now", [this]() { this->tick_(); });
  });
  this->set_interval("tick", TICK_MS, [this]() { this->tick_(); });
}

void AntifreezeWrapper::dump_config() {
  ESP_LOGCONFIG(TAG, "Antifreeze wrapper '%s':", LOG_STR_ARG(this->get_log_name()));
  ESP_LOGCONFIG(TAG, "  Heat floor: %.1f °C", this->heat_floor_);
  ESP_LOGCONFIG(TAG, "  Anti-freeze: setpoint %.1f °F, deadband %.1f °C, overrun %.1f °C", this->af_setpoint_->state,
                this->af_deadband_, this->af_overrun_);
  ESP_LOGCONFIG(TAG, "  Anti-freeze min run / off: %u / %u s", (unsigned) (this->af_min_run_ms_ / 1000),
                (unsigned) (this->af_min_off_ms_ / 1000));
  ESP_LOGCONFIG(TAG, "  Heating reading offset: %.1f °C", this->heating_offset_);
  ESP_LOGCONFIG(TAG, "  Destratify: %s, %.0f min per hour", ONOFF(this->destrat_->state),
                this->destrat_minutes_->state);
}

void AntifreezeWrapper::on_settings_changed() {
  this->defer("tick_now", [this]() { this->tick_(); });
}

climate::ClimateTraits AntifreezeWrapper::traits() { return this->ac_->get_traits(); }

// ---- commands from Home Assistant ----

void AntifreezeWrapper::control(const climate::ClimateCall &call) {
  Command cmd;
  if (call.get_mode().has_value())
    cmd.mode = *call.get_mode();
  if (call.get_target_temperature().has_value())
    cmd.target = *call.get_target_temperature();
  if (call.get_fan_mode().has_value()) {
    cmd.fan_mode = *call.get_fan_mode();
  } else if (call.has_custom_fan_mode()) {
    auto s = call.get_custom_fan_mode();
    cmd.custom_fan_mode.assign(s.c_str(), s.size());
  }
  if (call.get_swing_mode().has_value())
    cmd.swing_mode = *call.get_swing_mode();
  if (call.get_preset().has_value()) {
    cmd.preset = *call.get_preset();
  } else if (call.has_custom_preset()) {
    auto s = call.get_custom_preset();
    cmd.custom_preset.assign(s.c_str(), s.size());
  }

  bool turning_on = cmd.mode.has_value() && *cmd.mode != climate::CLIMATE_MODE_OFF;
  if (this->masked_() && !turning_on) {
    // The unit shows as off while anti-freeze or destratify runs it, so "off" changes nothing.
    // Keep any other change (setpoint, fan...) for when you turn it on, and show it now.
    cmd.mode.reset();
    this->deferred_.merge(cmd);
    if (cmd.target.has_value())
      this->target_temperature = *cmd.target;
    if (cmd.fan_mode.has_value())
      this->set_fan_mode_(*cmd.fan_mode);
    else if (!cmd.custom_fan_mode.empty())
      this->set_custom_fan_mode_(cmd.custom_fan_mode.c_str());
    if (cmd.swing_mode.has_value())
      this->swing_mode = *cmd.swing_mode;
    if (cmd.preset.has_value())
      this->set_preset_(*cmd.preset);
    else if (!cmd.custom_preset.empty())
      this->set_custom_preset_(cmd.custom_preset.c_str());
    this->publish_state();
    return;
  }

  if (this->masked_()) {
    ESP_LOGI(TAG, "Turned on from Home Assistant during %s: the unit is yours", control_name(this->control_));
    // anti-freeze waits before taking the unit back (if you chose something other than heat)
    this->taken_over_ = true;
    this->taken_over_ms_ = millis();
    this->set_control_(Control::NORMAL);
  }
  Command full = this->deferred_;
  full.merge(cmd);
  this->deferred_ = Command();
  if (full.empty()) {
    this->publish_state();
    return;
  }
  this->send_(full);
}

// ---- the regular check ----

void AntifreezeWrapper::tick_() {
  this->check_after_boot_();
  if (!this->booted_)
    return;
  this->update_antifreeze_demand_();
  switch (this->control_) {
    case Control::NORMAL:
      this->run_normal_();
      break;
    case Control::ANTIFREEZE:
      this->run_antifreeze_();
      break;
    case Control::ANTIFREEZE_STOPPING:
      this->run_antifreeze_stopping_();
      break;
    case Control::DESTRATIFY:
      this->run_destratify_();
      break;
    case Control::DESTRATIFY_STOPPING:
      this->run_destratify_stopping_();
      break;
  }
}

// The state isn't saved (that would wear the flash), so after a reboot work out from the unit
// whether anti-freeze or destratify was running it. Waits for the unit's first report.
void AntifreezeWrapper::check_after_boot_() {
  float temp = this->ac_->current_temperature;
  if (this->booted_ || std::isnan(temp))
    return;
  // aux_ac says 0 °C until the unit's temperature report arrives, a moment after its first (mode)
  // report. Believing it would start anti-freeze in a warm room. A room that really is at 0 °C
  // still gets heat, once the wait is over.
  if (!this->reported_) {
    this->reported_ = true;
    this->first_report_ms_ = millis();
  }
  if (temp == 0.0f && millis() - this->first_report_ms_ < BOOT_TEMP_WAIT_MS)
    return;
  this->booted_ = true;
  this->was_heating_ = this->ac_->mode == climate::CLIMATE_MODE_HEAT;
  if (this->ac_->mode == climate::CLIMATE_MODE_HEAT && this->at_heat_floor_()) {
    // carry on heating until the room is warm, without waiting for a minimum run time
    this->af_demand_ = true;
    this->af_demand_ever_changed_ = true;
    this->af_demand_changed_ms_ = millis() - this->af_min_run_ms_;
    this->af_floor_confirmed_ = true;
    ESP_LOGI(TAG, "After reboot: unit heating at %.1f °C, so anti-freeze was running it", this->heat_floor_);
    this->set_control_(Control::ANTIFREEZE);
  } else if (this->ac_->mode == climate::CLIMATE_MODE_FAN_ONLY && this->destrat_->state) {
    ESP_LOGI(TAG, "After reboot: unit in fan mode, so destratify was running it");
    this->set_control_(Control::DESTRATIFY);
  }
  this->publish_from_ac_();
}

// The anti-freeze thermostat: heat below setpoint - deadband until above setpoint + overrun.
void AntifreezeWrapper::update_antifreeze_demand_() {
  float temp = this->ac_->current_temperature;
  float setpoint = f_to_c(this->af_setpoint_->state);
  if (std::isnan(temp) || std::isnan(setpoint))
    return;
  uint32_t now = millis();
  // The unit reads the room lower while in heat mode. The reading shifts some seconds after the
  // mode does, so ignore it until it has settled.
  bool heating = this->ac_->mode == climate::CLIMATE_MODE_HEAT;
  if (heating != this->was_heating_) {
    this->was_heating_ = heating;
    this->heating_changed_ms_ = now;
    this->settling_ = true;
  }
  if (this->settling_ && now - this->heating_changed_ms_ < HEAT_SETTLE_MS)
    return;
  this->settling_ = false;
  if (heating)
    temp += this->heating_offset_;
  uint32_t min_time = this->af_demand_ ? this->af_min_run_ms_ : this->af_min_off_ms_;
  if (this->af_demand_ever_changed_ && now - this->af_demand_changed_ms_ < min_time)
    return;
  bool demand = this->af_demand_;
  if (!demand && temp < setpoint - this->af_deadband_)
    demand = true;
  else if (demand && temp > setpoint + this->af_overrun_)
    demand = false;
  if (demand == this->af_demand_)
    return;
  ESP_LOGI(TAG, "Anti-freeze: %.1f °C, setpoint %.1f °C, %s", temp, setpoint, demand ? "needs heat" : "warm enough");
  this->af_demand_ = demand;
  this->af_demand_ever_changed_ = true;
  this->af_demand_changed_ms_ = now;
}

bool AntifreezeWrapper::destratify_wants_fan_() const {
  float minutes = this->destrat_minutes_->state;
  if (!this->destrat_->state || std::isnan(minutes))
    return false;
  return (millis() - this->destrat_cycle_start_ms_) % HOUR_MS < (uint32_t) (minutes * 60000.0f);
}

void AntifreezeWrapper::run_normal_() {
  bool held = this->taken_over_ && millis() - this->taken_over_ms_ < TAKEOVER_HOLD_MS;
  if (this->busy_() || held)
    return;
  if (this->af_demand_) {
    // leave it alone if it's already heating (to your own setpoint)
    if (this->ac_->mode != climate::CLIMATE_MODE_HEAT)
      this->start_antifreeze_();
    return;
  }
  if (this->destratify_wants_fan_() && this->ac_->mode == climate::CLIMATE_MODE_OFF)
    this->start_destratify_();
}

void AntifreezeWrapper::run_antifreeze_() {
  if (!this->af_demand_) {
    this->stop_(Control::ANTIFREEZE_STOPPING);
    return;
  }
  if (this->busy_())
    return;
  // Until the unit has accepted the heat floor any setpoint is expected, so only the mode counts.
  bool as_asked =
      this->ac_->mode == climate::CLIMATE_MODE_HEAT && (!this->af_floor_confirmed_ || this->at_heat_floor_());
  if (!as_asked)
    this->hand_back_("Anti-freeze: unit changed outside Home Assistant (remote?)");
}

void AntifreezeWrapper::run_antifreeze_stopping_() {
  if (this->af_demand_) {
    this->start_antifreeze_();
    return;
  }
  if (this->busy_())
    return;
  Command off;
  off.mode = climate::CLIMATE_MODE_OFF;
  auto mode = this->ac_->mode;
  if (mode == climate::CLIMATE_MODE_OFF) {
    if (this->fan_stopped_() && this->compressor_stopped_()) {
      ESP_LOGI(TAG, "Anti-freeze: unit stopped");
      this->set_control_(Control::NORMAL);
    } else {
      this->retry_(off);  // keep at it until the fan and compressor have stopped
    }
    return;
  }
  if (mode == climate::CLIMATE_MODE_HEAT && (!this->af_floor_confirmed_ || this->at_heat_floor_())) {
    this->retry_(off);  // the off command was lost
    return;
  }
  this->hand_back_("Anti-freeze: unit changed outside Home Assistant (remote?)");
}

void AntifreezeWrapper::run_destratify_() {
  if (this->af_demand_) {
    this->start_antifreeze_();  // heat takes over from the fan run
    return;
  }
  if (!this->destratify_wants_fan_()) {
    this->stop_(Control::DESTRATIFY_STOPPING);
    return;
  }
  if (this->busy_())
    return;
  auto mode = this->ac_->mode;
  if (mode == climate::CLIMATE_MODE_FAN_ONLY)
    return;
  if (mode == climate::CLIMATE_MODE_OFF) {
    // the command was lost, or it was turned off with the remote: start the fan again
    Command fan;
    fan.mode = climate::CLIMATE_MODE_FAN_ONLY;
    fan.fan_mode = climate::CLIMATE_FAN_MEDIUM;
    this->retry_(fan);
    return;
  }
  this->hand_back_("Destratify: unit changed outside Home Assistant (remote?)");
}

void AntifreezeWrapper::run_destratify_stopping_() {
  if (this->af_demand_) {
    this->start_antifreeze_();
    return;
  }
  if (this->busy_())
    return;
  Command off;
  off.mode = climate::CLIMATE_MODE_OFF;
  auto mode = this->ac_->mode;
  if (mode == climate::CLIMATE_MODE_OFF && this->fan_stopped_()) {
    ESP_LOGI(TAG, "Destratify: fan stopped");
    this->set_control_(Control::NORMAL);
    return;
  }
  if (mode == climate::CLIMATE_MODE_OFF || mode == climate::CLIMATE_MODE_FAN_ONLY) {
    this->retry_(off);
    return;
  }
  this->hand_back_("Destratify: unit changed outside Home Assistant (remote?)");
}

void AntifreezeWrapper::start_antifreeze_() {
  ESP_LOGI(TAG, "Anti-freeze: heating at %.1f °C", this->heat_floor_);
  this->af_floor_confirmed_ = false;
  this->set_control_(Control::ANTIFREEZE);
  Command cmd;
  cmd.mode = climate::CLIMATE_MODE_HEAT;
  cmd.target = this->heat_floor_;
  this->send_(cmd);
  this->last_retry_ms_ = millis();
}

void AntifreezeWrapper::start_destratify_() {
  ESP_LOGI(TAG, "Destratify: fan on");
  this->set_control_(Control::DESTRATIFY);
  Command cmd;
  cmd.mode = climate::CLIMATE_MODE_FAN_ONLY;
  cmd.fan_mode = climate::CLIMATE_FAN_MEDIUM;
  this->send_(cmd);
  this->last_retry_ms_ = millis();
}

void AntifreezeWrapper::stop_(Control stopping) {
  ESP_LOGI(TAG, "%s: turning the unit off", control_name(this->control_));
  this->set_control_(stopping);
  Command cmd;
  cmd.mode = climate::CLIMATE_MODE_OFF;
  this->send_(cmd);
  this->last_retry_ms_ = millis();
}

void AntifreezeWrapper::hand_back_(const char *why) {
  ESP_LOGI(TAG, "%s: the unit is yours", why);
  this->taken_over_ = true;
  this->taken_over_ms_ = millis();
  this->deferred_ = Command();
  this->set_control_(Control::NORMAL);
}

void AntifreezeWrapper::set_control_(Control c) {
  if (c == this->control_)
    return;
  ESP_LOGD(TAG, "Control: %s -> %s", control_name(this->control_), control_name(c));
  this->control_ = c;
  this->af_state_->publish_state(c == Control::ANTIFREEZE || c == Control::ANTIFREEZE_STOPPING);
  this->destrat_state_->publish_state(c == Control::DESTRATIFY || c == Control::DESTRATIFY_STOPPING);
  this->publish_from_ac_();
}

// ---- sending commands to the unit ----

void AntifreezeWrapper::send_(const Command &cmd, bool is_resend) {
  if (!is_resend)
    this->resends_ = 0;
  this->pending_.merge(cmd);
  this->has_pending_ = true;
  uint32_t since = millis() - this->last_send_ms_;
  if (!this->sent_once_ || since >= COMMAND_GAP_MS) {
    this->flush_();
  } else {
    this->set_timeout("flush", COMMAND_GAP_MS - since, [this]() { this->flush_(); });
  }
}

void AntifreezeWrapper::flush_() {
  if (!this->has_pending_)
    return;
  Command cmd = this->pending_;
  this->pending_ = Command();
  this->has_pending_ = false;

  auto call = this->ac_->make_call();
  if (cmd.mode.has_value())
    call.set_mode(*cmd.mode);
  if (cmd.target.has_value())
    call.set_target_temperature(*cmd.target);
  if (cmd.fan_mode.has_value())
    call.set_fan_mode(*cmd.fan_mode);
  else if (!cmd.custom_fan_mode.empty())
    call.set_fan_mode(cmd.custom_fan_mode.c_str(), cmd.custom_fan_mode.size());
  if (cmd.swing_mode.has_value())
    call.set_swing_mode(*cmd.swing_mode);
  if (cmd.preset.has_value())
    call.set_preset(*cmd.preset);
  else if (!cmd.custom_preset.empty())
    call.set_preset(cmd.custom_preset.c_str(), cmd.custom_preset.size());
  call.perform();
  this->last_send_ms_ = millis();
  this->sent_once_ = true;

  // check in 15 s that the unit took the mode and setpoint
  if (cmd.mode.has_value())
    this->expected_mode_ = cmd.mode;
  if (cmd.target.has_value())
    this->expected_target_ = cmd.target;
  this->verifying_ = this->expected_mode_.has_value() || this->expected_target_.has_value();
  if (this->verifying_)
    this->set_timeout("verify", VERIFY_DELAY_MS, [this]() { this->verify_(); });
}

void AntifreezeWrapper::verify_() {
  auto mode = this->ac_->mode;
  Command again;
  if (this->expected_mode_.has_value() && mode != *this->expected_mode_) {
    again.mode = this->expected_mode_;
    again.target = this->expected_target_;  // it may not have taken either
  }
  // the unit has no setpoint in fan mode, and keeps its own while off
  bool has_setpoint = mode != climate::CLIMATE_MODE_OFF && mode != climate::CLIMATE_MODE_FAN_ONLY;
  if (this->expected_target_.has_value() && has_setpoint &&
      std::fabs(this->ac_->target_temperature - *this->expected_target_) > SETPOINT_TOLERANCE)
    again.target = this->expected_target_;

  if (again.empty()) {
    if (this->control_ == Control::ANTIFREEZE && this->expected_target_.has_value() &&
        std::fabs(*this->expected_target_ - this->heat_floor_) < SETPOINT_TOLERANCE && has_setpoint)
      this->af_floor_confirmed_ = true;
  } else if (this->resends_ < MAX_RESENDS) {
    this->resends_++;
    ESP_LOGW(TAG, "Unit didn't take the command (it's in %s at %.1f °C; asked for %s at %.1f °C), resending (%u of %u)",
             mode_name(mode), this->ac_->target_temperature,
             this->expected_mode_.has_value() ? mode_name(*this->expected_mode_) : "-",
             this->expected_target_.has_value() ? *this->expected_target_ : NAN, this->resends_, MAX_RESENDS);
    this->send_(again, true);
    return;
  } else {
    ESP_LOGE(TAG, "Unit still hasn't taken the command after %u resends; giving up", MAX_RESENDS);
  }
  this->expected_mode_.reset();
  this->expected_target_.reset();
  this->verifying_ = false;
  this->defer("tick_now", [this]() { this->tick_(); });
}

void AntifreezeWrapper::retry_(const Command &cmd) {
  uint32_t now = millis();
  if (now - this->last_retry_ms_ < RETRY_MS)
    return;
  this->last_retry_ms_ = now;
  ESP_LOGD(TAG, "%s: sending %s again", control_name(this->control_), mode_name(*cmd.mode));
  this->send_(cmd);
}

// ---- state shown to Home Assistant ----

void AntifreezeWrapper::publish_from_ac_() {
  if (!this->booted_)
    return;  // until it's known whether anti-freeze or destratify is running the unit
  this->current_temperature = this->ac_->current_temperature;
  if (this->masked_()) {
    // keep showing the setpoint, fan etc. from before the run
    this->mode = climate::CLIMATE_MODE_OFF;
    this->action = climate::CLIMATE_ACTION_OFF;
  } else {
    this->mode = this->ac_->mode;
    this->action = this->ac_->action;
    this->target_temperature = this->ac_->target_temperature;
    if (this->ac_->fan_mode.has_value())
      this->set_fan_mode_(*this->ac_->fan_mode);
    else if (this->ac_->has_custom_fan_mode())
      this->set_custom_fan_mode_(this->ac_->get_custom_fan_mode());
    this->swing_mode = this->ac_->swing_mode;
    if (this->ac_->preset.has_value())
      this->set_preset_(*this->ac_->preset);
    else if (this->ac_->has_custom_preset())
      this->set_custom_preset_(this->ac_->get_custom_preset());
  }
  this->publish_state();
}

bool AntifreezeWrapper::at_heat_floor_() const {
  return std::fabs(this->ac_->target_temperature - this->heat_floor_) < SETPOINT_TOLERANCE;
}

bool AntifreezeWrapper::fan_stopped_() const { return this->fan_speed_ == nullptr || !(this->fan_speed_->state > 0); }

bool AntifreezeWrapper::compressor_stopped_() const {
  return this->inverter_power_ == nullptr || !(this->inverter_power_->state > 0);
}

}  // namespace esphome::antifreeze_wrapper
