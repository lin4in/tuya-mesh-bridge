#include "tuya_mesh.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

#include "esp_err.h"
#include "esp_random.h"
#include "esphome/core/hal.h"
#include "esphome/core/helpers.h"
#include "esphome/core/log.h"

namespace esphome::tuya_mesh {

static const char *const TAG = "tuya_mesh";
static constexpr uint32_t TABLE_MAGIC = 0x544D5348;  // "TMSH"
static constexpr uint32_t MACS_MAGIC = 0x544D4D43;   // "TMMC"
static constexpr uint8_t DEFAULT_CAPS = TMESH_CAP_ONOFF | TMESH_CAP_LIGHTNESS | TMESH_CAP_CTL;

static bool mac_zero(const uint8_t m[6]) {
  for (int i = 0; i < 6; i++)
    if (m[i] != 0) return false;
  return true;
}

// "AA:BB:CC:DD:EE:FF" -> mac; false if it is not a MAC.
static bool parse_mac(const std::string &s, uint8_t mac[6]) {
  unsigned m[6];
  char tail;
  if (sscanf(s.c_str(), "%x:%x:%x:%x:%x:%x%c", &m[0], &m[1], &m[2], &m[3], &m[4], &m[5], &tail) != 6) return false;
  for (int i = 0; i < 6; i++) {
    if (m[i] > 0xFF) return false;
    mac[i] = static_cast<uint8_t>(m[i]);
  }
  return true;
}
static constexpr uint32_t PROVISION_WINDOW_MS = 120000;
static constexpr float LED_RESULT_BRIGHTNESS = 0.9f;  // green (ready) and red (failed) flashes
static constexpr uint32_t LED_RESULT_MS = 4000;

/* ------------------------------------------------------------------ light */
light::LightTraits TuyaMeshLight::get_traits() {
  auto traits = light::LightTraits();
  traits.set_supported_color_modes({light::ColorMode::COLOR_TEMPERATURE});
  traits.set_min_mireds(1000000.0f / this->cold_k_);
  traits.set_max_mireds(1000000.0f / this->warm_k_);
  return traits;
}

void TuyaMeshLight::write_state(light::LightState *state) {
  // LightState emits one restore/default write at startup. The real lamp is
  // authoritative, so never change a physical light on an ESP32 reboot.
  if (!this->first_write_done_) {
    this->first_write_done_ = true;
    return;
  }
  const bool on = state->current_values.is_on();
  const float brightness = state->current_values.get_brightness();
  float kelvin = state->current_values.get_color_temperature_kelvin();
  if (!std::isfinite(kelvin) || kelvin <= 0.0f)
    kelvin = (this->warm_k_ + this->cold_k_) / 2.0f;
  this->hub_->send(this->slot_, on, brightness, kelvin);
}

void TuyaMeshLight::apply_mesh_state(int on, int lightness, int kelvin) {
  if (this->state_ == nullptr) return;
  if (on >= 0) {
    this->state_->current_values.set_state(on != 0);
    this->state_->remote_values.set_state(on != 0);
  }
  if (lightness > 0) {
    const float b = static_cast<float>(lightness) / 65535.0f;
    this->state_->current_values.set_brightness(b);
    this->state_->remote_values.set_brightness(b);
  }
  if (kelvin >= 800 && kelvin <= 20000) {
    const float mireds = 1000000.0f / static_cast<float>(kelvin);
    this->state_->current_values.set_color_mode(light::ColorMode::COLOR_TEMPERATURE);
    this->state_->remote_values.set_color_mode(light::ColorMode::COLOR_TEMPERATURE);
    this->state_->current_values.set_color_temperature(mireds);
    this->state_->remote_values.set_color_temperature(mireds);
  }
  this->state_->publish_state();
}

/* -------------------------------------------------------------------- hub */
/* Status LED: off when idle; slow blue pulse = waiting for the light in the provisioning window;
 * fast blue pulse = provisioning/configuring; green 4 s = light ready; red 4 s = failed/expired (both at 90% brightness).
 * Effects "Waiting" and "Busy" are defined on the LED light in the YAML. */
void TuyaMeshHub::led_set_(LedMode mode) {
  if (this->led_ == nullptr) return;
  static const char *const NAMES[] = {"OFF", "WAITING", "BUSY", "OK", "FAIL"};
  ESP_LOGD(TAG, "LED -> %s", NAMES[static_cast<int>(mode)]);
  this->led_mode_ = mode;
  this->cancel_timeout("led");
  if (mode == LedMode::OFF) {
    this->led_->turn_off().perform();  // stops any running effect, same as light.turn_off in YAML
    return;
  }
  const bool blue = (mode == LedMode::WAITING || mode == LedMode::BUSY);
  auto call = this->led_->make_call();
  call.set_state(true);
  call.set_color_mode(light::ColorMode::RGB);
  call.set_rgb(mode == LedMode::FAIL ? 1.0f : 0.0f, mode == LedMode::OK ? 1.0f : 0.0f, blue ? 1.0f : 0.0f);
  const bool result = (mode == LedMode::OK || mode == LedMode::FAIL);
  call.set_brightness(result ? LED_RESULT_BRIGHTNESS : this->led_brightness_);
  call.set_effect(mode == LedMode::WAITING ? "Waiting" : mode == LedMode::BUSY ? "Busy" : "None");
  call.perform();
  if (mode == LedMode::OK) this->set_timeout("led", LED_RESULT_MS, [this]() { this->led_set_(LedMode::OFF); });
  if (mode == LedMode::FAIL) this->set_timeout("led", LED_RESULT_MS, [this]() { this->led_set_(LedMode::OFF); });
  if (mode == LedMode::WAITING)
    this->set_timeout("led", 5 * 60 * 1000, [this]() { this->led_set_(LedMode::FAIL); });
  if (mode == LedMode::BUSY) this->set_timeout("led", 5 * 60 * 1000, [this]() { this->led_set_(LedMode::FAIL); });
}

void TuyaMeshHub::led_on_status_(const std::string &s) {
  auto has = [&s](const char *p) { return s.rfind(p, 0) == 0; };
  if (has("provisioned unicast")) this->prov_done_ = true;
  if (has("provisioning started") || has("provisioning link open") || has("provisioned unicast") ||
      has("composition") || has("config timeout") || has("proxy connected") || has("waiting for proxy") || has("resuming configuration")) {
    if (this->led_mode_ != LedMode::BUSY) this->led_set_(LedMode::BUSY);
  } else if (has("provisioning cancelled")) {
    this->led_set_(LedMode::OFF);
  } else if (has("provisioning queue finished") && s.find(" 0 skipped") == std::string::npos) {
    this->led_set_(LedMode::FAIL);
  } else if (has("configuration of") || s.find("went back to unprovisioned") != std::string::npos || has("bad MAC") || has("no free light slot") || has("provisioned but no free slot")) {
    this->led_set_(LedMode::FAIL);
  } else if (has("provisioning link closed reason=") && s != "provisioning link closed reason=0" &&
             !this->prov_done_ && this->led_mode_ != LedMode::OK) {
    this->led_set_(LedMode::FAIL);
  }
}

void TuyaMeshHub::setup() {
  this->led_set_(LedMode::OFF);
  this->pref_ = global_preferences->make_preference<SlotTable>(fnv1_hash("tuya_mesh_table"));
  if (!this->pref_.load(&this->table_) || this->table_.magic != TABLE_MAGIC) {
    ESP_LOGI(TAG, "no stored mesh table, creating a new AppKey");
    memset(&this->table_, 0, sizeof(this->table_));
    this->table_.magic = TABLE_MAGIC;
    esp_fill_random(this->table_.app_key, sizeof(this->table_.app_key));
    this->save_();
  }
  this->pref_macs_ = global_preferences->make_preference<SlotMacs>(fnv1_hash("tuya_mesh_macs"));
  if (!this->pref_macs_.load(&this->macs_) || this->macs_.magic != MACS_MAGIC) {
    memset(&this->macs_, 0, sizeof(this->macs_));
    this->macs_.magic = MACS_MAGIC;
  }

  for (size_t i = 0; i < MAX_SLOTS; i++)
    if (this->table_.addr[i] != 0) tmesh_core_mark_configured(this->table_.addr[i]);
  const int err = tmesh_core_init(this->table_.app_key, &TuyaMeshHub::event_cb_, &TuyaMeshHub::state_cb_, this);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "BLE Mesh init failed: %s", esp_err_to_name(err));
    this->mark_failed();
    return;
  }
  this->ready_ = true;

  // Ask every known node for its state once the mesh has settled.
  this->set_timeout("initial-query", 8000, [this]() {
    this->fill_macs_from_nodes_();
    this->publish_slots_();
    for (size_t i = 0; i < MAX_SLOTS; i++)
      if (this->table_.addr[i] != 0) tmesh_core_query(this->table_.addr[i], this->table_.caps[i]);
    // The CTL answer gives brightness and colour but not on/off (see light_client_cb): ask that separately, after the
    // CTL replies (one message per lamp at a time).
    this->set_timeout("initial-onoff", 3000, [this]() {
      for (size_t i = 0; i < MAX_SLOTS; i++)
        if (this->table_.addr[i] != 0 && (this->table_.caps[i] & TMESH_CAP_ONOFF))
          tmesh_core_query(this->table_.addr[i], TMESH_CAP_ONOFF);
    });
  });
}

