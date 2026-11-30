#include "web_logic.h"

namespace esphome::tuya_mesh::weblogic {

/* ------------------------------------------------------------------ LinkTracker */
void LinkTracker::reset() {
  for (auto &e : this->e_) e = Entry{};
  this->any_sent_ = false;
  this->last_sent_ms_ = 0;
}

void LinkTracker::set_slot(size_t i, uint16_t addr) {
  if (i >= SLOTS || this->e_[i].addr == addr) return;
  this->e_[i] = Entry{};
  this->e_[i].addr = addr;
}

int LinkTracker::next_due(uint32_t now_ms, uint32_t blocked_mask) const {
  if (this->any_sent_ && now_ms - this->last_sent_ms_ < GAP_MS) return -1;
  int best = -1;
  uint32_t best_wait = 0;
  for (size_t i = 0; i < SLOTS; i++) {
    const Entry &e = this->e_[i];
    if (e.addr == 0 || (blocked_mask & (1u << i))) continue;
    if (!e.sent) return static_cast<int>(i);  // never asked: first, lowest slot first
    const bool settled = e.link == Link::LOST || (e.link == Link::OK && e.misses == 0);
    const uint32_t waited = now_ms - e.sent_ms;
    if (waited < (settled ? SETTLED_MS : RETRY_MS)) continue;
    if (best < 0 || waited > best_wait) {
      best = static_cast<int>(i);
      best_wait = waited;
    }
  }
  return best;
}

void LinkTracker::on_sent(size_t i, uint32_t now_ms) {
  if (i >= SLOTS) return;
  this->e_[i].sent = true;
  this->e_[i].sent_ms = now_ms;
  this->any_sent_ = true;
  this->last_sent_ms_ = now_ms;
}

void LinkTracker::on_answer(uint16_t addr, uint32_t now_ms) {
  for (auto &e : this->e_) {
    if (addr == 0 || e.addr != addr) continue;
    e.link = Link::OK;
    e.answered = true;
    e.answer_ms = now_ms;
    e.misses = 0;
  }
}

void LinkTracker::on_timeout(uint16_t addr, uint32_t now_ms, bool radio_deaf) {
  (void) now_ms;
  if (radio_deaf) return;  // the board could not have heard the answer
  for (auto &e : this->e_) {
    if (addr == 0 || e.addr != addr) continue;
    if (e.misses < 255) e.misses++;
    if (e.misses >= LOST_AFTER) e.link = Link::LOST;
  }
}

int32_t LinkTracker::answer_age_ms(size_t i, uint32_t now_ms) const {
  if (i >= SLOTS || !this->e_[i].answered) return -1;
  return static_cast<int32_t>(now_ms - this->e_[i].answer_ms);
}

}  // namespace esphome::tuya_mesh::weblogic
