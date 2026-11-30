#pragma once

/*
 * BLE Mesh provisioner/controller core (plain C, ESP-IDF esp_ble_mesh).
 * Kept in C on purpose: the esp_ble_mesh model macros use C compound literals
 * and designated initialisers that do not compile cleanly as C++.
 *
 * All callbacks are invoked on the Bluetooth task, NOT on the ESPHome main loop.
 * The C++ side must defer() to the main loop before touching entities.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esphome/core/defines.h" /* USE_TUYA_MESH_WEB: the tuya_mesh "web:" option */

#ifdef __cplusplus
extern "C" {
#endif

#define TMESH_CAP_ONOFF 0x01
#define TMESH_CAP_LIGHTNESS 0x02
#define TMESH_CAP_CTL 0x04

typedef enum {
  TMESH_EV_STATUS,      /* text: human readable progress line */
  TMESH_EV_UNPROV,      /* text: "AA:BB:CC:DD:EE:FF" of an unprovisioned device in range */
  TMESH_EV_NODE_READY,  /* addr + caps: node provisioned, AppKey added and models bound */
  TMESH_EV_NODE_REMOVED, /* addr: stale node deleted from the stack (the hub forgets its slot) */
} tmesh_event_t;

typedef void (*tmesh_event_cb_t)(tmesh_event_t ev, uint16_t addr, uint8_t caps, const char *text, void *ctx);

/* -1 means "not reported". lightness is 0..65535, kelvin is CTL temperature. */
typedef void (*tmesh_state_cb_t)(uint16_t addr, int on, int lightness, int kelvin, void *ctx);

/* Tell the core a node address is already configured (call before init, for each stored slot). */
void tmesh_core_mark_configured(uint16_t addr);

int tmesh_core_init(const uint8_t app_key[16], tmesh_event_cb_t ev_cb, tmesh_state_cb_t state_cb, void *ctx);

/* Provision exactly the device with this MAC, within window_ms. One device per call. */
int tmesh_core_provision(const uint8_t mac[6], uint32_t window_ms);
/* Several lamps one after another (n <= 8), each with its own window. */
int tmesh_core_provision_list(const uint8_t macs[][6], int n, uint32_t window_ms);
void tmesh_core_cancel(void);

/* Command a node. caps selects the message type. lightness 0..65535, kelvin for CTL. */
int tmesh_core_set(uint16_t addr, uint8_t caps, bool on, uint16_t lightness, uint16_t kelvin);
int tmesh_core_query(uint16_t addr, uint8_t caps);
/* The lamp's CTL Temperature Range (read from it after its first CTL Get). Returns false and the Mesh default
 * 800..20000 while it is not known. */
bool tmesh_core_ctl_range(uint16_t addr, uint16_t *lo, uint16_t *hi);

/* MAC of a node in the provisioner's node table (false if the board has no entry for that address). */
bool tmesh_core_node_mac(uint16_t addr, uint8_t mac[6]);
/* Send Config Node Reset to a node (the lamp goes back to pairing mode), then delete it from the node table.
 * 0 = started, 1 = another reset is running, -1 = no node entry (no device key). The result comes as a status. */
int tmesh_core_node_reset(uint16_t addr);
/* Put a lamp that is still paired but missing from the node table back into it (the stack sends nothing to an address
 * without an entry). Its device key is unknown, so it cannot be configured or reset over the mesh. 0 = done or
 * already there. */
int tmesh_core_restore_node(uint16_t addr, const uint8_t mac[6]);

#ifdef USE_TUYA_MESH_WEB
/* ------------------------------------------------------------ for the web page */
#define TMESH_MAX_NODES 12 /* CONFIG_BLE_MESH_MAX_PROV_NODES (__init__.py) */

typedef enum {
  TMESH_OBS_FOUND,   /* mac + rssi: an advert of a lamp in pairing mode (every advert, not thinned out) */
  TMESH_OBS_ANSWER,  /* addr: a message from the lamp (reply, publication or vendor message) */
  TMESH_OBS_TIMEOUT, /* addr: a state query got no reply; radio_deaf: a proxy connect was under way meanwhile */
} tmesh_obs_t;
typedef struct {
  tmesh_obs_t kind;
  uint16_t addr;
  uint8_t mac[6];
  int8_t rssi;
  bool radio_deaf;
} tmesh_observation_t;
/* Called on the Bluetooth task. */
typedef void (*tmesh_observer_cb_t)(const tmesh_observation_t *o, void *ctx);
/* NULL turns the observations off (the page is closed). */
void tmesh_core_set_observer(tmesh_observer_cb_t cb, void *ctx);

typedef struct {
  uint16_t addr;
  uint8_t mac[6];
  bool has_key; /* the board has the lamp's device key (configuration and reset over the mesh possible) */
} tmesh_node_info_t;
/* The provisioner's node table, up to max entries; returns how many were written. */
size_t tmesh_core_nodes(tmesh_node_info_t *out, size_t max);
/* Delete a node record only (the lamp keeps its keys; the hub never calls this for a node in a slot). It is also
 * forgotten as configured or given up, so pairing that lamp again works. Returns the stack's error code. */
int tmesh_core_node_delete(uint16_t addr);
/* A command chain or a reset to this lamp is under way. */
bool tmesh_core_cmd_busy(uint16_t addr);

typedef struct {
  bool active;
  uint8_t index, total, ok, failed;
} tmesh_progress_t;
/* The provisioning queue. */
void tmesh_core_progress(tmesh_progress_t *out);
#endif

#ifdef __cplusplus
}
#endif
