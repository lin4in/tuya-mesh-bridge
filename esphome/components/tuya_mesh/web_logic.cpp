#include "web_logic.h"

#include <cstdio>
#include <cstring>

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
  const int32_t d = static_cast<int32_t>(now_ms - this->e_[i].answer_ms);  // stamped on the Bluetooth task
  return d < 0 ? 0 : d;
}

/* -------------------------------------------------------------------- FoundList */
static bool alive(const Found &f, uint32_t now_ms) { return within(now_ms, f.seen_ms, FoundList::TTL_MS + 1); }

void FoundList::seen(const uint8_t mac[6], int8_t rssi, uint32_t now_ms) {
  size_t k = 0;  // drop the expired ones, keeping the order
  for (size_t i = 0; i < this->n_; i++)
    if (alive(this->f_[i], now_ms)) this->f_[k++] = this->f_[i];
  this->n_ = k;
  for (size_t i = 0; i < this->n_; i++) {
    if (memcmp(this->f_[i].mac, mac, 6) != 0) continue;
    this->f_[i].rssi = rssi;
    this->f_[i].seen_ms = now_ms;
    return;
  }
  if (this->n_ == CAP) {
    size_t oldest = 0;
    for (size_t i = 1; i < this->n_; i++)
      if (static_cast<int32_t>(this->f_[oldest].seen_ms - this->f_[i].seen_ms) > 0) oldest = i;
    memmove(&this->f_[oldest], &this->f_[oldest + 1], sizeof(Found) * (this->n_ - oldest - 1));
    this->n_--;
  }
  Found &f = this->f_[this->n_++];
  memcpy(f.mac, mac, 6);
  f.rssi = rssi;
  f.seen_ms = now_ms;
}

void FoundList::forget(const uint8_t mac[6]) {
  for (size_t i = 0; i < this->n_; i++) {
    if (memcmp(this->f_[i].mac, mac, 6) != 0) continue;
    memmove(&this->f_[i], &this->f_[i + 1], sizeof(Found) * (this->n_ - i - 1));
    this->n_--;
    return;
  }
}

size_t FoundList::snapshot(uint32_t now_ms, Found *out) const {
  size_t k = 0;
  for (size_t i = 0; i < this->n_; i++)
    if (alive(this->f_[i], now_ms)) out[k++] = this->f_[i];
  return k;
}

bool FoundList::contains(const uint8_t mac[6], uint32_t now_ms) const {
  for (size_t i = 0; i < this->n_; i++)
    if (alive(this->f_[i], now_ms) && memcmp(this->f_[i].mac, mac, 6) == 0) return true;
  return false;
}

/* ---------------------------------------------------------------------- LogRing */
/* Records [seq u32][level u8][len u16][text] follow each other in a byte ring; the oldest are pushed out. */
void LogRing::attach(char *buf, size_t cap) {
  this->buf_ = cap > HEADER ? buf : nullptr;
  this->cap_ = this->buf_ != nullptr ? cap : 0;
  this->clear();
}

void LogRing::clear() {
  this->head_ = this->used_ = 0;
  this->oldest_seq_ = this->next_seq_;
}

void LogRing::put_(size_t off, const void *src, size_t n) {
  const char *s = static_cast<const char *>(src);
  for (size_t i = 0; i < n; i++) this->buf_[(off + i) % this->cap_] = s[i];
}

void LogRing::get_(size_t off, void *dst, size_t n) const {
  char *d = static_cast<char *>(dst);
  for (size_t i = 0; i < n; i++) d[i] = this->buf_[(off + i) % this->cap_];
}

size_t LogRing::record_len_(size_t off) const {
  uint16_t len;
  this->get_(off + 5, &len, 2);
  return HEADER + len;
}

/* Length of a valid UTF-8 sequence starting at p (at most n bytes), 0 if broken. */
static size_t utf8_len(const unsigned char *p, size_t n) {
  size_t len;
  if (p[0] < 0x80) return 1;
  if ((p[0] & 0xE0) == 0xC0 && p[0] >= 0xC2) len = 2;
  else if ((p[0] & 0xF0) == 0xE0) len = 3;
  else if ((p[0] & 0xF8) == 0xF0 && p[0] <= 0xF4) len = 4;
  else return 0;
  if (len > n) return 0;
  for (size_t i = 1; i < len; i++)
    if ((p[i] & 0xC0) != 0x80) return 0;
  return len;
}