// Slots whose lamp MAC is not stored yet take it from the provisioner's node table (lamps paired before the MAC
// store existed).
// A slot whose address is missing from the node table but whose MAC is known gets its node put back (the stack sends
// nothing to an address without an entry; 2026-11-28 three paired lamps had lost theirs).
void TuyaMeshHub::fill_macs_from_nodes_() {
  bool changed = false;
  for (size_t i = 0; i < MAX_SLOTS; i++) {
    uint8_t mac[6];
    if (this->table_.addr[i] == 0) continue;
    if (tmesh_core_node_mac(this->table_.addr[i], mac)) {
      if (mac_zero(this->macs_.mac[i])) {
        memcpy(this->macs_.mac[i], mac, 6);
        changed = true;
      }
    } else if (!mac_zero(this->macs_.mac[i])) {
      tmesh_core_restore_node(this->table_.addr[i], this->macs_.mac[i]);
    } else {
      ESP_LOGW(TAG, "slot %u: no node 0x%04X and no MAC, the lamp will not answer (use %u=0x%04X MAC)",
               (unsigned) (i + 1), this->table_.addr[i], (unsigned) (i + 1), this->table_.addr[i]);
    }
  }
  if (changed) this->save_macs_();
}

void TuyaMeshHub::save_macs_() { this->pref_macs_.save(&this->macs_); }

