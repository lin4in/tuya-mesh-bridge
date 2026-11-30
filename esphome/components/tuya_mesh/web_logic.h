#pragma once

/* Board-independent logic of the web page: plain C++17, no ESPHome or ESP-IDF headers, so tests/run.sh checks it on
 * the computer. Not thread-safe: the callers (web.cpp, web_hub.cpp) lock. */

#include <cstddef>
#include <cstdint>

namespace esphome::tuya_mesh::weblogic {

static constexpr size_t SLOTS = 12;

enum class Link : uint8_t { CHECKING, OK, LOST };

/* Which lamps answer, while the page is open. The hub asks one lamp at a time (next_due), and the core reports the
 * answers and timeouts. Three timeouts in a row without an answer make a lamp LOST; a timeout while the radio could
 * not hear (a GATT proxy connect in progress) is not counted. */
class LinkTracker {
 public:
  static constexpr uint32_t GAP_MS = 1000;      // at most one query a second, all lamps together
  static constexpr uint32_t RETRY_MS = 3000;    // a lamp that missed its last query
  static constexpr uint32_t SETTLED_MS = 15000;  // a lamp that answers, or is already counted as lost
  static constexpr uint8_t LOST_AFTER = 3;

  void reset();
  void set_slot(size_t i, uint16_t addr);  // 0 = free; the same address keeps what is known
  int next_due(uint32_t now_ms, uint32_t blocked_mask) const;
  void on_sent(size_t i, uint32_t now_ms);
  void on_answer(uint16_t addr, uint32_t now_ms);
  void on_timeout(uint16_t addr, uint32_t now_ms, bool radio_deaf);
  Link link(size_t i) const { return i < SLOTS ? this->e_[i].link : Link::CHECKING; }
  int32_t answer_age_ms(size_t i, uint32_t now_ms) const;  // -1: no answer since the page was opened

 protected:
  struct Entry {
    uint16_t addr;
    Link link;
    bool sent, answered;
    uint8_t misses;  // timeouts since the last answer
    uint32_t sent_ms, answer_ms;
  };
  Entry e_[SLOTS]{};
  bool any_sent_{false};
  uint32_t last_sent_ms_{0};
};

}  // namespace esphome::tuya_mesh::weblogic
