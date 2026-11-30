// Host tests for the board-independent web interface logic (tests/run.sh builds and runs them).
#include <cstddef>
#include <cstdio>
#include <cstdlib>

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

int main() {
  test_swap();
  test_link();
  test_link_retry_of_ok_lamp();
  test_link_deaf_radio();
  std::puts("OK");
  return 0;
}
