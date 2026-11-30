#pragma once

/* Board-independent logic of the web page: plain C++17, no ESPHome or ESP-IDF headers, so tests/run.sh checks it on
 * the computer. Not thread-safe: the callers (web.cpp, web_hub.cpp) lock. */

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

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

}  // namespace esphome::tuya_mesh::weblogic
