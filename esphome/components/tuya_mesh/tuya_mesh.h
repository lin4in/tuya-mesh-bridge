#pragma once

#include <array>
#include <cstdint>
#include <string>

#include "esphome/components/light/light_output.h"
#include "esphome/components/light/light_state.h"
#include "esphome/components/text_sensor/text_sensor.h"
#include "esphome/core/component.h"
#include "esphome/core/preferences.h"

#include "slot_table.h"
#include "tuya_mesh_core.h"

#ifdef USE_TUYA_MESH_WEB
#include <vector>

#include "esphome/core/helpers.h"
#include "web_logic.h"
#endif

namespace esphome::tuya_mesh {

class TuyaMeshHub;

class TuyaMeshLight : public light::LightOutput {
 public:
  void set_hub(TuyaMeshHub *hub) { this->hub_ = hub; }
  void set_slot(uint8_t slot) { this->slot_ = slot; }
  void set_kelvin_range(uint16_t warm, uint16_t cold) {
    this->warm_k_ = warm;
    this->cold_k_ = cold;
  }
  uint8_t get_slot() const { return this->slot_; }
  uint16_t warm_k() const { return this->warm_k_; }
  uint16_t cold_k() const { return this->cold_k_; }

  light::LightTraits get_traits() override;
  void setup_state(light::LightState *state) override { this->state_ = state; }
  void write_state(light::LightState *state) override;

  /* Called on the main loop. -1 = not reported. */
  void apply_mesh_state(int on, int lightness, int kelvin);

#ifdef USE_TUYA_MESH_WEB
  /* On/off from the web page, through the light entity so that Sprut.Hub sees the change. */
  void web_set(bool on);
  /* The entity's state (what "blink" goes back to). False before the entity is set up. */
  bool web_values(bool &on, float &brightness, float &kelvin) const;
#endif

 protected:
  TuyaMeshHub *hub_{nullptr};
  light::LightState *state_{nullptr};
  uint8_t slot_{0};
  uint16_t warm_k_{2700};
  uint16_t cold_k_{6500};
  bool first_write_done_{false};
};

enum class LedMode : uint8_t { OFF, WAITING, BUSY, OK, FAIL };

class TuyaMeshHub : public Component {
 public:
  void setup() override;
  void dump_config() override;
  float get_setup_priority() const override { return setup_priority::BLUETOOTH; }

  void register_light(uint8_t slot, TuyaMeshLight *light);
  void set_status_sensor(text_sensor::TextSensor *s) { this->status_sensor_ = s; }
  void set_unprov_sensor(text_sensor::TextSensor *s) { this->unprov_sensor_ = s; }
  void set_slots_sensor(text_sensor::TextSensor *s) { this->slots_sensor_ = s; }
  void set_led(light::LightState *led) { this->led_ = led; }
  void set_led_brightness(float b) { this->led_brightness_ = b; }

  /* Callable from YAML lambdas. */
  void provision(const std::string &text);
  void cancel_provisioning();
  void forget_slot(uint8_t slot);
  /* "N=ADDR [MAC]" assign (moves the lamp if ADDR is in another slot), "free N" forget (the lamp stays paired, undo
   * with N=ADDR), "reset N" reset the lamp over the mesh and forget it, "swap A B" exchange two slots (one may be
   * free). Several commands separated by ';'. */
  void slot_command(const std::string &text);

  /* Called by TuyaMeshLight::write_state. */
  /* onoff_only: Generic OnOff Set alone, no Lightness / CTL steps (used by "blink"). */
  void send(uint8_t slot, bool on, float brightness, float kelvin, bool onoff_only = false);

#ifdef USE_TUYA_MESH_WEB
  /* For the web page (web_hub.cpp); all on the main loop. Open = the page asked for the state in the last 10 s. */
  void web_set_open(bool open);
  void web_tick(uint32_t now_ms);  // lamp queries while the page is open; "blink" steps always
  void web_action(uint32_t id, const weblogic::Request &r);
  void web_snapshot(weblogic::Snapshot &out, uint32_t now_ms);
#endif

 protected:
  static void event_cb_(tmesh_event_t ev, uint16_t addr, uint8_t caps, const char *text, void *ctx);
  static void state_cb_(uint16_t addr, int on, int lightness, int kelvin, void *ctx);
  void on_node_ready_(uint16_t addr, uint8_t caps);
  void save_();
  void publish_status_(const std::string &s);
  void led_set_(LedMode mode);
  void led_on_status_(const std::string &s);
  int slot_for_addr_(uint16_t addr) const;
  int slot_for_mac_(const uint8_t mac[6]) const;
  bool slot_command_one_(const std::string &cmd, std::string &result);
  void assign_slot_(uint8_t slot, uint16_t addr, const uint8_t *mac, std::string &result);
  void fill_macs_from_nodes_();
  void save_macs_();
  void publish_slots_();

  ESPPreferenceObject pref_;
  ESPPreferenceObject pref_macs_;
  SlotTable table_{};
  SlotMacs macs_{};
  text_sensor::TextSensor *slots_sensor_{nullptr};
  std::array<TuyaMeshLight *, MAX_SLOTS> lights_{};
  text_sensor::TextSensor *status_sensor_{nullptr};
  text_sensor::TextSensor *unprov_sensor_{nullptr};
  bool ready_{false};
  light::LightState *led_{nullptr};
  float led_brightness_{0.08f};
  LedMode led_mode_{LedMode::OFF};
  bool prov_done_{false};  // "provisioned unicast" seen in this window: later link-close codes are normal

#ifdef USE_TUYA_MESH_WEB
  static void observer_cb_(const tmesh_observation_t *o, void *ctx);  // Bluetooth task
  void web_status_(const std::string &s);
  void web_result_(uint32_t id, bool ok, const std::string &text);
  void blink_step_(const weblogic::Blinker::Step &st);

  bool web_open_{false};
  weblogic::LinkTracker links_;
  weblogic::FoundList found_;  // written on the Bluetooth task: under found_lock_
  Mutex found_lock_;
  weblogic::Blinker blinker_;
  std::vector<weblogic::StepView> steps_;      // status lines since the page was opened, last 20
  std::vector<weblogic::ResultView> results_;  // outcomes of page actions, last 8
  uint32_t step_id_{0};
  std::string last_status_;
  uint32_t cmd_ms_[MAX_SLOTS]{};  // last command to each slot: no state query right after it
  uint16_t cmd_seen_{0};          // bit per slot: cmd_ms_ is set
  bool job_shown_{false}, job_cancelled_{false};
#endif
};

}  // namespace esphome::tuya_mesh
