#include "web_logic.h"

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
  return static_cast<int32_t>(now_ms - this->e_[i].answer_ms);
}

/* -------------------------------------------------------------------- FoundList */
static bool alive(const Found &f, uint32_t now_ms) { return now_ms - f.seen_ms <= FoundList::TTL_MS; }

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
      if (now_ms - this->f_[i].seen_ms > now_ms - this->f_[oldest].seen_ms) oldest = i;
    memmove(&this->f_[oldest], &this->f_[oldest + 1], sizeof(Found) * (this->n_ - oldest - 1));
    this->n_--;
  }
  Found &f = this->f_[this->n_++];
  memcpy(f.mac, mac, 6);
  f.rssi = rssi;
  f.seen_ms = now_ms;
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

}  // namespace esphome::tuya_mesh::weblogic