void LogRing::push(uint8_t level, const char *msg, size_t len) {
  if (this->buf_ == nullptr) return;
  unsigned char text[LINE_MAX_LEN];
  size_t n = 0;
  for (size_t i = 0; i < len && n < LINE_MAX_LEN; i++) {
    if (msg[i] == '\033' && i + 1 < len && msg[i + 1] == '[') {  // colour code: ESC [ params final-byte
      i += 2;
      while (i < len && !(msg[i] >= 0x40 && msg[i] <= 0x7E)) i++;
      continue;
    }
    text[n++] = static_cast<unsigned char>(msg[i]);
  }
  while (n > 0 && (text[n - 1] == '\n' || text[n - 1] == '\r')) n--;
  for (size_t i = 0; i < n;) {
    const size_t l = utf8_len(text + i, n - i);
    if (l == 0) text[i++] = '?';
    else i += l;
  }
  const size_t need = HEADER + (n < this->cap_ - HEADER ? n : this->cap_ - HEADER);
  const uint16_t tl = static_cast<uint16_t>(need - HEADER);
  while (this->cap_ - this->used_ < need) {  // push out the oldest lines
    const size_t r = this->record_len_(this->head_);
    this->head_ = (this->head_ + r) % this->cap_;
    this->used_ -= r;
    this->oldest_seq_++;
  }
  const size_t off = (this->head_ + this->used_) % this->cap_;
  const uint32_t seq = this->next_seq_++;
  this->put_(off, &seq, 4);
  this->put_(off + 4, &level, 1);
  this->put_(off + 5, &tl, 2);
  this->put_(off + HEADER, text, tl);
  this->used_ += need;
}

LogSlice LogRing::read(uint32_t after, size_t max_bytes) const {
  LogSlice s{{}, after, 0};
  if (after >= this->next_seq_) after = s.next = 0;  // the board restarted since this cursor was taken
  if (after != 0 && this->oldest_seq_ > after + 1) s.dropped = this->oldest_seq_ - 1 - after;
  size_t bytes = 0;
  for (size_t done = 0; done < this->used_;) {
    const size_t off = (this->head_ + done) % this->cap_;
    const size_t r = this->record_len_(off);
    done += r;
    uint32_t seq;
    this->get_(off, &seq, 4);
    if (seq <= after) continue;
    if (!s.lines.empty() && bytes + (r - HEADER) > max_bytes) break;
    LogLine line{seq, 0, std::string(r - HEADER, '\0')};
    this->get_(off + 4, &line.level, 1);
    this->get_(off + HEADER, &line.text[0], r - HEADER);
    bytes += r - HEADER;
    s.next = seq;
    s.lines.push_back(std::move(line));
  }
  return s;
}


/* ---------------------------------------------------------------------- actions */
static bool parse_slot(const std::string &s, uint8_t &out) {
  if (s.empty() || s.size() > 2) return false;
  unsigned v = 0;
  for (char c : s) {
    if (c < '0' || c > '9') return false;
    v = v * 10 + static_cast<unsigned>(c - '0');
  }
  if (v < 1 || v > SLOTS) return false;
  out = static_cast<uint8_t>(v);
  return true;
}

