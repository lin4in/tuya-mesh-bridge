#pragma once

/* Board-independent logic of the web page: plain C++17, no ESPHome or ESP-IDF headers, so tests/run.sh checks it on
 * the computer. Not thread-safe: the callers (web.cpp, web_hub.cpp) lock. */

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace esphome::tuya_mesh::weblogic {

static constexpr size_t SLOTS = 12;

/* Times come from millis() on different tasks: a stamp taken on the Bluetooth or HTTP task can be a little newer than
 * the main loop's "now". Such a stamp counts as "just now" (signed difference), not as 49 days ago. */
inline uint32_t age_s(uint32_t now_ms, uint32_t then_ms) {
  const int32_t d = static_cast<int32_t>(now_ms - then_ms);
  return d < 0 ? 0 : static_cast<uint32_t>(d) / 1000;
}
inline bool within(uint32_t now_ms, uint32_t then_ms, uint32_t span_ms) {
  return static_cast<int32_t>(now_ms - then_ms) < static_cast<int32_t>(span_ms);
}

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

/* Lamps in pairing mode seen while the page is open. A lamp repeats its adverts, so the list fills again after the
 * page is opened. */
struct Found {
  uint8_t mac[6];
  int8_t rssi;
  uint32_t seen_ms;
};
class FoundList {
 public:
  static constexpr size_t CAP = 16;
  static constexpr uint32_t TTL_MS = 60000;

  void clear() { this->n_ = 0; }
  void seen(const uint8_t mac[6], int8_t rssi, uint32_t now_ms);  // a full list drops the one seen longest ago
  void forget(const uint8_t mac[6]);                              // the lamp was just paired
  size_t snapshot(uint32_t now_ms, Found *out) const;             // live ones, in order of appearance
  bool contains(const uint8_t mac[6], uint32_t now_ms) const;

 protected:
  Found f_[CAP]{};
  size_t n_{0};
};

/* Log lines kept while the page is open, in a caller-supplied buffer (PSRAM on the board). Each browser reads with its
 * own cursor (the number of the last line it has), so two open pages both get every line. Lines are numbered from 1;
 * the numbering goes on after clear(). */
struct LogLine {
  uint32_t seq;
  uint8_t level;
  std::string text;
};
struct LogSlice {
  std::vector<LogLine> lines;
  uint32_t next;     // number of the last line returned (the cursor for the next read)
  uint32_t dropped;  // lines after the cursor that were pushed out before this read
};
class LogRing {
 public:
  static constexpr size_t LINE_MAX_LEN = 256;

  void attach(char *buf, size_t cap);
  void clear();
  /* Strips ANSI colour codes and trailing line breaks, turns broken UTF-8 into '?', cuts at LINE_MAX_LEN bytes. */
  void push(uint8_t level, const char *msg, size_t len);
  /* Lines numbered above `after`, up to max_bytes of text but at least one. A cursor beyond the last line (the board
   * restarted) reads from the start. */
  LogSlice read(uint32_t after, size_t max_bytes) const;

 protected:
  static constexpr size_t HEADER = 7;  // seq u32, level u8, length u16
  void put_(size_t off, const void *src, size_t n);
  void get_(size_t off, void *dst, size_t n) const;
  size_t record_len_(size_t off) const;

  char *buf_{nullptr};
  size_t cap_{0}, head_{0}, used_{0};
  uint32_t next_seq_{1}, oldest_seq_{1};
};

/* ------------------------------------------------------------ actions (POST /api/action) */
enum class Act : uint8_t { PROVISION, CANCEL, ASSIGN, MOVE, FREE, RESET, FORGET, RESET_NODE, DELETE_NODE, LIGHT, BLINK };
struct Request {
  Act act;
  uint8_t slot, to;  // 1..12
  uint16_t addr;
  bool has_mac;
  uint8_t mac[6];
  std::string macs;  // provision: "AA:BB:..,CC:DD:.." (1..8, upper case)
  bool on;
  /* The address the page showed in `slot` / `to` (0 = free). The action is refused when the slot holds something
   * else now: the page was drawn before Sprut.Hub or another browser changed it. */
  bool has_seen, has_to_seen;
  uint16_t seen, to_seen;
};
using Param = std::function<std::string(const char *)>;  // form field, "" when missing
/* Checks the form fields the action needs; false with an English error for the page. */
bool parse_request(const Param &get, Request &out, std::string &error);
/* Why the action cannot run now, nullptr if it can. Checked again on the main loop: the slots may have changed since
 * the page was drawn (Sprut.Hub, another browser). slot_lamp_advertising: the lamp in r.slot is in pairing mode. */
const char *refuse_reason(const Request &r, const uint16_t slot_addr[SLOTS], bool pairing, bool slot_lamp_advertising);

/* "Blink": off, on three times one second apart, then the light's own state again. */
class Blinker {
 public:
  static constexpr uint32_t STEP_MS = 1000;
  /* Lamp reports are held this long after RESTORE: a step's reply still in flight (one try waits up to 1.5 s) would
   * otherwise land on the light entity. */
  static constexpr uint32_t HOLD_AFTER_MS = 2000;
  struct Step {
    uint8_t slot;
    enum Kind : uint8_t { OFF, ON, RESTORE } kind;
  };
  bool start(uint8_t slot, uint32_t now_ms);  // false: this slot is already blinking
  bool poll(uint32_t now_ms, Step &out);      // one due step per call
  bool active(uint8_t slot) const { return slot >= 1 && slot <= SLOTS && this->b_[slot - 1].active; }
  /* State reports of this lamp must not reach its light entity now: the blink's own replies would show Sprut.Hub six
   * switches and make RESTORE send the last step's "on" (an off lamp would stay on). */
  bool holds_reports(uint8_t slot, uint32_t now_ms) const;

 protected:
  struct B {
    bool active;
    uint8_t index;
    uint32_t due_ms;
    bool restored;
    uint32_t restored_ms;
  };
  B b_[SLOTS]{};
};

/* ------------------------------------------------------------ state (GET /api/state) */
struct SlotView {
  uint16_t addr;  // 0 = free
  uint8_t mac[6];
  bool has_mac, has_node;
  Link link;
  int32_t age_s{-1};  // seconds since the last answer, -1 = none
  bool on, blink;
};
struct NodeView {
  uint16_t addr;
  uint8_t mac[6];
  bool has_key;
};
struct FoundView {
  uint8_t mac[6];
  int8_t rssi;
  uint32_t age_s;
  uint8_t slot;  // the slot this lamp is in, 0 = none
};
struct JobView {
  bool active, shown, cancelled;
  uint8_t index, total, ok, failed;
};
struct StepView {
  uint32_t id;
  std::string text;
};
struct ResultView {
  uint32_t id;
  bool ok;
  std::string text;
};
struct Snapshot {
  bool ready;
  uint32_t boot, heap_free;
  std::string version, built, esphome, status;
  JobView job;
  std::vector<StepView> steps;
  SlotView slots[SLOTS];
  std::vector<NodeView> nodes;
  uint8_t records_used, records_max;
  std::vector<FoundView> found;
  std::vector<ResultView> results;
};
std::string state_json(const Snapshot &s, const LogSlice &log);
std::string json_string(const std::string &s);  // quoted and escaped

}  // namespace esphome::tuya_mesh::weblogic