// "1=0x0005 6A:6A, 2=0x0025 32:6D, ...": occupied slots with the last two bytes of the lamp MAC.
void TuyaMeshHub::publish_slots_() {
  if (this->slots_sensor_ == nullptr) return;
  std::string s;
  for (size_t i = 0; i < MAX_SLOTS; i++) {
    if (this->table_.addr[i] == 0) continue;
    char buf[24];
    const uint8_t *m = this->macs_.mac[i];
    if (mac_zero(m))
      snprintf(buf, sizeof(buf), "%u=0x%04X", (unsigned) (i + 1), this->table_.addr[i]);
    else
      snprintf(buf, sizeof(buf), "%u=0x%04X %02X:%02X", (unsigned) (i + 1), this->table_.addr[i], m[4], m[5]);
    if (!s.empty()) s += ", ";
    s += buf;
  }
  this->slots_sensor_->publish_state(s.empty() ? "all free" : s);
}

int TuyaMeshHub::slot_for_mac_(const uint8_t mac[6]) const {
  for (size_t i = 0; i < MAX_SLOTS; i++)
    if (this->table_.addr[i] != 0 && memcmp(this->macs_.mac[i], mac, 6) == 0) return static_cast<int>(i);
  return -1;
}

void TuyaMeshHub::slot_command(const std::string &text) {
  if (!this->ready_) {
    this->publish_status_("slot command: mesh not ready");
    return;
  }
  std::string all;
  size_t pos = 0;
  while (pos <= text.size()) {
    size_t end = text.find(';', pos);
    if (end == std::string::npos) end = text.size();
    std::string cmd = text.substr(pos, end - pos);
    pos = end + 1;
    cmd.erase(0, cmd.find_first_not_of(" \t\r\n"));
    cmd.erase(cmd.find_last_not_of(" \t\r\n") + 1);
    if (cmd.empty()) continue;
    std::string result;
    this->slot_command_one_(cmd, result);
    ESP_LOGI(TAG, "slot command '%s': %s", cmd.c_str(), result.c_str());
    if (!all.empty()) all += "; ";
    all += result;
  }
  this->publish_slots_();
  this->publish_status_(all.empty() ? "slot command: empty" : all);
}

