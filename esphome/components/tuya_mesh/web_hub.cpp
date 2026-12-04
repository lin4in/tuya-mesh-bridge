/* The hub's side of the web page (tuya_mesh "web:" option): lamp queries while the page is open, page actions,
 * "blink" and the state snapshot. Everything here runs on the ESPHome main loop, except observer_cb_. */
#include "tuya_mesh.h"

#ifdef USE_TUYA_MESH_WEB

#include <cmath>
#include <cstdio>
#include <cstring>

#include "esphome/core/application.h"
#include "esphome/core/hal.h"
#include "esphome/core/log.h"
#include "esphome/core/version.h"

namespace esphome::tuya_mesh {

static const char *const TAG = "tuya_mesh.web";
static constexpr size_t STEPS_KEPT = 20;
static constexpr size_t RESULTS_KEPT = 8;
static constexpr uint32_t QUIET_AFTER_CMD_MS = 3000;  // a query right after a command would be refused as busy

using weblogic::Act;
using weblogic::Blinker;

static bool no_mac(const uint8_t m[6]) {
  static const uint8_t zero[6] = {0};
  return memcmp(m, zero, 6) == 0;
}

/* ------------------------------------------------------------------ light */
void TuyaMeshLight::web_set(bool on) {
  if (this->state_ == nullptr) return;
  auto call = this->state_->make_call();
  call.set_state(on);
  call.perform();
}

bool TuyaMeshLight::web_values(bool &on, float &brightness, float &kelvin) const {
  if (this->state_ == nullptr) return false;
  const auto &v = this->state_->remote_values;
  on = v.is_on();
  brightness = v.get_brightness();
  kelvin = v.get_color_temperature_kelvin();
  if (!std::isfinite(kelvin) || kelvin <= 0.0f) kelvin = (this->warm_k_ + this->cold_k_) / 2.0f;
  return true;
}

/* -------------------------------------------------------------------- hub */
void TuyaMeshHub::web_set_open(bool open) {
  if (open == this->web_open_) return;
  this->web_open_ = open;
  this->links_.reset();
  {
    LockGuard g(this->found_lock_);
    this->found_.clear();
  }
  this->steps_.clear();
  this->results_.clear();
  this->job_shown_ = this->job_cancelled_ = false;
  // Nothing is observed or polled while nobody looks (spec: no load on the radio with the page closed).
  tmesh_core_set_observer(open ? &TuyaMeshHub::observer_cb_ : nullptr, this);
  ESP_LOGI(TAG, "web page %s", open ? "opened: polling the lamps" : "closed: polling stopped");
}

void TuyaMeshHub::observer_cb_(const tmesh_observation_t *o, void *ctx) {
  auto *self = static_cast<TuyaMeshHub *>(ctx);
  const uint32_t now = millis();
  if (o->kind == TMESH_OBS_FOUND) {  // several a second per lamp in pairing mode: no defer for each
    LockGuard g(self->found_lock_);
    self->found_.seen(o->mac, o->rssi, now);
    return;
  }
  const tmesh_obs_t kind = o->kind;
  const uint16_t addr = o->addr;
  const bool deaf = o->radio_deaf;
  self->defer([self, kind, addr, deaf, now]() {
    if (!self->web_open_) return;
    if (kind == TMESH_OBS_ANSWER) self->links_.on_answer(addr, now);
    else self->links_.on_timeout(addr, now, deaf);
  });
}

void TuyaMeshHub::web_status_(const std::string &s) {
  this->last_status_ = s;
  if (s.rfind("provisioning cancelled", 0) == 0) this->job_cancelled_ = true;
  if (!this->web_open_) return;
  this->steps_.push_back({++this->step_id_, s});
  if (this->steps_.size() > STEPS_KEPT) this->steps_.erase(this->steps_.begin());
}

void TuyaMeshHub::web_result_(uint32_t id, bool ok, const std::string &text) {
  ESP_LOGI(TAG, "action %u: %s%s", (unsigned) id, ok ? "" : "refused: ", text.c_str());
  this->results_.push_back({id, ok, text});
  if (this->results_.size() > RESULTS_KEPT) this->results_.erase(this->results_.begin());
}

void TuyaMeshHub::blink_step_(const Blinker::Step &st) {
  TuyaMeshLight *light = this->lights_[st.slot - 1];
  bool on = false;
  float brightness = 1.0f, kelvin = 4000.0f;
  if (light == nullptr || !light->web_values(on, brightness, kelvin)) return;
  if (brightness <= 0.0f) brightness = 1.0f;
  // Straight to the lamp, not through the entity: Sprut.Hub keeps the light's own state. RESTORE sends that state
  // as it is now, so a command from Sprut.Hub during the blink wins.
  // The on/off steps are OnOff Set alone: 2026-12-04 a CTL Temperature Set of the last "on" step went unanswered,
  // reached the lamp after RESTORE's "off" and switched it back on (Tuya lamps turn on with it).
  if (st.kind == Blinker::Step::RESTORE) this->send(st.slot, on, brightness, kelvin);
  else this->send(st.slot, st.kind == Blinker::Step::ON, brightness, kelvin, true);
}

void TuyaMeshHub::web_tick(uint32_t now_ms) {
  Blinker::Step st;
  while (this->blinker_.poll(now_ms, st)) this->blink_step_(st);
  if (!this->web_open_ || !this->ready_) return;
  tmesh_progress_t p;
  tmesh_core_progress(&p);
  if (p.active) this->job_shown_ = true;
  uint32_t blocked = 0;
  for (size_t i = 0; i < MAX_SLOTS; i++) {
    const uint16_t addr = this->table_.addr[i];
    this->links_.set_slot(i, addr);
    if (addr == 0) continue;
    uint8_t mac[6];
    const bool quiet = (this->cmd_seen_ & (1u << i)) && weblogic::within(now_ms, this->cmd_ms_[i], QUIET_AFTER_CMD_MS);
    if (!tmesh_core_node_mac(addr, mac) || tmesh_core_cmd_busy(addr) || quiet || this->blinker_.active(i + 1))
      blocked |= 1u << i;
  }
  if (p.active) return;  // pairing needs the radio: nothing else goes out
  const int i = this->links_.next_due(now_ms, blocked);
  if (i < 0) return;
  // Counted as sent even if the stack refuses it (busy): no timeout follows then, so it is not a miss, and the
  // one-a-second pace holds.
  // OnOff Get: its answer is the lamp's real on/off (a CTL Get answer carries the last lightness also when off).
  tmesh_core_query(this->table_.addr[i], this->table_.caps[i] & TMESH_CAP_ONOFF ? TMESH_CAP_ONOFF : this->table_.caps[i]);
  this->links_.on_sent(static_cast<size_t>(i), now_ms);
}

void TuyaMeshHub::web_action(uint32_t id, const weblogic::Request &r) {
  if (!this->ready_) {
    this->web_result_(id, false, "the mesh is not ready");
    return;
  }
  tmesh_progress_t p;
  tmesh_core_progress(&p);
  bool advertising = false;  // the lamp in r.slot is in pairing mode again (it dropped its pairing)
  if (r.slot >= 1 && r.slot <= MAX_SLOTS && !no_mac(this->macs_.mac[r.slot - 1])) {
    LockGuard g(this->found_lock_);
    advertising = this->found_.contains(this->macs_.mac[r.slot - 1], millis());
  }
  const char *why = weblogic::refuse_reason(r, this->table_.addr, p.active, advertising);
  if (why != nullptr) {
    this->web_result_(id, false, why);
    return;
  }
  char buf[96];
  std::string text;
  bool ok = true, slots_changed = false;
  switch (r.act) {
    case Act::PROVISION:
      this->provision(r.macs);
      tmesh_core_progress(&p);
      ok = p.active;
      if (ok) {
        this->job_shown_ = true;
        this->job_cancelled_ = false;
      }
      text = ok ? "pairing started" : "pairing did not start: see the status line";
      break;
    case Act::CANCEL:
      ok = p.active;
      this->cancel_provisioning();
      text = ok ? "pairing cancelled" : "pairing was not running";
      break;
    case Act::ASSIGN:
      if (this->lights_[r.slot - 1] == nullptr) {  // as the "N=ADDR" slot command checks
        ok = false;
        text = "no light entity for this slot";
        break;
      }
      this->assign_slot_(r.slot, r.addr, r.has_mac ? r.mac : nullptr, text);
      slots_changed = true;
      break;
    case Act::MOVE:
      snprintf(buf, sizeof(buf), "swap %u %u", (unsigned) r.slot, (unsigned) r.to);
      ok = this->slot_command_one_(buf, text);
      slots_changed = ok;
      break;
    case Act::FREE:
    case Act::RESET:
      snprintf(buf, sizeof(buf), "%s %u", r.act == Act::FREE ? "free" : "reset", (unsigned) r.slot);
      ok = this->slot_command_one_(buf, text);
      slots_changed = ok;
      break;
    case Act::FORGET: {
      // The lamp dropped its pairing and asks to be paired again: free the slot, then delete its record (never the
      // record of a lamp that still has a slot, AGENTS.md).
      const uint16_t a = this->table_.addr[r.slot - 1];
      this->forget_slot(r.slot);
      const int e = tmesh_core_node_delete(a);
      snprintf(buf, sizeof(buf), "slot %u freed, record 0x%04X deleted (err=%d): pair the lamp again", (unsigned) r.slot,
               a, e);
      text = buf;
      slots_changed = true;
      break;
    }
    case Act::RESET_NODE: {
      const int e = tmesh_core_node_reset(r.addr);
      ok = e == 0;
      snprintf(buf, sizeof(buf),
               e == 0   ? "resetting lamp 0x%04X"
               : e == 1 ? "another reset is running (0x%04X): try again in a few seconds"
                        : "no device key for 0x%04X: reset the lamp by hand",
               r.addr);
      text = buf;
      break;
    }
    case Act::DELETE_NODE: {
      const int e = tmesh_core_node_delete(r.addr);
      ok = e == 0;
      snprintf(buf, sizeof(buf), "record 0x%04X deleted err=%d", r.addr, e);
      text = buf;
      break;
    }
    case Act::LIGHT:
      if (this->lights_[r.slot - 1] == nullptr) {
        ok = false;
        text = "no light entity for this slot";
        break;
      }
      this->lights_[r.slot - 1]->web_set(r.on);
      snprintf(buf, sizeof(buf), "Light %u: %s", (unsigned) r.slot, r.on ? "on" : "off");
      text = buf;
      break;
    case Act::BLINK:
      ok = this->blinker_.start(r.slot, millis());
      snprintf(buf, sizeof(buf), ok ? "Light %u blinks 3 times" : "Light %u is already blinking", (unsigned) r.slot);
      text = buf;
      break;
  }
  if (slots_changed) {
    this->publish_slots_();
    this->publish_status_(text);  // as a slot command from Sprut.Hub would
  }
  this->web_result_(id, ok, text);
}

void TuyaMeshHub::web_snapshot(weblogic::Snapshot &out, uint32_t now_ms) {
  out = weblogic::Snapshot{};
  out.ready = this->ready_;
  if (!out.ready) return;
#ifdef ESPHOME_PROJECT_VERSION
  out.version = ESPHOME_PROJECT_VERSION;
#endif
  char built[Application::BUILD_TIME_STR_SIZE];
  App.get_build_time_string(built);
  out.built = built;
  out.esphome = ESPHOME_VERSION;
  out.status = this->last_status_;

  tmesh_progress_t p;
  tmesh_core_progress(&p);
  out.job = {p.active, this->job_shown_, this->job_cancelled_, p.index, p.total, p.ok, p.failed};
  out.steps = this->steps_;
  out.results = this->results_;

  for (size_t i = 0; i < MAX_SLOTS; i++) {
    weblogic::SlotView &v = out.slots[i];
    v.addr = this->table_.addr[i];
    if (v.addr == 0) continue;
    memcpy(v.mac, this->macs_.mac[i], 6);
    v.has_mac = !no_mac(v.mac);
    uint8_t m[6];
    v.has_node = tmesh_core_node_mac(v.addr, m);
    v.link = this->links_.link(i);
    const int32_t age = this->links_.answer_age_ms(i, now_ms);
    v.age_s = age < 0 ? -1 : age / 1000;
    float b, k;
    if (this->lights_[i] != nullptr) this->lights_[i]->web_values(v.on, b, k);
    v.blink = this->blinker_.active(i + 1);
  }

  tmesh_node_info_t nodes[TMESH_MAX_NODES];
  const size_t n = tmesh_core_nodes(nodes, TMESH_MAX_NODES);
  out.records_used = static_cast<uint8_t>(n);
  out.records_max = TMESH_MAX_NODES;
  for (size_t i = 0; i < n; i++) {
    if (this->slot_for_addr_(nodes[i].addr) >= 0) continue;
    weblogic::NodeView nv{nodes[i].addr, {}, nodes[i].has_key};
    memcpy(nv.mac, nodes[i].mac, 6);
    out.nodes.push_back(nv);
  }

  weblogic::Found found[weblogic::FoundList::CAP];
  size_t nf;
  {
    LockGuard g(this->found_lock_);
    nf = this->found_.snapshot(now_ms, found);
  }
  for (size_t i = 0; i < nf; i++) {
    weblogic::FoundView fv{};
    memcpy(fv.mac, found[i].mac, 6);
    fv.rssi = found[i].rssi;
    fv.age_s = weblogic::age_s(now_ms, found[i].seen_ms);
    fv.slot = static_cast<uint8_t>(this->slot_for_mac_(found[i].mac) + 1);
    out.found.push_back(fv);
  }
}

}  // namespace esphome::tuya_mesh

#endif  // USE_TUYA_MESH_WEB
