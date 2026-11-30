// Host tests for the board-independent web interface logic (tests/run.sh builds and runs them).
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <string>

#include "slot_table.h"
#include "web_logic.h"

using namespace esphome::tuya_mesh;
using namespace esphome::tuya_mesh::weblogic;

#define CHECK(x)                                                              \
  do {                                                                        \
    if (!(x)) {                                                               \
      std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #x); \
      std::exit(1);                                                           \
    }                                                                         \
  } while (0)

// The stored preferences hold the AppKey the lamps use: their layout must never change (AGENTS.md).
static_assert(sizeof(SlotTable) == 56 && offsetof(SlotTable, addr) == 20, "stored layout must not change");
static_assert(sizeof(SlotMacs) == 76, "stored layout must not change");

static void test_swap() {
  SlotTable t{};
  SlotMacs m{};
  t.addr[1] = 0x25;
  t.caps[1] = 7;
  m.mac[1][5] = 0x78;
  t.addr[4] = 0x28;
  t.caps[4] = 3;
  m.mac[4][5] = 0xE5;
  CHECK(swap_slots(t, m, 1, 4));
  CHECK(t.addr[1] == 0x28 && t.caps[1] == 3 && m.mac[1][5] == 0xE5 && t.addr[4] == 0x25 && m.mac[4][5] == 0x78);
  CHECK(swap_slots(t, m, 4, 8) && t.addr[8] == 0x25 && t.addr[4] == 0 && m.mac[4][5] == 0);  // move
  CHECK(!swap_slots(t, m, 2, 3));
  CHECK(!swap_slots(t, m, 1, 1));
  CHECK(!swap_slots(t, m, 1, 12));
}

static void test_link() {
  LinkTracker t;
  t.set_slot(0, 0x05);
  t.set_slot(1, 0x25);
  CHECK(t.next_due(1000, 0) == 0);
  t.on_sent(0, 1000);
  CHECK(t.next_due(1500, 0) == -1);
  CHECK(t.next_due(2000, 0) == 1);
  t.on_sent(1, 2000);
  t.on_answer(0x05, 2100);
  CHECK(t.link(0) == Link::OK && t.answer_age_ms(0, 6100) == 4000);
  t.on_timeout(0x25, 3500, false);
  CHECK(t.link(1) == Link::CHECKING);
  CHECK(t.next_due(4900, 0) == -1);
  CHECK(t.next_due(5000, 0) == 1);
  t.on_sent(1, 5000);
  t.on_timeout(0x25, 6500, false);
  t.on_sent(1, 8000);
  t.on_timeout(0x25, 9500, false);
  CHECK(t.link(1) == Link::LOST && t.answer_age_ms(1, 9500) == -1);
  CHECK(t.next_due(15900, 0) == -1);
  CHECK(t.next_due(16000, 0) == 0);
  CHECK(t.next_due(16000, 1u << 0) == -1);
  t.on_answer(0x25, 17000);
  CHECK(t.link(1) == Link::OK);
  t.set_slot(1, 0x25);
  CHECK(t.link(1) == Link::OK);
  t.set_slot(1, 0x30);
  CHECK(t.link(1) == Link::CHECKING && t.answer_age_ms(1, 17000) == -1);
  t.reset();
  CHECK(t.link(0) == Link::CHECKING);
}

static void test_link_retry_of_ok_lamp() {
  LinkTracker t;
  t.set_slot(0, 0x05);
  t.on_sent(0, 1000);
  t.on_answer(0x05, 1100);
  t.on_sent(0, 16000);
  t.on_timeout(0x05, 17500, false);
  CHECK(t.link(0) == Link::OK && t.next_due(18900, 0) == -1 && t.next_due(19000, 0) == 0);
}

static void test_link_deaf_radio() {
  LinkTracker t;
  t.set_slot(0, 0x05);
  for (uint32_t i = 0; i < 10; i++) {
    t.on_sent(0, i * 3000);
    t.on_timeout(0x05, i * 3000 + 1500, true);
  }
  CHECK(t.link(0) == Link::CHECKING);
}

static void test_found() {
  FoundList f;
  uint8_t a[6] = {0xDC, 0x23, 0x4F, 0x70, 0x12, 0x34};
  Found out[FoundList::CAP];
  f.seen(a, -52, 1000);
  f.seen(a, -60, 2000);
  CHECK(f.snapshot(2000, out) == 1 && out[0].rssi == -60);
  CHECK(f.snapshot(62000, out) == 1 && f.snapshot(62001, out) == 0 && !f.contains(a, 62001));
  f.clear();
  for (uint8_t i = 0; i < 17; i++) {
    a[5] = i;
    f.seen(a, -50, 100 + i);
  }
  CHECK(f.snapshot(200, out) == 16);
  a[5] = 0;
  CHECK(!f.contains(a, 200));
  a[5] = 1;
  CHECK(f.contains(a, 200) && out[0].mac[5] == 1 && out[15].mac[5] == 16);  // order of appearance
}

static void test_log() {
  static char buf[512];
  LogRing r;
  r.attach(buf, sizeof(buf));
  r.push(3, "one", 3);
  const char c[] = "\033[0;33mtwo\033[0m\n";
  r.push(2, c, sizeof(c) - 1);
  LogSlice s = r.read(0, 8192);
  CHECK(s.lines.size() == 2 && s.lines[1].text == "two" && s.lines[1].level == 2 && s.next == 2 && s.dropped == 0);
  CHECK(r.read(1, 8192).lines.size() == 1 && r.read(0, 8192).lines.size() == 2);  // independent cursors
  CHECK(r.read(2, 8192).lines.empty() && r.read(2, 8192).next == 2);
  CHECK(r.read(999, 8192).lines.size() == 2);  // a cursor from before a reboot starts over
  for (int i = 0; i < 100; i++) r.push(3, "01234567890123456789", 20);
  s = r.read(2, 8192);
  CHECK(s.dropped > 0 && s.lines.front().seq == 3 + s.dropped && s.next == 102);
  CHECK(r.read(0, 25).lines.size() == 1 && r.read(0, 5).lines.size() == 1 && r.read(0, 8192).dropped == 0);
  r.clear();
  r.push(3, "a\xD0", 2);
  CHECK(r.read(102, 8192).lines.at(0).text == "a?");
  std::string big(400, 'x');
  r.clear();
  r.push(3, big.data(), big.size());
  CHECK(r.read(103, 8192).lines.at(0).text.size() == 256);
}

static void test_log_unattached() {
  LogRing r;  // the PSRAM buffer could not be allocated: the page works without logs
  r.push(3, "x", 1);
  CHECK(r.read(0, 8192).lines.empty());
}

int main() {
  test_swap();
  test_link();
  test_link_retry_of_ok_lamp();
  test_link_deaf_radio();
  test_found();
  test_log();
  test_log_unattached();
  std::puts("OK");
  return 0;
}