bool TuyaMeshHub::slot_command_one_(const std::string &cmd, std::string &result) {
  char word[8] = {0};
  unsigned slot = 0, addr = 0, other = 0;
  char buf[96];
  if (sscanf(cmd.c_str(), "%7s %u %u", word, &slot, &other) == 3 && strcmp(word, "swap") == 0) {
    const bool lights = slot >= 1 && slot <= MAX_SLOTS && other >= 1 && other <= MAX_SLOTS &&
                        this->lights_[slot - 1] != nullptr && this->lights_[other - 1] != nullptr;
    if (!lights || !swap_slots(this->table_, this->macs_, slot - 1, other - 1)) {
      snprintf(buf, sizeof(buf), "cannot swap slots %u and %u", slot, other);
      result = buf;
      return false;
    }
    this->save_();
    this->save_macs_();
    for (unsigned s : {slot, other})
      if (this->table_.addr[s - 1] != 0) tmesh_core_query(this->table_.addr[s - 1], this->table_.caps[s - 1]);
    snprintf(buf, sizeof(buf), "swapped slots %u and %u", slot, other);
    result = buf;
    return true;
  }
  if (sscanf(cmd.c_str(), "%7s %u", word, &slot) == 2 && (strcmp(word, "free") == 0 || strcmp(word, "reset") == 0)) {
    if (slot < 1 || slot > MAX_SLOTS || this->table_.addr[slot - 1] == 0) {
      snprintf(buf, sizeof(buf), "slot %u is already free", slot);
      result = buf;
      return false;
    }
    const uint16_t a = this->table_.addr[slot - 1];
    if (word[0] == 'r') {
      const int r = tmesh_core_node_reset(a);
      if (r == 1) {
        result = "another reset is running, try again in a few seconds";
        return false;
      }
      snprintf(buf, sizeof(buf), r == 0 ? "slot %u freed, resetting lamp 0x%04X"
                                        : "slot %u freed; no device key for 0x%04X: reset the lamp by hand",
               slot, a);
    } else {
      snprintf(buf, sizeof(buf), "slot %u freed (lamp 0x%04X stays paired; %u=0x%04X puts it back)", slot, a, slot, a);
    }
    this->forget_slot(static_cast<uint8_t>(slot));
    result = buf;
    return true;
  }
  // N=ADDR [MAC]
  const size_t eq = cmd.find('=');
  if (eq == std::string::npos || sscanf(cmd.substr(0, eq).c_str(), "%u", &slot) != 1) {
    result = "unknown command '" + cmd + "' (use N=ADDR [MAC], free N, reset N, swap A B)";
    return false;
  }
  std::string rest = cmd.substr(eq + 1);
  rest.erase(0, rest.find_first_not_of(" \t"));
  const size_t sp = rest.find_first_of(" \t");
  const std::string addr_s = rest.substr(0, sp);
  std::string mac_s = sp == std::string::npos ? "" : rest.substr(sp);
  mac_s.erase(0, mac_s.find_first_not_of(" \t"));
  char *endp = nullptr;
  addr = static_cast<unsigned>(strtoul(addr_s.c_str(), &endp, 16));  // "0x0025" or "25"
  uint8_t mac[6];
  const bool has_mac = !mac_s.empty();
  if (slot < 1 || slot > MAX_SLOTS || this->lights_[slot - 1] == nullptr) {
    snprintf(buf, sizeof(buf), "no light slot %u", slot);
    result = buf;
    return false;
  }
  if (endp == addr_s.c_str() || *endp != '\0' || addr < 0x0002 || addr > 0x7FFF) {
    result = "bad mesh address '" + addr_s + "'";
    return false;
  }
  if (has_mac && !parse_mac(mac_s, mac)) {
    result = "bad MAC '" + mac_s + "'";
    return false;
  }
  this->assign_slot_(static_cast<uint8_t>(slot), static_cast<uint16_t>(addr), has_mac ? mac : nullptr, result);
  return true;
}