static int hex_digit(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

// Unicast lamp address: "0x002C" or "2c"; 0x0001 is the board itself.
static bool parse_addr(const std::string &s, uint16_t &out) {
  size_t i = (s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) ? 2 : 0;
  if (s.size() == i || s.size() - i > 4) return false;
  unsigned v = 0;
  for (; i < s.size(); i++) {
    const int d = hex_digit(s[i]);
    if (d < 0) return false;
    v = v * 16 + static_cast<unsigned>(d);
  }
  if (v < 0x0002 || v > 0x7FFF) return false;
  out = static_cast<uint16_t>(v);
  return true;
}

static bool parse_mac(const std::string &s, uint8_t mac[6]) {
  if (s.size() != 17) return false;
  for (size_t k = 0; k < 6; k++) {
    const int hi = hex_digit(s[k * 3]), lo = hex_digit(s[k * 3 + 1]);
    if (hi < 0 || lo < 0 || (k < 5 && s[k * 3 + 2] != ':')) return false;
    mac[k] = static_cast<uint8_t>(hi * 16 + lo);
  }
  return true;
}

static std::string mac_str(const uint8_t m[6]) {
  char b[18];
  snprintf(b, sizeof(b), "%02X:%02X:%02X:%02X:%02X:%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
  return b;
}

// 1..8 MACs separated by commas, spaces, semicolons or line breaks -> "AA:..,BB:.." in upper case.
static bool parse_macs(const std::string &s, std::string &out) {
  out.clear();
  int n = 0;
  size_t i = 0;
  while (i < s.size()) {
    while (i < s.size() && strchr(", ;\r\n\t", s[i]) != nullptr) i++;
    if (i >= s.size()) break;
    size_t end = i;
    while (end < s.size() && strchr(", ;\r\n\t", s[end]) == nullptr) end++;
    uint8_t mac[6];
    if (!parse_mac(s.substr(i, end - i), mac) || ++n > 8) return false;
    if (!out.empty()) out += ',';
    out += mac_str(mac);
    i = end;
  }
  return n > 0;
}

// Optional "seen"/"to_seen" field: empty = not sent, "0" = the slot was free, else the lamp address shown.
static bool parse_seen(const std::string &s, bool &has, uint16_t &out) {
  has = !s.empty();
  if (!has) return true;
  if (s == "0") {
    out = 0;
    return true;
  }
  return parse_addr(s, out);
}

bool parse_request(const Param &get, Request &out, std::string &error) {
  static const struct {
    const char *name;
    Act act;
  } NAMES[] = {{"provision", Act::PROVISION}, {"cancel", Act::CANCEL},   {"assign", Act::ASSIGN},
               {"move", Act::MOVE},           {"free", Act::FREE},       {"reset", Act::RESET},
               {"forget", Act::FORGET},       {"reset_node", Act::RESET_NODE}, {"delete_node", Act::DELETE_NODE},
               {"light", Act::LIGHT},         {"blink", Act::BLINK}};
  out = Request{};
  const std::string action = get("action");
  bool known = false;
  for (const auto &n : NAMES)
    if (action == n.name) {
      out.act = n.act;
      known = true;
    }
  if (!known) {
    error = "unknown action '" + action + "'";
    return false;
  }
  const Act a = out.act;
  const bool needs_slot = a == Act::ASSIGN || a == Act::MOVE || a == Act::FREE || a == Act::RESET ||
                          a == Act::FORGET || a == Act::LIGHT || a == Act::BLINK;
  if (needs_slot && !parse_slot(get("slot"), out.slot)) {
    error = "bad slot: use 1..12";
    return false;
  }
  if (a == Act::MOVE) {
    if (!parse_slot(get("to"), out.to)) {
      error = "bad target slot: use 1..12";
      return false;
    }
    if (out.to == out.slot) {
      error = "the target slot is the same slot";
      return false;
    }
  }
  if ((a == Act::ASSIGN || a == Act::RESET_NODE || a == Act::DELETE_NODE) && !parse_addr(get("addr"), out.addr)) {
    error = "bad mesh address: use 0x0002..0x7FFF";
    return false;
  }
  if (a == Act::ASSIGN) {
    const std::string mac = get("mac");
    out.has_mac = !mac.empty();
    if (out.has_mac && !parse_mac(mac, out.mac)) {
      error = "bad MAC: six hex pairs separated by ':'";
      return false;
    }
  }
  if (a == Act::PROVISION && !parse_macs(get("macs"), out.macs)) {
    error = "bad MAC list: 1 to 8 MACs";
    return false;
  }
  if (a == Act::LIGHT) {
    const std::string on = get("on");
    if (on != "0" && on != "1") {
      error = "on must be 0 or 1";
      return false;
    }
    out.on = on == "1";
  }
  // What the page showed in the slots: "0" for a free one.
  if (!parse_seen(get("seen"), out.has_seen, out.seen) || !parse_seen(get("to_seen"), out.has_to_seen, out.to_seen)) {
    error = "bad seen: a mesh address or 0";
    return false;
  }
  return true;
}

const char *refuse_reason(const Request &r, const uint16_t slot_addr[SLOTS], bool pairing, bool slot_lamp_advertising) {
  if (pairing && r.act != Act::CANCEL) return "pairing is running: wait for it or cancel it";
  static const char *const STALE = "the slot changed since the page was drawn: check it and try again";
  if (r.has_seen && r.slot >= 1 && r.slot <= SLOTS && slot_addr[r.slot - 1] != r.seen) return STALE;
  if (r.has_to_seen && r.to >= 1 && r.to <= SLOTS && slot_addr[r.to - 1] != r.to_seen) return STALE;
  const bool slot_free = r.slot < 1 || r.slot > SLOTS || slot_addr[r.slot - 1] == 0;
  if (r.act == Act::ASSIGN)
    for (size_t i = 0; i < SLOTS; i++)
      if (slot_addr[i] == r.addr) return "this lamp is already in a slot: move it from there";
  switch (r.act) {
    case Act::FREE:
    case Act::RESET:
    case Act::LIGHT:
    case Act::BLINK:
    case Act::MOVE:
      return slot_free ? "the slot is free" : nullptr;
    case Act::FORGET:
      if (slot_free) return "the slot is free";
      return slot_lamp_advertising ? nullptr : "the lamp in this slot is not in pairing mode";
    case Act::ASSIGN:
      return slot_free ? nullptr : "the slot is taken: free it or move its lamp first";
    case Act::RESET_NODE:
    case Act::DELETE_NODE:
      for (size_t i = 0; i < SLOTS; i++)
        if (slot_addr[i] == r.addr) return "the lamp is in a slot: free the slot first";
      return nullptr;
    default:
      return nullptr;
  }
}

/* ---------------------------------------------------------------------- Blinker */
static constexpr Blinker::Step::Kind BLINK_STEPS[] = {Blinker::Step::OFF, Blinker::Step::ON,  Blinker::Step::OFF,
                                                      Blinker::Step::ON,  Blinker::Step::OFF, Blinker::Step::ON,
                                                      Blinker::Step::RESTORE};

bool Blinker::start(uint8_t slot, uint32_t now_ms) {
  if (slot < 1 || slot > SLOTS || this->b_[slot - 1].active) return false;
  this->b_[slot - 1] = B{true, 0, now_ms, false, 0};
  return true;
}

bool Blinker::poll(uint32_t now_ms, Step &out) {
  for (size_t i = 0; i < SLOTS; i++) {
    B &b = this->b_[i];
    if (!b.active || static_cast<int32_t>(now_ms - b.due_ms) < 0) continue;
    out.slot = static_cast<uint8_t>(i + 1);
    out.kind = BLINK_STEPS[b.index++];
    b.due_ms += STEP_MS;
    if (out.kind == Step::RESTORE) {
      b.active = false;
      b.restored = true;
      b.restored_ms = now_ms;
    }
    return true;
  }
  return false;
}

bool Blinker::holds_reports(uint8_t slot, uint32_t now_ms) const {
  if (slot < 1 || slot > SLOTS) return false;
  const B &b = this->b_[slot - 1];
  return b.active || (b.restored && within(now_ms, b.restored_ms, HOLD_AFTER_MS));
}

/* ------------------------------------------------------------------------- JSON */
std::string json_string(const std::string &s) {
  std::string o;
  o.reserve(s.size() + 2);
  o += '"';
  for (unsigned char c : s) {
    switch (c) {
      case '"': o += "\\\""; break;
      case '\\': o += "\\\\"; break;
      case '\n': o += "\\n"; break;
      case '\r': o += "\\r"; break;
      case '\t': o += "\\t"; break;
      default:
        if (c < 0x20) {
          char b[8];
          snprintf(b, sizeof(b), "\\u%04x", c);
          o += b;
        } else {
          o += static_cast<char>(c);
        }
    }
  }
  o += '"';
  return o;
}

static std::string addr_json(uint16_t a) {
  char b[10];
  snprintf(b, sizeof(b), "\"0x%04X\"", a);
  return b;
}
static const char *b(bool v) { return v ? "true" : "false"; }
static std::string num(long long v) { return std::to_string(v); }

std::string state_json(const Snapshot &s, const LogSlice &log) {
  if (!s.ready) return "{\"ready\":false,\"boot\":" + num(s.boot) + "}";
  std::string o;
  // One allocation for the whole answer: growing by doubling would hold two copies at once in the board's internal
  // RAM. 2 KB covers the fixed part (12 slots, counters); each line gets its keys plus some room for escapes.
  size_t need = 2048 + s.status.size() + s.nodes.size() * 64 + s.found.size() * 80;
  for (const auto &st : s.steps) need += st.text.size() + 32;
  for (const auto &r : s.results) need += r.text.size() + 48;
  for (const auto &l : log.lines) need += l.text.size() + l.text.size() / 8 + 32;
  o.reserve(need);
  o += "{\"ready\":true,\"boot\":" + num(s.boot) + ",\"heap\":" + num(s.heap_free);
  o += ",\"fw\":{\"version\":" + json_string(s.version) + ",\"built\":" + json_string(s.built) +
       ",\"esphome\":" + json_string(s.esphome) + "}";
  o += ",\"status\":" + json_string(s.status);
  const JobView &j = s.job;
  o += ",\"job\":{\"active\":" + std::string(b(j.active)) + ",\"shown\":" + b(j.shown) + ",\"cancelled\":" +
       b(j.cancelled) + ",\"index\":" + num(j.index) + ",\"total\":" + num(j.total) + ",\"ok\":" + num(j.ok) +
       ",\"failed\":" + num(j.failed) + "}";
  o += ",\"steps\":[";
  for (size_t i = 0; i < s.steps.size(); i++)
    o += (i ? ",{\"id\":" : "{\"id\":") + num(s.steps[i].id) + ",\"text\":" + json_string(s.steps[i].text) + "}";
  o += "],\"slots\":[";
  for (size_t i = 0; i < SLOTS; i++) {
    const SlotView &v = s.slots[i];
    o += (i ? ",{\"slot\":" : "{\"slot\":") + num(i + 1);
    if (v.addr == 0) {
      o += ",\"addr\":null}";
      continue;
    }
    static const char *const LINKS[] = {"checking", "ok", "lost"};
    o += ",\"addr\":" + addr_json(v.addr) + ",\"mac\":" + (v.has_mac ? json_string(mac_str(v.mac)) : "null") +
         ",\"node\":" + b(v.has_node) + ",\"link\":\"" + LINKS[static_cast<int>(v.link)] + "\",\"age\":" +
         (v.age_s < 0 ? "null" : num(v.age_s)) + ",\"on\":" + b(v.on) + ",\"blink\":" + b(v.blink) + "}";
  }
  o += "],\"nodes\":[";
  for (size_t i = 0; i < s.nodes.size(); i++)
    o += (i ? ",{\"addr\":" : "{\"addr\":") + addr_json(s.nodes[i].addr) +
         ",\"mac\":" + json_string(mac_str(s.nodes[i].mac)) + ",\"key\":" + b(s.nodes[i].has_key) + "}";
  o += "],\"records\":{\"used\":" + num(s.records_used) + ",\"max\":" + num(s.records_max) + "},\"found\":[";
  for (size_t i = 0; i < s.found.size(); i++) {
    const FoundView &f = s.found[i];
    o += (i ? ",{\"mac\":" : "{\"mac\":") + json_string(mac_str(f.mac)) + ",\"rssi\":" + num(f.rssi) +
         ",\"age\":" + num(f.age_s) + ",\"slot\":" + (f.slot ? num(f.slot) : "null") + "}";
  }
  o += "],\"results\":[";
  for (size_t i = 0; i < s.results.size(); i++)
    o += (i ? ",{\"id\":" : "{\"id\":") + num(s.results[i].id) + ",\"ok\":" + b(s.results[i].ok) +
         ",\"text\":" + json_string(s.results[i].text) + "}";
  o += "],\"log\":{\"next\":" + num(log.next) + ",\"dropped\":" + num(log.dropped) + ",\"lines\":[";
  for (size_t i = 0; i < log.lines.size(); i++)
    o += (i ? ",{\"n\":" : "{\"n\":") + num(log.lines[i].seq) + ",\"l\":" + num(log.lines[i].level) +
         ",\"t\":" + json_string(log.lines[i].text) + "}";
  o += "]}}";
  return o;
}

}  // namespace esphome::tuya_mesh::weblogic
