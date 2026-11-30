// Host tests for the board-independent web interface logic (tests/run.sh builds and runs them).
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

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

// A lamp that was just paired stops advertising, but its last advert would keep it listed (and make it look like a
// lamp in a slot that dropped its pairing) for up to a minute: the hub forgets it when it becomes ready.
static void test_found_forget() {
  FoundList f;
  uint8_t a[6] = {0xDC, 0x23, 0x4F, 0x70, 0xA1, 0x10}, b[6] = {0xDC, 0x23, 0x4F, 0x70, 0xA1, 0x11};
  Found out[FoundList::CAP];
  f.seen(a, -50, 100);
  f.seen(b, -60, 100);
  f.forget(a);
  CHECK(!f.contains(a, 100) && f.contains(b, 100) && f.snapshot(100, out) == 1 && out[0].mac[5] == 0x11);
  f.forget(a);  // not listed: nothing happens
  CHECK(f.snapshot(100, out) == 1);
}

// Adverts and answers are stamped on the Bluetooth task; the main loop's "now" can be a few ms older. That must read
// as "just now", not as an age of 49 days.
static void test_times_from_other_tasks() {
  FoundList f;
  uint8_t a[6] = {0xDC, 0x23, 0x4F, 0x70, 0xA1, 0x10};
  Found out[FoundList::CAP];
  f.seen(a, -50, 1000);
  CHECK(f.snapshot(990, out) == 1 && f.contains(a, 990));
  CHECK(age_s(990, 1000) == 0 && age_s(3500, 1000) == 2);
  CHECK(within(990, 1000, 10000) && within(10999, 1000, 10000) && !within(11000, 1000, 10000));
  LinkTracker t;
  t.set_slot(0, 0x05);
  t.on_answer(0x05, 2000);
  CHECK(t.answer_age_ms(0, 1990) == 0);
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

static Param params(std::map<std::string, std::string> m) {
  return [m](const char *k) {
    auto i = m.find(k);
    return i == m.end() ? std::string() : i->second;
  };
}

static void test_parse() {
  Request r;
  std::string e;
  CHECK(parse_request(params({{"action", "move"}, {"slot", "2"}, {"to", "5"}}), r, e) && r.act == Act::MOVE &&
        r.slot == 2 && r.to == 5);
  CHECK(parse_request(params({{"action", "assign"}, {"slot", "6"}, {"addr", "0x002C"}}), r, e) && r.addr == 0x2C &&
        !r.has_mac);
  CHECK(parse_request(params({{"action", "assign"}, {"slot", "6"}, {"addr", "2c"}, {"mac", "dc:23:4f:70:12:34"}}), r, e) &&
        r.has_mac && r.mac[0] == 0xDC && r.mac[5] == 0x34);
  CHECK(parse_request(params({{"action", "provision"}, {"macs", "DC:23:4F:70:A1:10, dc:23:4f:70:a1:11"}}), r, e) &&
        r.macs == "DC:23:4F:70:A1:10,DC:23:4F:70:A1:11");
  CHECK(parse_request(params({{"action", "light"}, {"slot", "1"}, {"on", "1"}}), r, e) && r.on);
  CHECK(parse_request(params({{"action", "delete_node"}, {"addr", "0x0029"}}), r, e) && r.addr == 0x29);
  CHECK(parse_request(params({{"action", "cancel"}}), r, e) && r.act == Act::CANCEL);
  const std::vector<std::map<std::string, std::string>> bad = {
      {{"action", "nope"}},
      {{"action", "free"}, {"slot", "0"}},
      {{"action", "free"}, {"slot", "13"}},
      {{"action", "free"}, {"slot", "2x"}},
      {{"action", "free"}},
      {{"action", "move"}, {"slot", "2"}, {"to", "2"}},
      {{"action", "assign"}, {"slot", "6"}, {"addr", "0x0001"}},
      {{"action", "assign"}, {"slot", "6"}, {"addr", "0x8000"}},
      {{"action", "assign"}, {"slot", "6"}, {"addr", "zz"}},
      {{"action", "assign"}, {"slot", "6"}, {"addr", "0x2C"}, {"mac", "DC:23"}},
      {{"action", "provision"}, {"macs", ""}},
      {{"action", "provision"}, {"macs", "DC:23:4F:70:A1:10 nonsense"}},
      {{"action", "provision"},
       {"macs", "01:00:00:00:00:00 02:00:00:00:00:00 03:00:00:00:00:00 04:00:00:00:00:00 05:00:00:00:00:00 "
                "06:00:00:00:00:00 07:00:00:00:00:00 08:00:00:00:00:00 09:00:00:00:00:00"}},
      {{"action", "light"}, {"slot", "1"}, {"on", "yes"}}};
  for (const auto &m : bad) {
    e.clear();
    CHECK(!parse_request(params(m), r, e) && !e.empty());
  }
}

static void test_refuse() {
  uint16_t a[12] = {0x05};
  Request r{};
  r.act = Act::DELETE_NODE;
  r.addr = 0x05;
  CHECK(refuse_reason(r, a, false, false));
  r.addr = 0x29;
  CHECK(!refuse_reason(r, a, false, false));
  CHECK(refuse_reason(r, a, true, false));
  r.act = Act::CANCEL;
  CHECK(!refuse_reason(r, a, true, false));
  r.act = Act::MOVE;
  r.slot = 2;
  r.to = 1;
  CHECK(refuse_reason(r, a, false, false));
  r.slot = 1;
  r.to = 2;
  CHECK(!refuse_reason(r, a, false, false));
  r.act = Act::ASSIGN;
  r.slot = 1;
  CHECK(refuse_reason(r, a, false, false));
  r.act = Act::FORGET;
  r.slot = 1;
  CHECK(refuse_reason(r, a, false, false));
  CHECK(!refuse_reason(r, a, false, true));
}

// The page sends the address it showed in the slot ("seen", 0 = free). If Sprut.Hub or another browser changed the
// slot meanwhile, "reset 2" must not reset whichever lamp is in slot 2 now.
static void test_parse_seen() {
  Request r;
  std::string e;
  CHECK(parse_request(params({{"action", "reset"}, {"slot", "2"}, {"seen", "0x0025"}}), r, e) && r.has_seen &&
        r.seen == 0x25 && !r.has_to_seen);
  CHECK(parse_request(params({{"action", "move"}, {"slot", "2"}, {"to", "5"}, {"seen", "0x25"}, {"to_seen", "0"}}), r, e) &&
        r.has_to_seen && r.to_seen == 0);
  CHECK(parse_request(params({{"action", "free"}, {"slot", "2"}}), r, e) && !r.has_seen);
  CHECK(!parse_request(params({{"action", "free"}, {"slot", "2"}, {"seen", "zz"}}), r, e) && !e.empty());
  CHECK(!parse_request(params({{"action", "move"}, {"slot", "2"}, {"to", "5"}, {"to_seen", "0x9000"}}), r, e));
}

static void test_refuse_stale() {
  uint16_t a[12] = {0x05, 0x25};
  Request r{};
  r.act = Act::RESET;
  r.slot = 2;
  r.has_seen = true;
  r.seen = 0x28;
  CHECK(refuse_reason(r, a, false, false));  // another lamp is in slot 2 now
  r.seen = 0x25;
  CHECK(!refuse_reason(r, a, false, false));
  r.act = Act::MOVE;
  r.to = 3;
  r.has_to_seen = true;
  r.to_seen = 0x30;  // the page showed a lamp in slot 3, it is free now
  CHECK(refuse_reason(r, a, false, false));
  r.to_seen = 0;
  CHECK(!refuse_reason(r, a, false, false));
  Request s{};
  s.act = Act::ASSIGN;
  s.slot = 3;
  s.addr = 0x05;  // that lamp is in slot 1: "assign" would move it silently
  CHECK(refuse_reason(s, a, false, false));
  s.addr = 0x29;
  CHECK(!refuse_reason(s, a, false, false));
}

static void test_blink() {
  Blinker b;
  Blinker::Step s;
  CHECK(b.start(2, 0) && !b.start(2, 10) && b.active(2));
  const Blinker::Step::Kind want[] = {Blinker::Step::OFF, Blinker::Step::ON,  Blinker::Step::OFF,    Blinker::Step::ON,
                                      Blinker::Step::OFF, Blinker::Step::ON, Blinker::Step::RESTORE};
  for (uint32_t i = 0; i < 7; i++) {
    CHECK(b.poll(i * 1000, s) && s.slot == 2 && s.kind == want[i]);
    CHECK(!b.poll(i * 1000 + 500, s));
  }
  CHECK(!b.active(2));
}

// The lamp acks every blink step; were those acks applied to the light entity, Sprut.Hub would see six switches and
// RESTORE would read the last step's "on" back. Reports are held while blinking and shortly after RESTORE.
static void test_blink_holds_reports() {
  Blinker b;
  Blinker::Step s;
  CHECK(!b.holds_reports(3, 0));
  b.start(3, 0);
  CHECK(b.holds_reports(3, 0) && !b.holds_reports(2, 0));
  for (uint32_t i = 0; i < 7; i++) b.poll(i * 1000, s);  // RESTORE goes out at 6000
  CHECK(!b.active(3) && b.holds_reports(3, 6000 + Blinker::HOLD_AFTER_MS - 1) &&
        !b.holds_reports(3, 6000 + Blinker::HOLD_AFTER_MS));
  CHECK(b.start(3, 9000) && b.holds_reports(3, 9000));
}

static void test_json() {
  Snapshot s{};
  s.ready = false;
  s.boot = 5;
  CHECK(state_json(s, {}) == "{\"ready\":false,\"boot\":5}");
  s.ready = true;
  s.status = "a\"b\\c\n<x>\x01";
  s.slots[0].addr = 0x05;
  const std::string j = state_json(s, LogSlice{{{1, 3, "q\"t"}}, 1, 0});
  CHECK(j.find("a\\\"b\\\\c\\n<x>\\u0001") != std::string::npos);
  CHECK(j.find("{\"slot\":6,\"addr\":null}") != std::string::npos && j.find("\"mac\":null") != std::string::npos);
  CHECK(j.find("\"t\":\"q\\\"t\"") != std::string::npos);
  CHECK(j.find("\"addr\":\"0x0005\"") != std::string::npos && j.find("\"age\":null") != std::string::npos);
}

/* A snapshot with an element in every list, for tests/contract_test.py (the page and tools/web_mock.py must agree
 * with the board's JSON). */
static void print_sample() {
  Snapshot s{};
  s.ready = true;
  s.boot = 123456;
  s.heap_free = 96000;
  s.version = "1.1.0";
  s.built = "2026-11-30 14:20:00 +0300";
  s.esphome = "2026.10.2";
  s.status = "provisioner enabled err=0";
  s.steps.push_back({1, "waiting for DC:23:4F:70:A1:10 (120 s)"});
  const uint8_t mac[6] = {0xDC, 0x23, 0x4F, 0x70, 0x12, 0x34};
  SlotView &v = s.slots[0];
  v.addr = 0x05;
  memcpy(v.mac, mac, 6);
  v.has_mac = v.has_node = v.on = true;
  v.link = Link::OK;
  v.age_s = 4;
  s.nodes.push_back({0x29, {0xDC, 0x23, 0x4F, 0x70, 0x9A, 0x01}, true});
  s.records_used = 2;
  s.records_max = 12;
  s.found.push_back({{0xDC, 0x23, 0x4F, 0x70, 0xA1, 0x10}, -52, 3, 0});
  s.results.push_back({7, true, "slot 2 freed"});
  std::puts(state_json(s, LogSlice{{{42, 3, "[I][tuya_mesh:100]: line"}}, 42, 0}).c_str());
}

int main(int argc, char **argv) {
  if (argc > 1 && std::string(argv[1]) == "--sample") {
    print_sample();
    return 0;
  }
  test_parse();
  test_refuse();
  test_parse_seen();
  test_refuse_stale();
  test_blink();
  test_blink_holds_reports();
  test_json();
  test_swap();
  test_link();
  test_link_retry_of_ok_lamp();
  test_link_deaf_radio();
  test_found();
  test_found_forget();
  test_times_from_other_tasks();
  test_log();
  test_log_unattached();
  std::puts("OK");
  return 0;
}