void TuyaMeshHub::assign_slot_(uint8_t slot, uint16_t addr, const uint8_t *mac, std::string &result) {
  const size_t i = slot - 1;
  uint8_t caps = DEFAULT_CAPS;
  uint8_t m[6] = {0};
  char buf[96];
  std::string note;
  const int from = this->slot_for_addr_(addr);
  if (from >= 0 && static_cast<size_t>(from) != i) {  // the lamp moves from another slot
    caps = this->table_.caps[from];
    memcpy(m, this->macs_.mac[from], 6);
    this->table_.addr[from] = 0;
    this->table_.caps[from] = 0;
    memset(this->macs_.mac[from], 0, 6);
    snprintf(buf, sizeof(buf), ", moved from slot %d", from + 1);
    note += buf;
  } else if (from >= 0) {  // same slot: keep what is known
    caps = this->table_.caps[i];
    memcpy(m, this->macs_.mac[i], 6);
  }
  if (this->table_.addr[i] != 0 && this->table_.addr[i] != addr) {
    snprintf(buf, sizeof(buf), ", 0x%04X left without a slot", this->table_.addr[i]);
    note += buf;
  }
  if (mac != nullptr)
    memcpy(m, mac, 6);
  else if (mac_zero(m))
    tmesh_core_node_mac(addr, m);
  // The stack sends nothing to an address missing from its node table: put the lamp back (needs its MAC).
  uint8_t known[6];
  if (!tmesh_core_node_mac(addr, known)) {
    if (mac_zero(m)) {
      snprintf(buf, sizeof(buf), "; WARNING: board has no node 0x%04X, give the MAC: %u=0x%04X AA:BB:CC:DD:EE:FF", addr,
               (unsigned) slot, addr);
      note += buf;
    } else if (tmesh_core_restore_node(addr, m) != 0) {
      note += "; WARNING: could not put the node back, the lamp will not answer";
    } else {
      note += ", node restored";
    }
  }
  this->table_.addr[i] = addr;
  this->table_.caps[i] = caps;
  memcpy(this->macs_.mac[i], m, 6);
  this->save_();
  this->save_macs_();
  tmesh_core_mark_configured(addr);
  tmesh_core_query(addr, caps);
  snprintf(buf, sizeof(buf), "slot %u -> 0x%04X", (unsigned) slot, addr);
  result = buf + note;
}

void TuyaMeshHub::dump_config() {
  ESP_LOGCONFIG(TAG, "Tuya BLE Mesh bridge (SIG Mesh provisioner):");
  for (size_t i = 0; i < MAX_SLOTS; i++) {
    if (this->table_.addr[i] != 0)
      ESP_LOGCONFIG(TAG, "  slot %u -> 0x%04X caps=0x%02X", (unsigned) (i + 1), this->table_.addr[i],
                    this->table_.caps[i]);
  }
}

void TuyaMeshHub::register_light(uint8_t slot, TuyaMeshLight *light) {
  if (slot >= 1 && slot <= MAX_SLOTS) this->lights_[slot - 1] = light;
}

void TuyaMeshHub::save_() { this->pref_.save(&this->table_); }

void TuyaMeshHub::publish_status_(const std::string &s) {
  if (this->status_sensor_ != nullptr) this->status_sensor_->publish_state(s);
  this->led_on_status_(s);
#ifdef USE_TUYA_MESH_WEB
  this->web_status_(s);
#endif
}

int TuyaMeshHub::slot_for_addr_(uint16_t addr) const {
  for (size_t i = 0; i < MAX_SLOTS; i++)
    if (this->table_.addr[i] == addr) return static_cast<int>(i);
  return -1;
}

