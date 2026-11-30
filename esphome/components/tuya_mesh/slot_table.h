#pragma once

/* The stored slot table, kept free of ESPHome headers so that the host tests (tests/run.sh) can check its layout. */

#include <cstddef>
#include <cstdint>
#include <cstring>

namespace esphome::tuya_mesh {

static constexpr size_t MAX_SLOTS = 12;

/* Persisted in ESPHome preferences. Trivially copyable on purpose. Its layout must never change: it holds the AppKey
 * the lamps use, and a different size wipes it (tests/web_logic_test.cpp asserts the layout). */
struct SlotTable {
  uint32_t magic;
  uint8_t app_key[16];
  uint16_t addr[MAX_SLOTS];  // 0 = free slot
  uint8_t caps[MAX_SLOTS];
};

/* MAC of the lamp in each slot, kept apart from SlotTable so that the stored table (with the AppKey) keeps its
 * layout. Used to skip lamps that are already paired when their MAC is in the provisioning list again. */
struct SlotMacs {
  uint32_t magic;
  uint8_t mac[MAX_SLOTS][6];  // all zero = not known
};

/* Exchange slots a and b (0-based) with their caps and MACs; with one of them free this moves the lamp. False when
 * a == b, an index is out of range or both are free. The caller saves the tables. */
inline bool swap_slots(SlotTable &t, SlotMacs &m, size_t a, size_t b) {
  if (a == b || a >= MAX_SLOTS || b >= MAX_SLOTS || (t.addr[a] == 0 && t.addr[b] == 0)) return false;
  const uint16_t addr = t.addr[a];
  const uint8_t caps = t.caps[a];
  uint8_t mac[6];
  memcpy(mac, m.mac[a], 6);
  t.addr[a] = t.addr[b];
  t.caps[a] = t.caps[b];
  memcpy(m.mac[a], m.mac[b], 6);
  t.addr[b] = addr;
  t.caps[b] = caps;
  memcpy(m.mac[b], mac, 6);
  return true;
}

}  // namespace esphome::tuya_mesh