// Accepts one MAC or a list (separated by space, comma, semicolon or newline), up to 8: lamps are paired one after another.
void TuyaMeshHub::provision(const std::string &text) {
  uint8_t macs[8][6];
  int n = 0;
  bool bad = !this->ready_;
  size_t pos = 0;
  while (!bad && pos < text.size()) {
    while (pos < text.size() && !isxdigit(static_cast<unsigned char>(text[pos]))) pos++;
    if (pos >= text.size()) break;
    size_t end = pos;
    while (end < text.size() && (isxdigit(static_cast<unsigned char>(text[end])) || text[end] == ':')) end++;
    unsigned m[6];
    const std::string tok = text.substr(pos, end - pos);
    if (n >= 8 || sscanf(tok.c_str(), "%x:%x:%x:%x:%x:%x", &m[0], &m[1], &m[2], &m[3], &m[4], &m[5]) != 6) {
      bad = true;
      break;
    }
    for (int i = 0; i < 6; i++) macs[n][i] = static_cast<uint8_t>(m[i]);
    n++;
    pos = end;
  }
  if (bad || n == 0) {
    this->publish_status_("bad MAC or mesh not ready");
    return;
  }
  // Lamps already in a slot are left out (their MACs may still be in the field from the last pairing).
  {
    int k = 0;
    std::string skipped;
    for (int j = 0; j < n; j++) {
      const int s = this->slot_for_mac_(macs[j]);
      if (s >= 0) {
        char buf[40];
        snprintf(buf, sizeof(buf), "%s%02X:%02X in slot %d", skipped.empty() ? "" : ", ", macs[j][4], macs[j][5], s + 1);
        skipped += buf;
        continue;
      }
      if (k != j) memcpy(macs[k], macs[j], 6);
      k++;
    }
    if (!skipped.empty()) ESP_LOGI(TAG, "provisioning: already paired, skipped: %s", skipped.c_str());
    if (k == 0) {
      this->publish_status_("nothing to pair: already paired (" + skipped + ")");
      return;
    }
    n = k;
  }
  // Refuse to start if there are not enough free slots: a provisioned light would be unusable.
  int free_slots = 0;
  for (size_t i = 0; i < MAX_SLOTS; i++)
    if (this->table_.addr[i] == 0 && this->lights_[i] != nullptr) free_slots++;
  if (free_slots < n) {
    this->publish_status_("no free light slot");
    return;
  }
  this->prov_done_ = false;
  const int r = tmesh_core_provision_list(macs, n, PROVISION_WINDOW_MS);
  if (r == 1) {
    ESP_LOGW(TAG, "provisioning is already running, button press ignored (use Cancel to stop it)");
    return;
  }
  if (r != 0) return;  // nothing left to pair (the core reported it)
  this->led_set_(LedMode::WAITING);
}

void TuyaMeshHub::cancel_provisioning() {
  tmesh_core_cancel();
  this->led_set_(LedMode::OFF);
}

void TuyaMeshHub::forget_slot(uint8_t slot) {
  if (slot < 1 || slot > MAX_SLOTS) return;
  this->table_.addr[slot - 1] = 0;
  this->table_.caps[slot - 1] = 0;
  memset(this->macs_.mac[slot - 1], 0, 6);
  this->save_();
  this->save_macs_();
  this->publish_slots_();
  ESP_LOGI(TAG, "slot %u forgotten (the physical light keeps its mesh keys until reset)", slot);
}

void TuyaMeshHub::send(uint8_t slot, bool on, float brightness, float kelvin, bool onoff_only) {
  if (!this->ready_ || slot < 1 || slot > MAX_SLOTS) return;
  const uint16_t addr = this->table_.addr[slot - 1];
  if (addr == 0) {
    ESP_LOGW(TAG, "slot %u has no light assigned, command ignored", slot);
    return;
  }
  const uint16_t lightness = static_cast<uint16_t>(std::lround(std::clamp(brightness, 0.0f, 1.0f) * 65535.0f));
  // The light's warm..cold kelvin scale maps linearly onto the lamp's CTL Temperature Range: the Tuya lamps spread
  // that range over their own warm..cold white (6499 sent as is gave neutral white, 20000 is their coldest).
  uint16_t lo, hi;
  tmesh_core_ctl_range(addr, &lo, &hi);
  const TuyaMeshLight *light = this->lights_[slot - 1];
  const float warm = light != nullptr ? light->warm_k() : 2700.0f, cold = light != nullptr ? light->cold_k() : 6500.0f;
  const float f = (std::clamp(kelvin, warm, cold) - warm) / (cold - warm);
  const uint16_t k = static_cast<uint16_t>(std::lround(lo + f * (hi - lo)));
  ESP_LOGD(TAG, "slot %u: %.0f K -> CTL %u (range %u..%u)", slot, kelvin, k, lo, hi);
  const uint8_t caps = this->table_.caps[slot - 1];
  tmesh_core_set(addr, onoff_only && (caps & TMESH_CAP_ONOFF) ? TMESH_CAP_ONOFF : caps, on, lightness, k);
#ifdef USE_TUYA_MESH_WEB
  this->cmd_ms_[slot - 1] = millis();
  this->cmd_seen_ |= 1u << (slot - 1);
#endif
}

void TuyaMeshHub::on_node_ready_(uint16_t addr, uint8_t caps) {
  int idx = this->slot_for_addr_(addr);
  if (idx < 0) {
    for (size_t i = 0; i < MAX_SLOTS; i++) {
      if (this->table_.addr[i] == 0 && this->lights_[i] != nullptr) {
        idx = static_cast<int>(i);
        break;
      }
    }
  }
  if (idx < 0) {
    this->publish_status_("provisioned but no free slot");
    return;
  }
  this->table_.addr[idx] = addr;
  this->table_.caps[idx] = caps;
  uint8_t mac[6] = {0};
  tmesh_core_node_mac(addr, mac);
  memcpy(this->macs_.mac[idx], mac, 6);
#ifdef USE_TUYA_MESH_WEB
  {  // its last pairing-mode advert must not make it look like a lamp that dropped its pairing
    LockGuard g(this->found_lock_);
    this->found_.forget(mac);
  }
#endif
  this->save_();
  this->save_macs_();
  this->publish_slots_();
  char buf[64];
  snprintf(buf, sizeof(buf), "light %d -> mesh 0x%04X ready", idx + 1, addr);
  this->publish_status_(buf);
  this->led_set_(LedMode::OK);
  tmesh_core_query(addr, caps);
}

// The callbacks below run on the Bluetooth task: move all ESPHome work to the main loop.
void TuyaMeshHub::event_cb_(tmesh_event_t ev, uint16_t addr, uint8_t caps, const char *text, void *ctx) {
  auto *self = static_cast<TuyaMeshHub *>(ctx);
  std::string t(text != nullptr ? text : "");
  // Unnamed defer: a named one replaces a pending call with the same name and would drop events.
  self->defer([self, ev, addr, caps, t]() {
    switch (ev) {
      case TMESH_EV_STATUS: self->publish_status_(t); break;
      case TMESH_EV_UNPROV:
        if (self->unprov_sensor_ != nullptr) self->unprov_sensor_->publish_state(t);
        break;
      case TMESH_EV_NODE_READY: self->on_node_ready_(addr, caps); break;
      case TMESH_EV_NODE_REMOVED: {
        int idx = self->slot_for_addr_(addr);
        if (idx >= 0) self->forget_slot(static_cast<uint8_t>(idx + 1));
        break;
      }
    }
  });
}

void TuyaMeshHub::state_cb_(uint16_t addr, int on, int lightness, int kelvin, void *ctx) {
  auto *self = static_cast<TuyaMeshHub *>(ctx);
  self->defer([self, addr, on, lightness, kelvin]() {
    const int idx = self->slot_for_addr_(addr);
    if (idx < 0 || self->lights_[idx] == nullptr) return;
#ifdef USE_TUYA_MESH_WEB
    // "Blink" from the web page: the lamp's replies to the blink steps must not reach Sprut.Hub (see Blinker).
    if (self->blinker_.holds_reports(static_cast<uint8_t>(idx + 1), millis())) return;
#endif
    TuyaMeshLight *light = self->lights_[idx];
    int k = kelvin;  // CTL temperature from the lamp -> the light's kelvin scale (see send())
    uint16_t lo, hi;
    tmesh_core_ctl_range(addr, &lo, &hi);
    if (k >= lo && k <= hi) {
      const float f = static_cast<float>(k - lo) / static_cast<float>(hi - lo);
      k = static_cast<int>(std::lround(light->warm_k() + f * (light->cold_k() - light->warm_k())));
    } else {
      k = -1;
    }
    light->apply_mesh_state(on, lightness, k);
  });
}

}  // namespace esphome::tuya_mesh
