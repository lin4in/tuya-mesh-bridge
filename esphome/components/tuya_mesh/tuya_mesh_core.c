/*
 * BLE Mesh provisioner core for the ESPHome "tuya_mesh" component (ESP-IDF 5.5.6, Bluedroid esp_ble_mesh).
 * Pairs and configures Tuya SIG Mesh lamps and sends them commands; see docs/protocol.md.
 * The init sequence follows ciriousjoker/esphome_tmallgenie_xr1840wx2 (MIT).
 */
#include "tuya_mesh_core.h"

#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#include "esp_bt.h"
#include "esp_bt_device.h"
#include "esp_bt_main.h"
#include "esp_err.h"
#include "esp_gatt_common_api.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "mbedtls/sha256.h"

#include "esp_ble_mesh_common_api.h"
#include "esp_ble_mesh_config_model_api.h"
#include "esp_ble_mesh_defs.h"
#include "esp_ble_mesh_generic_model_api.h"
#include "esp_ble_mesh_lighting_model_api.h"
#include "esp_ble_mesh_networking_api.h"
#include "esp_ble_mesh_provisioning_api.h"
#include "esp_ble_mesh_proxy_api.h"
#include "rpl.h" /* bt_mesh_rpl_reset_single(): ESP-IDF internal, like pvnr_mgmt.h */

static const char *TAG = "tuya_mesh_core";

/* The ESPHome build sets CONFIG_LOG_DEFAULT_LEVEL=ERROR with maximum==default, so ESP_LOGI/W are
 * compiled out. Call esp_log_write directly so our messages always reach the logger. */
#define TLOG(letter, fmt, ...) \
  esp_log_write(ESP_LOG_INFO, TAG, #letter " (%" PRIu32 ") %s: " fmt "\n", esp_log_timestamp(), TAG, ##__VA_ARGS__)
#define TLOGI(fmt, ...) TLOG(I, fmt, ##__VA_ARGS__)
#define TLOGW(fmt, ...) TLOG(W, fmt, ##__VA_ARGS__)
#define TLOGE(fmt, ...) TLOG(E, fmt, ##__VA_ARGS__)

/* The provisioner's node table (esp_ble_mesh_provisioner_get_node_table_entry) has this many entries. Deleting a node
 * leaves a NULL gap until the next boot, so scans cover the whole table, not just the first "node count" entries. */
#define NODE_TABLE_LEN CONFIG_BLE_MESH_MAX_PROV_NODES

#define CID_ESP 0x02E5
#define NET_IDX 0x0000
#define APP_IDX 0x0000
#define OWN_ADDR 0x0001
#define FIRST_NODE_ADDR 0x0005

#define MID_ONOFF_SRV 0x1000
#define MID_LEVEL_SRV 0x1002
#define MID_LIGHTNESS_SRV 0x1300
#define MID_CTL_SRV 0x1303
#define MID_CTL_TEMP_SRV 0x1306
#define MID_ONOFF_CLI 0x1001
#define MID_LIGHTNESS_CLI 0x1302
#define MID_CTL_CLI 0x1305

static tmesh_event_cb_t g_ev_cb;
static tmesh_state_cb_t g_state_cb;
static void *g_ctx;

static uint8_t g_app_key[16];
static uint8_t g_dev_uuid[16] = {0xdd, 0xdd};
static uint8_t g_tid;

static volatile bool g_want_set;
static volatile bool g_prov_busy; /* provisioning window open: keep the radio free of proxy connections */
static uint8_t g_want_mac[6];
static int64_t g_want_deadline_us;

static void emit(tmesh_event_t ev, uint16_t addr, uint8_t caps, const char *text) {
  if (g_ev_cb) g_ev_cb(ev, addr, caps, text, g_ctx);
}

static void status(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void status(const char *fmt, ...) {
  char buf[96];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  TLOGI("%s", buf);
  emit(TMESH_EV_STATUS, 0, 0, buf);
}

#ifdef USE_TUYA_MESH_WEB
/* Observations for the web page (which lamps answer, which are in pairing mode); off while the page is closed. */
static tmesh_observer_cb_t g_obs_cb;
static void *g_obs_ctx;
static bool radio_deaf(void);

void tmesh_core_set_observer(tmesh_observer_cb_t cb, void *ctx) {
  g_obs_ctx = ctx;
  g_obs_cb = cb;
}

static void observe(tmesh_obs_t kind, uint16_t addr, const uint8_t *mac, int8_t rssi) {
  const tmesh_observer_cb_t cb = g_obs_cb;
  if (cb == NULL) return;
  tmesh_observation_t o;
  memset(&o, 0, sizeof(o));
  o.kind = kind;
  o.addr = addr;
  if (mac != NULL) memcpy(o.mac, mac, 6);
  o.rssi = rssi;
  o.radio_deaf = kind == TMESH_OBS_TIMEOUT && radio_deaf();
  cb(&o, g_obs_ctx);
}
#define OBSERVE(kind, addr, mac, rssi) observe((kind), (addr), (mac), (rssi))
#else
#define OBSERVE(kind, addr, mac, rssi) ((void) 0)
#endif

/* ------------------------------------------------------------ mesh objects */
/* Our own messages go out 5 times (4 retransmissions): the new lamps miss many single sends. */
static esp_ble_mesh_cfg_srv_t config_server = {
    .net_transmit = ESP_BLE_MESH_TRANSMIT(4, 20),
    .relay = ESP_BLE_MESH_RELAY_DISABLED,
    .relay_retransmit = ESP_BLE_MESH_TRANSMIT(2, 20),
    .beacon = ESP_BLE_MESH_BEACON_ENABLED,
    .gatt_proxy = ESP_BLE_MESH_GATT_PROXY_NOT_SUPPORTED,
    .default_ttl = 7,
};
static esp_ble_mesh_client_t cfg_client, onoff_client, lightness_client, ctl_client;

ESP_BLE_MESH_MODEL_PUB_DEFINE(onoff_pub, 2 + 3, ROLE_PROVISIONER);
ESP_BLE_MESH_MODEL_PUB_DEFINE(lightness_pub, 2 + 5, ROLE_PROVISIONER);
ESP_BLE_MESH_MODEL_PUB_DEFINE(ctl_pub, 2 + 9, ROLE_PROVISIONER);

static esp_ble_mesh_model_t root_models[] = {
    ESP_BLE_MESH_MODEL_CFG_SRV(&config_server),
    ESP_BLE_MESH_MODEL_CFG_CLI(&cfg_client),
    ESP_BLE_MESH_MODEL_GEN_ONOFF_CLI(&onoff_pub, &onoff_client),
    ESP_BLE_MESH_MODEL_LIGHT_LIGHTNESS_CLI(&lightness_pub, &lightness_client),
    ESP_BLE_MESH_MODEL_LIGHT_CTL_CLI(&ctl_pub, &ctl_client),
};
#define M_CFG (&root_models[1])
#define M_ONOFF (&root_models[2])
#define M_LIGHTNESS (&root_models[3])
#define M_CTL (&root_models[4])

/* Tuya vendor model. After they get the AppKey the Tuya lamps (vendor model 07D0:0004) ask for the time over it;
 * left unanswered they drop the proxy link and ~30 s after provisioning they go back to unprovisioned (seen in the
 * logs). We keep a vendor model of our own to receive their requests and to push the time.
 * Wire format from svyourmom/tuya-ble-mesh (MIT): opcode CA D0 07 (write unack), frame
 * [cmd 0x02 = timestamp][len 8][unix time u32 BE][tz hours s8][00 00 00]. */
#define CID_TUYA 0x07D0
#define MID_TUYA_CLI 0x0005
#define TUYA_OP(b) ESP_BLE_MESH_MODEL_OP_3((b), CID_TUYA)
#define TUYA_RX(b) ESP_BLE_MESH_MODEL_OP(TUYA_OP(b), 0)
static esp_ble_mesh_model_op_t tuya_ops[] = {
    TUYA_RX(0xC0), TUYA_RX(0xC1), TUYA_RX(0xC2), TUYA_RX(0xC3), TUYA_RX(0xC4), TUYA_RX(0xC5), TUYA_RX(0xC6),
    TUYA_RX(0xC7), TUYA_RX(0xC8), TUYA_RX(0xC9), TUYA_RX(0xCA), TUYA_RX(0xCB), TUYA_RX(0xCC), TUYA_RX(0xCD),
    TUYA_RX(0xCE), TUYA_RX(0xCF), TUYA_RX(0xD0), TUYA_RX(0xD1), TUYA_RX(0xD2), TUYA_RX(0xD3), TUYA_RX(0xD4),
    TUYA_RX(0xD5), TUYA_RX(0xD6), TUYA_RX(0xD7), TUYA_RX(0xD8), TUYA_RX(0xD9), TUYA_RX(0xDA), TUYA_RX(0xDB),
    TUYA_RX(0xDC), TUYA_RX(0xDD), TUYA_RX(0xDE), TUYA_RX(0xDF), ESP_BLE_MESH_MODEL_OP_END,
};
static esp_ble_mesh_model_t vnd_models[] = {ESP_BLE_MESH_VENDOR_MODEL(CID_TUYA, MID_TUYA_CLI, tuya_ops, NULL, NULL)};
#define M_TUYA (&vnd_models[0])

static esp_ble_mesh_elem_t elements[] = {ESP_BLE_MESH_ELEMENT(0, root_models, vnd_models)};
static esp_ble_mesh_comp_t composition = {.cid = CID_ESP, .element_count = 1, .elements = elements};
static esp_ble_mesh_prov_t provision = {
    .uuid = g_dev_uuid, /* required when CONFIG_BLE_MESH_NODE=y, else bt_mesh_prov_init asserts */
    .prov_uuid = g_dev_uuid,
    .prov_unicast_addr = OWN_ADDR,
    .prov_start_address = FIRST_NODE_ADDR,
    .prov_attention = 0x00,
    .prov_algorithm = 0x00,
    .prov_pub_key_oob = 0x00,
    .prov_static_oob_val = NULL,
    .prov_static_oob_len = 0x00,
    .flags = 0x00,
    .iv_index = 0x00,
};

static bool g_proxy_conn;
static void fill_common(esp_ble_mesh_client_common_param_t *c, esp_ble_mesh_model_t *model, uint32_t opcode,
                        uint16_t addr, bool use_app_key) {
  memset(c, 0, sizeof(*c));
  c->opcode = opcode;
  c->model = model;
  c->ctx.net_idx = NET_IDX;
  c->ctx.app_idx = use_app_key ? APP_IDX : 0x0000;
  c->ctx.addr = addr;
  c->ctx.send_ttl = 7;
  c->ctx.send_rel = false;
  /* Configuration messages: the new single-element lamps answer within 0.1-0.5 s of a message that reaches them, but
   * many first sends are lost (log 2026-11-27: with 3 s the 30 s pairing window ran out during the binds), so retry
   * after 1.2 s. Segmented messages (AppKey Add) get a longer timeout from the stack. The first lamp type (6 elements)
   * needed ~4 s per reply: it is already set up. */
  /* Lamp commands and queries: the lamps answer in ~70 ms when the message reaches them; lost ones are sent again
   * (command chain below), so do not wait the stack's default 4 s. */
  c->msg_timeout = use_app_key ? 1500 : 1200;
  c->msg_role = ROLE_PROVISIONER;
}

/* ------------------------------------------------------- Tuya vendor model */
static int tuya_tz_hours(time_t now) {
  struct tm g, l;
  gmtime_r(&now, &g);
  localtime_r(&now, &l);
  int dd = l.tm_yday - g.tm_yday;
  if (dd > 1) dd = -1; /* year wrap */
  else if (dd < -1) dd = 1;
  int tz = dd * 24 + l.tm_hour - g.tm_hour;
  return (tz < -12 || tz > 14) ? 0 : tz;
}

static void tuya_send(uint16_t addr, uint8_t op, const uint8_t *d, uint16_t n) {
  esp_ble_mesh_msg_ctx_t ctx;
  memset(&ctx, 0, sizeof(ctx));
  ctx.net_idx = NET_IDX;
  ctx.app_idx = APP_IDX;
  ctx.addr = addr;
  ctx.send_ttl = 7;
  int e = esp_ble_mesh_server_model_send_msg(M_TUYA, &ctx, TUYA_OP(op), n, (uint8_t *) d);
  if (e) TLOGW("tuya: send 0x%02X to 0x%04X failed: %d", (unsigned) op, (unsigned) addr, e);
}

/* The lamps ask for the time with CA D0 07 "02 0b 6b ff ff ff ff 00 00 00 .." broadcast to 0xFFFF about once a second.
 * Tuya does not document the reply; the "02 08 <u32 BE> <tz> 00 00 00" layout of svyourmom/tuya-ble-mesh is ignored by
 * these lamps. So each request gets the next of several layouts (the ones magmu/tuya-ble-mesh tries, plus two that
 * mirror the request), on the WRITE_UNACK (CA) and the DATA (CD) opcode; the log shows which one stops the requests.
 * Layouts: 0 u32 BE + tz h + 000 | 1 u32 BE + tz 1/100 h (s16 BE) | 2 13 ASCII ms digits + tz 1/100 h |
 * 3 u32 LE + tz h | 4 calendar: year BE, mon, day, h, min, s, weekday (Sun=0) + tz 1/100 h | 5 local u32 BE |
 * 6 6b + u32 BE + 6 x 00 | 7 u32 BE + tz h + 6 x 00 (11 bytes, like the request) */
/* Off: the lamps do not ask on their own; their "02 0b 6b ff.." frames came back as answers to our time frames
 * (the 6b is the top byte of our unix time), so replying to them only made a message loop. */
#define TUYA_TIME_REPLY 0
#define TUYA_NV 16
static const uint8_t k_tv_order[TUYA_NV] = {4, 6, 1, 3, 5, 0, 7, 2, 4 | 8, 6 | 8, 1 | 8, 3 | 8, 5 | 8, 0 | 8, 7 | 8, 2 | 8};
static unsigned g_tv; /* next entry of k_tv_order; not reset between lamps so that several lamps cover all of them */

static uint16_t tuya_time_frame(int layout, uint8_t *d) {
  const time_t now = time(NULL);
  const uint32_t t = (uint32_t) now;
  const int tz = tuya_tz_hours(now);
  const int16_t tzc = (int16_t) (tz * 100);
  uint8_t *p = d + 2;
  switch (layout) {
    case 0:
      *p++ = t >> 24, *p++ = t >> 16, *p++ = t >> 8, *p++ = t, *p++ = (uint8_t) (int8_t) tz, *p++ = 0, *p++ = 0, *p++ = 0;
      break;
    case 1:
      *p++ = t >> 24, *p++ = t >> 16, *p++ = t >> 8, *p++ = t, *p++ = (uint16_t) tzc >> 8, *p++ = (uint8_t) tzc;
      break;
    case 2: {
      char ms[16];
      snprintf(ms, sizeof(ms), "%010" PRIu32 "000", t);
      memcpy(p, ms, 13);
      p += 13;
      *p++ = (uint16_t) tzc >> 8, *p++ = (uint8_t) tzc;
      break;
    }
    case 3:
      *p++ = t, *p++ = t >> 8, *p++ = t >> 16, *p++ = t >> 24, *p++ = (uint8_t) (int8_t) tz;
      break;
    case 4: {
      struct tm l;
      localtime_r(&now, &l);
      const int y = l.tm_year + 1900;
      *p++ = y >> 8, *p++ = y, *p++ = l.tm_mon + 1, *p++ = l.tm_mday, *p++ = l.tm_hour, *p++ = l.tm_min, *p++ = l.tm_sec;
      *p++ = l.tm_wday, *p++ = (uint16_t) tzc >> 8, *p++ = (uint8_t) tzc;
      break;
    }
    case 5: {
      const uint32_t lt = t + (uint32_t) (tz * 3600);
      *p++ = lt >> 24, *p++ = lt >> 16, *p++ = lt >> 8, *p++ = lt;
      break;
    }
    case 6:
      *p++ = 0x6b, *p++ = t >> 24, *p++ = t >> 16, *p++ = t >> 8, *p++ = t;
      for (int i = 0; i < 6; i++) *p++ = 0;
      break;
    case 7: /* the request's shape (11 bytes) with the time first: its "6b" may be the top byte of a unix time */
      *p++ = t >> 24, *p++ = t >> 16, *p++ = t >> 8, *p++ = t, *p++ = (uint8_t) (int8_t) tz;
      for (int i = 0; i < 6; i++) *p++ = 0;
      break;
  }
  d[0] = 0x02;
  d[1] = (uint8_t) (p - d - 2);
  return (uint16_t) (p - d);
}

static int tuya_send_time(uint16_t addr, const char *why) {
  const uint8_t v = k_tv_order[g_tv++ % TUYA_NV];
  const uint8_t op = (v & 8) ? 0xCD : 0xCA;
  uint8_t d[24];
  const uint16_t n = tuya_time_frame(v & 7, d);
  tuya_send(addr, op, d, n);
  TLOGI("tuya: time reply layout %d op %02X len %u -> 0x%04X (%s)", v & 7, (unsigned) op, (unsigned) n, (unsigned) addr, why);
  return v;
}

/* Asks the lamp to report all its data points (Tuya READ, DP id 0), as the Tuya app does after pairing. */
static void tuya_dp_query(uint16_t addr) {
  static const uint8_t q[3] = {0x01, 0x01, 0x00};
  tuya_send(addr, 0xCC, q, sizeof(q));
  TLOGI("tuya: DP query -> 0x%04X", (unsigned) addr);
}

/* Who is asking for the time, to report the layout after which a lamp stopped asking. */
static struct {
  uint16_t addr;
  int n;
  int64_t last_us;
  int last_v, prev_v;
  bool reported;
} g_ask;
static esp_timer_handle_t g_ask_timer;

static void ask_cb(void *arg) {
  (void) arg;
  if (g_ask.addr == 0 || g_ask.reported || g_ask.n < 3) return;
  if (esp_timer_get_time() - g_ask.last_us < 8000000LL || !g_proxy_conn) return;
  g_ask.reported = true;
  status("lamp 0x%04X stopped asking for the time; last replies: layout %d op %02X, layout %d op %02X", g_ask.addr,
         g_ask.last_v & 7, (g_ask.last_v & 8) ? 0xCD : 0xCA, g_ask.prev_v & 7, (g_ask.prev_v & 8) ? 0xCD : 0xCA);
}

static void tuya_model_cb(esp_ble_mesh_model_cb_event_t event, esp_ble_mesh_model_cb_param_t *param) {
  if (event == ESP_BLE_MESH_MODEL_OPERATION_EVT) {
    const esp_ble_mesh_msg_ctx_t *ctx = param->model_operation.ctx;
    const uint8_t *m = param->model_operation.msg;
    const uint16_t len = param->model_operation.length;
    OBSERVE(TMESH_OBS_ANSWER, ctx->addr, NULL, 0);
    char hex[24 * 3 + 1];
    size_t n = 0;
    hex[0] = 0;
    for (uint16_t i = 0; i < len && i < 24; i++) n += snprintf(hex + n, sizeof(hex) - n, "%02x ", m[i]);
    TLOGI("tuya: rx op=0x%06" PRIX32 " src=0x%04X dst=0x%04X len=%u: %s", param->model_operation.opcode,
          (unsigned) ctx->addr, (unsigned) ctx->recv_dst, (unsigned) len, hex);
    if (!TUYA_TIME_REPLY || len < 1 || m[0] != 0x02) return;
    const int64_t now = esp_timer_get_time();
    if (g_ask.addr != ctx->addr) {
      memset(&g_ask, 0, sizeof(g_ask));
      g_ask.addr = ctx->addr;
      g_ask.last_v = g_ask.prev_v = -1;
    } else if (now - g_ask.last_us < 1500000LL) {
      return; /* about one request a second: answer every other one, the link is busy with the configuration */
    }
    g_ask.n++;
    g_ask.last_us = now;
    g_ask.reported = false;
    g_ask.prev_v = g_ask.last_v;
    g_ask.last_v = tuya_send_time(ctx->addr, "lamp asked");
    if (g_ask_timer == NULL) {
      const esp_timer_create_args_t a = {.callback = ask_cb, .name = "tmesh_ask"};
      if (esp_timer_create(&a, &g_ask_timer) == ESP_OK) esp_timer_start_periodic(g_ask_timer, 2000000ULL);
    }
  } else if (event == ESP_BLE_MESH_MODEL_SEND_COMP_EVT) {
    if (param->model_send_comp.err_code)
      TLOGW("tuya: send op=0x%06" PRIX32 " failed: %d", param->model_send_comp.opcode, param->model_send_comp.err_code);
  }
}

/* --------------------------------------------------------------- sending */
static int send_onoff(uint16_t addr, bool on, uint8_t tid) {
  esp_ble_mesh_client_common_param_t c;
  esp_ble_mesh_generic_client_set_state_t s = {0};
  fill_common(&c, M_ONOFF, ESP_BLE_MESH_MODEL_OP_GEN_ONOFF_SET, addr, true);
  s.onoff_set.op_en = false;
  s.onoff_set.onoff = on ? 1 : 0;
  s.onoff_set.tid = tid;
  return esp_ble_mesh_generic_client_set_state(&c, &s);
}

static int send_lightness(uint16_t addr, uint16_t lightness, uint8_t tid) {
  esp_ble_mesh_client_common_param_t c;
  esp_ble_mesh_light_client_set_state_t s = {0};
  fill_common(&c, M_LIGHTNESS, ESP_BLE_MESH_MODEL_OP_LIGHT_LIGHTNESS_SET, addr, true);
  s.lightness_set.op_en = false;
  s.lightness_set.lightness = lightness;
  s.lightness_set.tid = tid;
  return esp_ble_mesh_light_client_set_state(&c, &s);
}

static int send_ctl(uint16_t addr, uint16_t lightness, uint16_t temp, uint8_t tid) {
  esp_ble_mesh_client_common_param_t c;
  esp_ble_mesh_light_client_set_state_t s = {0};
  fill_common(&c, M_CTL, ESP_BLE_MESH_MODEL_OP_LIGHT_CTL_SET, addr, true);
  s.ctl_set.op_en = false;
  s.ctl_set.ctl_lightness = lightness;
  s.ctl_set.ctl_temperature = temp;
  s.ctl_set.ctl_delta_uv = 0;
  s.ctl_set.tid = tid;
  return esp_ble_mesh_light_client_set_state(&c, &s);
}

static int send_ctl_temp(uint16_t addr, uint16_t temp, uint8_t tid) {
  esp_ble_mesh_client_common_param_t c;
  esp_ble_mesh_light_client_set_state_t t = {0};
  fill_common(&c, M_CTL, ESP_BLE_MESH_MODEL_OP_LIGHT_CTL_TEMPERATURE_SET, addr, true);
  t.ctl_temperature_set.op_en = false;
  t.ctl_temperature_set.ctl_temperature = temp;
  t.ctl_temperature_set.ctl_delta_uv = 0;
  t.ctl_temperature_set.tid = tid;
  return esp_ble_mesh_light_client_set_state(&c, &t);
}

/* One command to a lamp is a short chain of acknowledged messages, one at a time (the stack refuses a second message
 * to the same destination while one is outstanding: "Busy sending message", err -16). Each step is sent again with
 * the same TID, so the lamp applies it once, when no status comes back, up to SEQ_TRIES times: the new lamps miss
 * many single sends (2026-11-27: colour changes and even on/off were lost). Steps: OnOff (always for "off"; for "on"
 * only if the lamp was not known to be on), Lightness, CTL Temperature Set, and CTL Set only if the CTL Temperature
 * Set was not answered (the new lamps never answered CTL Set although they applied it). Each lamp has its own chain,
 * so a group command reaches every lamp; a newer command to the same lamp replaces its pending chain. */
#define SEQ_N 16
#define SEQ_TRIES 3
enum { SEQ_ONOFF, SEQ_LIGHTNESS, SEQ_CTL_TEMP, SEQ_CTL, SEQ_END };
static const char *const SEQ_NAME[] = {"onoff", "lightness", "ctl-temperature", "ctl"};
typedef struct {
  uint16_t addr, light, temp;
  uint32_t op; /* opcode of the step in flight */
  uint8_t caps, step, tries, tid, busy;
  bool active, on, need_onoff, temp_acked, resend; /* resend: after a busy refusal, not counted as a try */
  esp_timer_handle_t timer;
} seq_t;
static seq_t g_seq[SEQ_N];
static uint16_t g_on_addr[16];
static bool g_on_val[16];

static void set_known_on(uint16_t addr, bool on) {
  for (int i = 0; i < 16; i++)
    if (g_on_addr[i] == addr || g_on_addr[i] == 0) {
      g_on_addr[i] = addr;
      g_on_val[i] = on;
      return;
    }
}
static bool known_on(uint16_t addr) {
  for (int i = 0; i < 16; i++)
    if (g_on_addr[i] == addr) return g_on_val[i];
  return false;
}

static bool seq_needed(const seq_t *s, uint8_t step) {
  switch (step) {
    case SEQ_ONOFF: return s->need_onoff;
    case SEQ_LIGHTNESS: return s->on && (s->caps & TMESH_CAP_LIGHTNESS);
    case SEQ_CTL_TEMP: return s->on && (s->caps & TMESH_CAP_CTL);
    case SEQ_CTL: return s->on && (s->caps & TMESH_CAP_CTL) && !s->temp_acked;
    default: return false;
  }
}

static void seq_send(seq_t *s) {
  int e = ESP_FAIL;
  switch (s->step) {
    case SEQ_ONOFF:
      s->op = ESP_BLE_MESH_MODEL_OP_GEN_ONOFF_SET;
      e = send_onoff(s->addr, s->on, s->tid);
      break;
    case SEQ_LIGHTNESS:
      s->op = ESP_BLE_MESH_MODEL_OP_LIGHT_LIGHTNESS_SET;
      e = send_lightness(s->addr, s->light, s->tid);
      break;
    case SEQ_CTL_TEMP:
      s->op = ESP_BLE_MESH_MODEL_OP_LIGHT_CTL_TEMPERATURE_SET;
      e = send_ctl_temp(s->addr, s->temp, s->tid);
      break;
    case SEQ_CTL:
      s->op = ESP_BLE_MESH_MODEL_OP_LIGHT_CTL_SET;
      e = send_ctl(s->addr, s->light, s->temp, s->tid);
      break;
  }
  TLOGI("seq 0x%04X %s try %u tid %u light=%u temp=%u -> err=%d", s->addr, SEQ_NAME[s->step], (unsigned) s->tries,
        (unsigned) s->tid, (unsigned) s->light, (unsigned) s->temp, e);
  esp_timer_stop(s->timer);
  /* fallback if the stack reports nothing; a send error is retried sooner */
  esp_timer_start_once(s->timer, e ? 400 * 1000 : 4000 * 1000);
}

/* Go to the next needed step (a new TID) or finish. */
static void seq_advance(seq_t *s) {
  esp_timer_stop(s->timer);
  while (++s->step < SEQ_END)
    if (seq_needed(s, s->step)) {
      s->tid = g_tid++;
      s->tries = 1;
      s->busy = 0;
      s->resend = false;
      seq_send(s);
      return;
    }
  s->active = false;
}

static void seq_retry(seq_t *s) {
  if (!s->active) return;
  if (s->tries >= SEQ_TRIES) {
    TLOGW("seq 0x%04X %s: no answer after %d tries", s->addr, SEQ_NAME[s->step], SEQ_TRIES);
    seq_advance(s);
    return;
  }
  s->tries++;
  seq_send(s);
}

static void seq_timer_cb(void *arg) {
  seq_t *s = (seq_t *) arg;
  if (s->active && s->resend) {
    s->resend = false;
    seq_send(s);
  } else {
    seq_retry(s);
  }
}

static seq_t *seq_find(uint16_t addr) {
  for (int i = 0; i < SEQ_N; i++)
    if (g_seq[i].active && g_seq[i].addr == addr) return &g_seq[i];
  return NULL;
}
static bool seq_busy(uint16_t addr) { return seq_find(addr) != NULL; }

enum { SEQ_EV_OK, SEQ_EV_TIMEOUT, SEQ_EV_ERR };
/* From the client callbacks: the outcome of a message to addr. Messages that are not the chain's step (queries) are
 * ignored. */
static void seq_on_event(uint16_t addr, uint32_t op, int ev) {
  seq_t *s = seq_find(addr);
  if (s == NULL || op != s->op) return;
  if (ev == SEQ_EV_OK) {
    if (s->step == SEQ_CTL_TEMP) s->temp_acked = true;
    seq_advance(s);
  } else if (ev == SEQ_EV_TIMEOUT) {
    seq_retry(s);
  } else if (++s->busy <= 10) { /* not sent (busy with another message to this lamp): send again shortly */
    s->resend = true;
    esp_timer_stop(s->timer);
    esp_timer_start_once(s->timer, 400 * 1000);
  } else {
    seq_retry(s);
  }
}

int tmesh_core_set(uint16_t addr, uint8_t caps, bool on, uint16_t lightness, uint16_t kelvin) {
  seq_t *s = NULL;
  for (int i = 0; i < SEQ_N && s == NULL; i++)
    if (g_seq[i].addr == addr) s = &g_seq[i]; /* the lamp's own chain, pending or not */
  for (int i = 0; i < SEQ_N && s == NULL; i++)
    if (!g_seq[i].active) s = &g_seq[i];
  if (s == NULL) {
    TLOGW("set 0x%04X: no free command chain", addr);
    return ESP_ERR_NO_MEM;
  }
  if (s->timer == NULL) {
    esp_timer_create_args_t a = {.callback = seq_timer_cb, .arg = s, .name = "tmesh_seq"};
    if (esp_timer_create(&a, &s->timer) != ESP_OK) return ESP_FAIL;
  }
  esp_timer_stop(s->timer);
  s->addr = addr;
  s->caps = caps;
  s->on = on;
  s->light = lightness;
  s->temp = kelvin;
  s->need_onoff = !on || !known_on(addr);
  s->temp_acked = false;
  set_known_on(addr, on);
  TLOGI("set 0x%04X on=%d lightness=%u temp=%u caps=0x%02X proxy=%d", addr, on, (unsigned) lightness,
        (unsigned) kelvin, caps, (int) g_proxy_conn);
  s->active = true;
  s->step = (uint8_t) -1; /* seq_advance starts at the first needed step */
  seq_advance(s);
  return ESP_OK;
}

/* CTL Temperature Range of each lamp, read once per boot after its first CTL Get. The new Tuya lamps spread the whole
 * range over their warm..cold white (2026-11-27: 20000 was their coldest, 6499 sent as is gave neutral white), so the
 * hub maps the light's kelvin scale onto this range. Unknown range = the Mesh default 800..20000. */
#define RANGE_N 16
static struct {
  uint16_t addr, lo, hi;
  uint8_t sent; /* range queries sent (limited with the web page, see range_query) */
  bool asked, known;
} g_range[RANGE_N];

static int range_idx(uint16_t addr, bool create) {
  for (int i = 0; i < RANGE_N; i++)
    if (g_range[i].addr == addr) return i;
  if (!create) return -1;
  for (int i = 0; i < RANGE_N; i++)
    if (g_range[i].addr == 0) {
      g_range[i].addr = addr;
      return i;
    }
  return -1;
}

bool tmesh_core_ctl_range(uint16_t addr, uint16_t *lo, uint16_t *hi) {
  const int i = range_idx(addr, false);
  const bool known = i >= 0 && g_range[i].known;
  *lo = known ? g_range[i].lo : 800;
  *hi = known ? g_range[i].hi : 20000;
  return known;
}

static void range_query(uint16_t addr) {
  const int i = range_idx(addr, true);
  if (i < 0 || g_range[i].asked) return;
#ifdef USE_TUYA_MESH_WEB
  /* The lamps have never answered this (2026-11-27), and with the web page asking every lamp for its state a range
   * query after each reply would double the traffic: two queries sent per lamp and boot are enough. */
  if (g_range[i].sent >= 2) return;
#endif
  g_range[i].asked = true;
  esp_ble_mesh_client_common_param_t c;
  esp_ble_mesh_light_client_get_state_t g = {0};
  fill_common(&c, M_CTL, ESP_BLE_MESH_MODEL_OP_LIGHT_CTL_TEMPERATURE_RANGE_GET, addr, true);
  const int e = esp_ble_mesh_light_client_get_state(&c, &g);
  if (e) g_range[i].asked = false; /* e.g. busy with a command: ask after the next CTL Get */
  else if (g_range[i].sent < 255) g_range[i].sent++;
  TLOGI("ctl range query -> 0x%04X err=%d", (unsigned) addr, e);
}

int tmesh_core_query(uint16_t addr, uint8_t caps) {
  esp_ble_mesh_client_common_param_t c;
  int e = 0;
  if (caps & TMESH_CAP_CTL) {
    esp_ble_mesh_light_client_get_state_t g = {0};
    fill_common(&c, M_CTL, ESP_BLE_MESH_MODEL_OP_LIGHT_CTL_GET, addr, true);
    e = esp_ble_mesh_light_client_get_state(&c, &g);
  } else if (caps & TMESH_CAP_LIGHTNESS) {
    esp_ble_mesh_light_client_get_state_t g = {0};
    fill_common(&c, M_LIGHTNESS, ESP_BLE_MESH_MODEL_OP_LIGHT_LIGHTNESS_GET, addr, true);
    e = esp_ble_mesh_light_client_get_state(&c, &g);
  } else {
    esp_ble_mesh_generic_client_get_state_t g = {0};
    fill_common(&c, M_ONOFF, ESP_BLE_MESH_MODEL_OP_GEN_ONOFF_GET, addr, true);
    e = esp_ble_mesh_generic_client_get_state(&c, &g);
  }
  if (e) TLOGW("query 0x%04X failed: %d", addr, e);
  return e;
}

/* ------------------------------------- configuring a freshly provisioned node */
typedef struct {
  uint16_t elem, model, company; /* company = ESP_BLE_MESH_CID_NVAL for SIG models */
} bind_item_t;
static bind_item_t bind_q[24];
static int bind_n, bind_i;
static uint16_t cfg_addr;
static uint8_t cfg_caps;
static int cfg_retry;
static bool cfg_comp_done, cfg_appkey_done;
static void q_config_done(bool ok); /* provisioning queue: one lamp is provisioned AND configured before the next */
static bool g_q_active; /* provisioning queue running (defined with the queue below) */
static enum { CFG_IDLE, CFG_COMP, CFG_APPKEY, CFG_BIND, CFG_COMP2, CFG_PUB, CFG_NTX } cfg_step = CFG_IDLE;
/* Publication of these models goes to us, as the Tuya app does ("publication model" step of its pairing). */
static bind_item_t pub_q[4];
static int pub_n, pub_i;

/* Addresses already configured (restored from the slot table by the hub, plus those done in this boot) and
 * addresses given up on in this boot. Provisioned nodes in the mesh stack that are in neither list get their
 * configuration resumed as soon as a proxy connection is ready. */
static uint16_t g_known[24], g_skip[8];
static int g_known_n, g_skip_n;
static bool g_proxy_conn;
static bool resume_pending_config(void);

static bool addr_in(const uint16_t *a, int n, uint16_t v) {
  for (int i = 0; i < n; i++)
    if (a[i] == v) return true;
  return false;
}
/* Forget the replay protection entries of a node's addresses. 2026-12-04: a lamp paired as 0x0034 had every reply
 * dropped ("BLE_MESH: Replay, Src 0x0034 ... Seq 0x006184") because the replay list already held a higher sequence
 * number for that address; Tuya lamps keep their sequence counter through a reset. A freshly paired or never
 * configured node has nothing to protect yet. */
static void rpl_forget(uint16_t addr, uint8_t elements) {
  for (uint8_t i = 0; i < elements; i++) bt_mesh_rpl_reset_single(addr + i, true);
}

static void mark_known(uint16_t v) {
  if (!addr_in(g_known, g_known_n, v) && g_known_n < (int) (sizeof(g_known) / sizeof(g_known[0]))) g_known[g_known_n++] = v;
}
static void mark_skip(uint16_t v) {
  if (!addr_in(g_skip, g_skip_n, v) && g_skip_n < (int) (sizeof(g_skip) / sizeof(g_skip[0]))) g_skip[g_skip_n++] = v;
}
void tmesh_core_mark_configured(uint16_t addr) { mark_known(addr); }

static void cfg_send_comp_step(int step) {
  esp_ble_mesh_client_common_param_t c;
  esp_ble_mesh_cfg_client_get_state_t g = {0};
  fill_common(&c, M_CFG, ESP_BLE_MESH_MODEL_OP_COMPOSITION_DATA_GET, cfg_addr, false);
  g.comp_data_get.page = 0x00;
  cfg_step = step;
  int e = esp_ble_mesh_config_client_get_state(&c, &g);
  if (e) TLOGE("comp data get failed: %d", e);
}
static void cfg_send_comp(void) { cfg_send_comp_step(CFG_COMP); }
static void cfg_send_appkey(void);

/* Configuration in Tuya's order: AppKey Add, Composition Data Get (to learn the models), Model App Bind of every
 * model, Composition Data Get again. Earlier builds read the composition first and the lamps went back to
 * unprovisioned 30 s after provisioning although every step succeeded. */
static void cfg_start(void) {
  cfg_comp_done = cfg_appkey_done = false;
  cfg_retry = 0;
  bind_n = bind_i = 0;
  cfg_send_appkey();
}

/* Tuya: "the configuration stage (AppKey, model binding, composition data) must be completed within 30 s after
 * provisioning", else the lamp drops the pairing. Tuya lists the Composition Data Get last, so it is sent again at the end. */
static void cfg_finish(void) {
  status("node 0x%04X configured, caps=0x%02X", cfg_addr, cfg_caps);
  cfg_step = CFG_IDLE;
  tuya_dp_query(cfg_addr);
  mark_known(cfg_addr);
  emit(TMESH_EV_NODE_READY, cfg_addr, cfg_caps, "");
  q_config_done(true);
  if (g_proxy_conn) resume_pending_config();
}

static void cfg_send_appkey(void) {
  esp_ble_mesh_client_common_param_t c;
  esp_ble_mesh_cfg_client_set_state_t s = {0};
  fill_common(&c, M_CFG, ESP_BLE_MESH_MODEL_OP_APP_KEY_ADD, cfg_addr, false);
  s.app_key_add.net_idx = NET_IDX;
  s.app_key_add.app_idx = APP_IDX;
  memcpy(s.app_key_add.app_key, g_app_key, 16);
  cfg_step = CFG_APPKEY;
  int e = esp_ble_mesh_config_client_set_state(&c, &s);
  if (e) TLOGE("app key add failed: %d", e);
}

/* After the bindings the Tuya app sets the models' publication and the network transmit state (the steps of its
 * pairing, from the error codes in Tuya's app SDK docs), then the lamp counts the pairing as done. */
static void cfg_send_ntx(void) {
  esp_ble_mesh_client_common_param_t c;
  esp_ble_mesh_cfg_client_set_state_t s = {0};
  fill_common(&c, M_CFG, ESP_BLE_MESH_MODEL_OP_NETWORK_TRANSMIT_SET, cfg_addr, false);
  s.net_transmit_set.net_transmit = ESP_BLE_MESH_TRANSMIT(2, 20);
  cfg_step = CFG_NTX;
  int e = esp_ble_mesh_config_client_set_state(&c, &s);
  if (e) TLOGE("net transmit set failed: %d", e);
}

static void cfg_send_pub(void) {
  if (pub_i >= pub_n) {
    cfg_send_ntx();
    return;
  }
  esp_ble_mesh_client_common_param_t c;
  esp_ble_mesh_cfg_client_set_state_t s = {0};
  fill_common(&c, M_CFG, ESP_BLE_MESH_MODEL_OP_MODEL_PUB_SET, cfg_addr, false);
  s.model_pub_set.element_addr = pub_q[pub_i].elem;
  s.model_pub_set.publish_addr = OWN_ADDR;
  s.model_pub_set.publish_app_idx = APP_IDX;
  s.model_pub_set.cred_flag = false;
  s.model_pub_set.publish_ttl = 7;
  s.model_pub_set.publish_period = 0;
  s.model_pub_set.publish_retransmit = ESP_BLE_MESH_PUBLISH_TRANSMIT(1, 50);
  s.model_pub_set.model_id = pub_q[pub_i].model;
  s.model_pub_set.company_id = pub_q[pub_i].company;
  cfg_step = CFG_PUB;
  int e = esp_ble_mesh_config_client_set_state(&c, &s);
  if (e) TLOGE("model pub set failed: %d", e);
}

static void cfg_send_bind(void) {
  if (bind_i >= bind_n) {
    pub_i = 0;
    cfg_send_pub();
    return;
  }
  esp_ble_mesh_client_common_param_t c;
  esp_ble_mesh_cfg_client_set_state_t s = {0};
  fill_common(&c, M_CFG, ESP_BLE_MESH_MODEL_OP_MODEL_APP_BIND, cfg_addr, false);
  s.model_app_bind.element_addr = bind_q[bind_i].elem;
  s.model_app_bind.model_app_idx = APP_IDX;
  s.model_app_bind.model_id = bind_q[bind_i].model;
  s.model_app_bind.company_id = bind_q[bind_i].company;
  cfg_step = CFG_BIND;
  int e = esp_ble_mesh_config_client_set_state(&c, &s);
  if (e) TLOGE("model bind failed: %d", e);
}

/* Composition data page 0: CID PID VID CRPL FEAT (5 x u16 LE), then per element:
 * LOC u16, NUMS u8, NUMV u8, NUMS x SIG model u16, NUMV x (cid u16 + id u16). */
static void parse_composition(const uint8_t *d, uint16_t len) {
  bind_n = bind_i = 0;
  pub_n = pub_i = 0;
  cfg_caps = 0;
  if (len < 10) return;
  uint16_t p = 10, elem = cfg_addr;
  char models[80];
  size_t mo = 0;
  models[0] = 0;
  while (p + 4 <= len) {
    uint8_t nums = d[p + 2], numv = d[p + 3];
    p += 4;
    for (int i = 0; i < nums && p + 2 <= len; i++, p += 2) {
      uint16_t m = d[p] | (d[p + 1] << 8);
      if (mo + 6 < sizeof(models)) mo += snprintf(models + mo, sizeof(models) - mo, "%04X ", m);
      const bool want = m > 0x0003; /* every model but the foundation ones (config, health): as the Tuya app does */
      switch (m) {
        case MID_ONOFF_SRV: cfg_caps |= TMESH_CAP_ONOFF; break;
        case MID_LIGHTNESS_SRV: cfg_caps |= TMESH_CAP_LIGHTNESS; break;
        case MID_CTL_SRV: cfg_caps |= TMESH_CAP_CTL; break;
        default: break;
      }
      if (want && bind_n < (int) (sizeof(bind_q) / sizeof(bind_q[0]))) {
        bind_q[bind_n].elem = elem;
        bind_q[bind_n].model = m;
        bind_q[bind_n].company = ESP_BLE_MESH_CID_NVAL;
        bind_n++;
      }
      if (m == MID_ONOFF_SRV && pub_n < (int) (sizeof(pub_q) / sizeof(pub_q[0]))) {
        pub_q[pub_n].elem = elem;
        pub_q[pub_n].model = m;
        pub_q[pub_n].company = ESP_BLE_MESH_CID_NVAL;
        pub_n++;
      }
    }
    for (int i = 0; i < numv && p + 4 <= len; i++, p += 4) {
      const uint16_t cid = d[p] | (d[p + 1] << 8), id = d[p + 2] | (d[p + 3] << 8);
      if (mo + 11 < sizeof(models)) mo += snprintf(models + mo, sizeof(models) - mo, "%04X:%04X ", cid, id);
      if (cid != CID_TUYA || bind_n >= (int) (sizeof(bind_q) / sizeof(bind_q[0]))) continue;
      /* The Tuya vendor model goes first: the lamp wants the time over it soon after provisioning. */
      memmove(&bind_q[1], &bind_q[0], sizeof(bind_q[0]) * bind_n);
      bind_q[0].elem = elem;
      bind_q[0].model = id;
      bind_q[0].company = cid;
      bind_n++;
      if (pub_n < (int) (sizeof(pub_q) / sizeof(pub_q[0]))) { /* the vendor model first: the lamp reports over it */
        memmove(&pub_q[1], &pub_q[0], sizeof(pub_q[0]) * pub_n);
        pub_q[0] = bind_q[0];
        pub_n++;
      }
    }
    elem++;
  }
  status("composition models: %s caps=0x%02X bind=%d", models, cfg_caps, bind_n);
}

/* ------------------------------------------------- removing a lamp from the mesh ("reset N" slot command) */
/* Config Node Reset (device key, so only for nodes in our node table), sent up to 3 times; then the node is deleted
 * from the table whether or not the lamp answered (it then has to be reset by hand). */
static uint16_t g_reset_addr;
static int g_reset_tries;

static void node_reset_send(void) {
  esp_ble_mesh_client_common_param_t c;
  esp_ble_mesh_cfg_client_set_state_t s = {0};
  fill_common(&c, M_CFG, ESP_BLE_MESH_MODEL_OP_NODE_RESET, g_reset_addr, false);
  const int e = esp_ble_mesh_config_client_set_state(&c, &s);
  TLOGI("node reset -> 0x%04X try %d err=%d", (unsigned) g_reset_addr, g_reset_tries, e);
}

static void node_reset_done(bool answered) {
  const uint16_t a = g_reset_addr;
  g_reset_addr = 0;
  const int e = esp_ble_mesh_provisioner_delete_node_with_addr(a);
  status(answered ? "lamp 0x%04X reset: it is back in pairing mode (node deleted err=%d)"
                  : "lamp 0x%04X did not answer the reset: reset it by hand (node deleted err=%d)",
         (unsigned) a, e);
}

/* bt_mesh_provisioner_provision(): ESP-IDF's own call after a provisioning (core/pvnr_mgmt.c, declared in pvnr_mgmt.h,
 * which esp_ble_mesh_defs.h pulls in; not in the public API). It puts a node into the node table and stores it. Without
 * an entry the stack refuses every message to that address ("Failed to find Dst", access.c ready_to_send). */

static bool devkey_known(const esp_ble_mesh_node_t *nd) {
  for (int i = 0; i < 16; i++)
    if (nd->dev_key[i] != 0) return true;
  return false;
}

int tmesh_core_restore_node(uint16_t addr, const uint8_t mac[6]) {
  if (esp_ble_mesh_provisioner_get_node_with_addr(addr) != NULL) return 0;
  bt_mesh_addr_t a = {.type = 0}; /* public address: the Tuya lamps connect with it */
  memcpy(a.val, mac, 6);
  uint8_t uuid[16] = {0};
  memcpy(uuid, mac, 6); /* Tuya: the MAC is the first 6 bytes of the UUID */
  /* The lamp's device key was lost with its entry: an all-zero key marks that (no configuration or reset over the mesh;
   * commands use the AppKey and work). */
  const uint8_t dev_key[16] = {0};
  uint16_t index = 0;
  const int e = bt_mesh_provisioner_provision(&a, uuid, 0, addr, 1, NET_IDX, 0, 0, dev_key, &index, false);
  status("node 0x%04X (lamp %02X:%02X:%02X:%02X:%02X:%02X) put back into the node table err=%d", (unsigned) addr, mac[0],
         mac[1], mac[2], mac[3], mac[4], mac[5], e);
  return e;
}

int tmesh_core_node_reset(uint16_t addr) {
  if (g_reset_addr != 0) return 1; /* one at a time */
  const esp_ble_mesh_node_t *nd = esp_ble_mesh_provisioner_get_node_with_addr(addr);
  if (nd == NULL || !devkey_known(nd)) return -1; /* no device key for it */
  g_reset_addr = addr;
  g_reset_tries = 1;
  node_reset_send();
  return 0;
}

bool tmesh_core_node_mac(uint16_t addr, uint8_t mac[6]) {
  const esp_ble_mesh_node_t **t = esp_ble_mesh_provisioner_get_node_table_entry();
  for (uint16_t i = 0; t != NULL && i < NODE_TABLE_LEN; i++)
    if (t[i] != NULL && t[i]->unicast_addr == addr) {
      memcpy(mac, t[i]->dev_uuid, 6); /* Tuya: the MAC is the first 6 bytes of the UUID */
      return true;
    }
  return false;
}

static void cfg_client_cb(esp_ble_mesh_cfg_client_cb_event_t event, esp_ble_mesh_cfg_client_cb_param_t *param) {
  if (param->params->opcode == ESP_BLE_MESH_MODEL_OP_NODE_RESET && param->params->ctx.addr == g_reset_addr &&
      g_reset_addr != 0) {
    if (event == ESP_BLE_MESH_CFG_CLIENT_SET_STATE_EVT && param->error_code == 0) {
      node_reset_done(true);
    } else if (event == ESP_BLE_MESH_CFG_CLIENT_TIMEOUT_EVT || event == ESP_BLE_MESH_CFG_CLIENT_SET_STATE_EVT) {
      if (++g_reset_tries <= 3) node_reset_send();
      else node_reset_done(false);
    }
    return;
  }
  switch (event) {
    case ESP_BLE_MESH_CFG_CLIENT_GET_STATE_EVT:
      if (param->params->opcode == ESP_BLE_MESH_MODEL_OP_COMPOSITION_DATA_GET && cfg_step == CFG_COMP2) {
        cfg_finish();
      } else if (param->params->opcode == ESP_BLE_MESH_MODEL_OP_COMPOSITION_DATA_GET) {
        struct net_buf_simple *b = param->status_cb.comp_data_status.composition_data;
        for (size_t i = 0; i < b->len; i += 16) { /* hex dump kept in log for diagnosis */
          char hex[16 * 3 + 1];
          size_t n = 0;
          for (size_t j = i; j < b->len && j < i + 16; j++) n += snprintf(hex + n, sizeof(hex) - n, "%02x ", b->data[j]);
          TLOGI("composition[%u]: %s", (unsigned) i, hex);
        }
        parse_composition(b->data, b->len);
        cfg_comp_done = true;
        cfg_retry = 0;
        if (!cfg_appkey_done) {
          cfg_send_appkey();
        } else {
          bind_i = 0;
          cfg_send_bind();
        }
      }
      break;
    case ESP_BLE_MESH_CFG_CLIENT_SET_STATE_EVT:
      cfg_retry = 0;
      if (param->params->opcode == ESP_BLE_MESH_MODEL_OP_APP_KEY_ADD)
        TLOGI("cfg: AppKey Add status=%u net_idx=%u app_idx=%u", (unsigned) param->status_cb.appkey_status.status,
              (unsigned) param->status_cb.appkey_status.net_idx, (unsigned) param->status_cb.appkey_status.app_idx);
      else if (param->params->opcode == ESP_BLE_MESH_MODEL_OP_MODEL_PUB_SET)
        TLOGI("cfg: Model Pub Set status=%u elem=0x%04X pub=0x%04X model=0x%04X company=0x%04X",
              (unsigned) param->status_cb.model_pub_status.status, (unsigned) param->status_cb.model_pub_status.element_addr,
              (unsigned) param->status_cb.model_pub_status.publish_addr, (unsigned) param->status_cb.model_pub_status.model_id,
              (unsigned) param->status_cb.model_pub_status.company_id);
      else if (param->params->opcode == ESP_BLE_MESH_MODEL_OP_NETWORK_TRANSMIT_SET)
        TLOGI("cfg: Network Transmit Set done");
      else if (param->params->opcode == ESP_BLE_MESH_MODEL_OP_MODEL_APP_BIND)
        TLOGI("cfg: Model App Bind status=%u elem=0x%04X model=0x%04X company=0x%04X",
              (unsigned) param->status_cb.model_app_status.status, (unsigned) param->status_cb.model_app_status.element_addr,
              (unsigned) param->status_cb.model_app_status.model_id, (unsigned) param->status_cb.model_app_status.company_id);
      if (param->params->opcode == ESP_BLE_MESH_MODEL_OP_APP_KEY_ADD) {
        cfg_appkey_done = true;
        if (!cfg_comp_done) {
          cfg_send_comp();
        } else {
          bind_i = 0;
          cfg_send_bind();
        }
      } else if (param->params->opcode == ESP_BLE_MESH_MODEL_OP_MODEL_APP_BIND) {
        bind_i++;
        cfg_send_bind();
      } else if (param->params->opcode == ESP_BLE_MESH_MODEL_OP_MODEL_PUB_SET) {
        pub_i++;
        cfg_send_pub();
      } else if (param->params->opcode == ESP_BLE_MESH_MODEL_OP_NETWORK_TRANSMIT_SET) {
        cfg_send_comp_step(CFG_COMP2);
      }
      break;
    case ESP_BLE_MESH_CFG_CLIENT_TIMEOUT_EVT:
      /* Configuration stopped (the lamp reset), or a late timeout of the previous lamp's message: nothing to retry. */
      if (cfg_step == CFG_IDLE || param->params->ctx.addr != cfg_addr) break;
      status("config timeout step=%d retry=%d", (int) cfg_step, cfg_retry);
      if (cfg_step == CFG_COMP2 && cfg_retry >= 1) { /* the bindings are done: the final read is only a courtesy */
        cfg_finish();
        break;
      }
      if (++cfg_retry > (g_q_active ? 15 : 3)) { /* in the queue: ~18 s per step; a lamp reset stops it sooner */
        cfg_step = CFG_IDLE;
        mark_skip(cfg_addr);
        status("configuration of 0x%04X gave up", cfg_addr);
        q_config_done(false);
        if (g_proxy_conn) resume_pending_config();
        break;
      }
      if (cfg_step == CFG_COMP) cfg_send_comp();
      else if (cfg_step == CFG_APPKEY) cfg_send_appkey();
      else if (cfg_step == CFG_BIND) cfg_send_bind();
      else if (cfg_step == CFG_COMP2) cfg_send_comp_step(CFG_COMP2);
      else if (cfg_step == CFG_PUB) cfg_send_pub();
      else if (cfg_step == CFG_NTX) cfg_send_ntx();
      break;
    default: break;
  }
}

/* --------------------------------------------------------- status receiving */
static void generic_client_cb(esp_ble_mesh_generic_client_cb_event_t event, esp_ble_mesh_generic_client_cb_param_t *param) {
  TLOGI("generic cb event=%d op=0x%X addr=0x%04X err=%d", (int) event, (unsigned) param->params->opcode,
        (unsigned) param->params->ctx.addr, (int) param->error_code);
  if (event == ESP_BLE_MESH_GENERIC_CLIENT_SET_STATE_EVT || event == ESP_BLE_MESH_GENERIC_CLIENT_TIMEOUT_EVT)
    seq_on_event(param->params->ctx.addr, param->params->opcode,
                 event == ESP_BLE_MESH_GENERIC_CLIENT_TIMEOUT_EVT ? SEQ_EV_TIMEOUT
                 : param->error_code                               ? SEQ_EV_ERR
                                                                   : SEQ_EV_OK);
  if (event == ESP_BLE_MESH_GENERIC_CLIENT_TIMEOUT_EVT) {
    TLOGW("generic timeout 0x%04X", param->params->ctx.addr);
    if (param->params->opcode == ESP_BLE_MESH_MODEL_OP_GEN_ONOFF_GET)
      OBSERVE(TMESH_OBS_TIMEOUT, param->params->ctx.addr, NULL, 0);
    return;
  }
  if (event != ESP_BLE_MESH_GENERIC_CLIENT_SET_STATE_EVT && event != ESP_BLE_MESH_GENERIC_CLIENT_GET_STATE_EVT &&
      event != ESP_BLE_MESH_GENERIC_CLIENT_PUBLISH_EVT)
    return;
  if (param->error_code == 0) OBSERVE(TMESH_OBS_ANSWER, param->params->ctx.addr, NULL, 0);
  uint32_t op = param->params->opcode;
  TLOGI("onoff status: present=%u", (unsigned) param->status_cb.onoff_status.present_onoff);
  if (op == ESP_BLE_MESH_MODEL_OP_GEN_ONOFF_SET || op == ESP_BLE_MESH_MODEL_OP_GEN_ONOFF_GET ||
      event == ESP_BLE_MESH_GENERIC_CLIENT_PUBLISH_EVT) {
    if (g_state_cb) g_state_cb(param->params->ctx.addr, param->status_cb.onoff_status.present_onoff != 0, -1, -1, g_ctx);
  }
}

static void light_client_cb(esp_ble_mesh_light_client_cb_event_t event, esp_ble_mesh_light_client_cb_param_t *param) {
  TLOGI("light cb event=%d op=0x%X addr=0x%04X err=%d", (int) event, (unsigned) param->params->opcode,
        (unsigned) param->params->ctx.addr, (int) param->error_code);
  if (event == ESP_BLE_MESH_LIGHT_CLIENT_SET_STATE_EVT || event == ESP_BLE_MESH_LIGHT_CLIENT_TIMEOUT_EVT)
    seq_on_event(param->params->ctx.addr, param->params->opcode,
                 event == ESP_BLE_MESH_LIGHT_CLIENT_TIMEOUT_EVT ? SEQ_EV_TIMEOUT
                 : param->error_code                             ? SEQ_EV_ERR
                                                                 : SEQ_EV_OK);
  uint32_t op = param->params->opcode;
  uint16_t addr = param->params->ctx.addr;
  if (event == ESP_BLE_MESH_LIGHT_CLIENT_TIMEOUT_EVT) {
    TLOGW("light timeout 0x%04X", addr);
    if (op == ESP_BLE_MESH_MODEL_OP_LIGHT_CTL_TEMPERATURE_RANGE_GET) { /* ask again after the lamp's next reply */
      const int i = range_idx(addr, false);
      if (i >= 0) g_range[i].asked = false;
    }
    if (op == ESP_BLE_MESH_MODEL_OP_LIGHT_LIGHTNESS_GET || op == ESP_BLE_MESH_MODEL_OP_LIGHT_CTL_GET)
      OBSERVE(TMESH_OBS_TIMEOUT, addr, NULL, 0);
    return;
  }
  if (event != ESP_BLE_MESH_LIGHT_CLIENT_SET_STATE_EVT && event != ESP_BLE_MESH_LIGHT_CLIENT_GET_STATE_EVT &&
      event != ESP_BLE_MESH_LIGHT_CLIENT_PUBLISH_EVT)
    return;
  if (param->error_code != 0) { /* the message was not sent (e.g. busy): no status in it */
    if (op == ESP_BLE_MESH_MODEL_OP_LIGHT_CTL_TEMPERATURE_RANGE_GET) {
      const int i = range_idx(addr, false);
      if (i >= 0) g_range[i].asked = false;
    }
    return;
  }
  OBSERVE(TMESH_OBS_ANSWER, addr, NULL, 0);
  if (op == ESP_BLE_MESH_MODEL_OP_LIGHT_CTL_TEMPERATURE_RANGE_GET) {
    const esp_ble_mesh_light_ctl_temperature_range_status_cb_t *r = &param->status_cb.ctl_temperature_range_status;
    TLOGI("ctl range 0x%04X: status=%u min=%u max=%u", (unsigned) addr, (unsigned) r->status_code,
          (unsigned) r->range_min, (unsigned) r->range_max);
    const int i = range_idx(addr, true);
    if (i >= 0 && r->status_code == 0 && r->range_min >= 800 && r->range_max <= 20000 && r->range_min < r->range_max) {
      g_range[i].lo = r->range_min;
      g_range[i].hi = r->range_max;
      g_range[i].known = true;
      /* the state reported before was mapped with the default range: read it again unless that was the right one */
      if (r->range_min != 800 || r->range_max != 20000) tmesh_core_query(addr, TMESH_CAP_CTL);
    }
    return;
  }
  /* The lamp answered: read its range now if not known yet, but not in the middle of a command chain (the query would
   * hold up its next step). */
  if (!seq_busy(addr)) range_query(addr);
  TLOGI("light status: lightness=%u ctl_lightness=%u ctl_temp=%u", (unsigned) param->status_cb.lightness_status.present_lightness,
        (unsigned) param->status_cb.ctl_status.present_ctl_lightness, (unsigned) param->status_cb.ctl_status.present_ctl_temperature);
  /* Only a Set (sent to switch the lamp on) or a zero lightness says on/off. 2026-12-04: an off type-B lamp answered
   * Light CTL Get with its last lightness (62848), which showed it as on in Sprut.Hub. Its on/off comes from OnOff. */
  const bool is_set = event == ESP_BLE_MESH_LIGHT_CLIENT_SET_STATE_EVT;
  if (op == ESP_BLE_MESH_MODEL_OP_LIGHT_LIGHTNESS_SET || op == ESP_BLE_MESH_MODEL_OP_LIGHT_LIGHTNESS_GET) {
    int v = param->status_cb.lightness_status.present_lightness;
    if (g_state_cb) g_state_cb(addr, v == 0 ? 0 : is_set ? 1 : -1, v, -1, g_ctx);
  } else if (op == ESP_BLE_MESH_MODEL_OP_LIGHT_CTL_SET || op == ESP_BLE_MESH_MODEL_OP_LIGHT_CTL_GET) {
    int v = param->status_cb.ctl_status.present_ctl_lightness;
    int k = param->status_cb.ctl_status.present_ctl_temperature;
    if (g_state_cb) g_state_cb(addr, v == 0 ? 0 : is_set ? 1 : -1, v, k, g_ctx);
  }
}

/* ------------------------------------------------------------ provisioning */
/* Logs a short SHA-256 fingerprint of the provisioner NetKey (never the key itself).
 * Same fingerprint after a reboot => the mesh stack restored its keys from NVS. */
static void log_netkey_fingerprint(void) {
  const uint8_t *nk = esp_ble_mesh_provisioner_get_local_net_key(NET_IDX);
  if (!nk) {
    TLOGW("NETKEY-FP: no local NetKey 0x%03X", NET_IDX);
    return;
  }
  uint8_t h[32];
  mbedtls_sha256(nk, 16, h, 0);
  TLOGI("NETKEY-FP: %02x%02x%02x%02x%02x%02x%02x%02x", h[0], h[1], h[2], h[3], h[4], h[5], h[6], h[7]);
  mbedtls_sha256(g_app_key, 16, h, 0);
  TLOGI("APPKEY-FP: %02x%02x%02x%02x%02x%02x%02x%02x", h[0], h[1], h[2], h[3], h[4], h[5], h[6], h[7]);
}

static void bind_local_models(void) {
  esp_ble_mesh_provisioner_bind_app_key_to_local_model(OWN_ADDR, APP_IDX, MID_ONOFF_CLI, ESP_BLE_MESH_CID_NVAL);
  esp_ble_mesh_provisioner_bind_app_key_to_local_model(OWN_ADDR, APP_IDX, MID_LIGHTNESS_CLI, ESP_BLE_MESH_CID_NVAL);
  esp_ble_mesh_provisioner_bind_app_key_to_local_model(OWN_ADDR, APP_IDX, MID_CTL_CLI, ESP_BLE_MESH_CID_NVAL);
  int e = esp_ble_mesh_provisioner_bind_app_key_to_local_model(OWN_ADDR, APP_IDX, MID_TUYA_CLI, CID_TUYA);
  TLOGI("local bind of the Tuya vendor model err=%d", e);
}

/* Tuya lamps are reached over a GATT proxy connection: after PB-GATT provisioning the link is closed,
 * so the ESP connects to the lamp's Mesh Proxy service and sends the configuration through it. */
static bool g_proxy_connecting, cfg_wait_proxy;
static int64_t g_proxy_change_us; /* last start or end of a connect attempt */
static void proxy_connecting(bool v) {
  g_proxy_connecting = v;
  g_proxy_change_us = esp_timer_get_time();
}
#ifdef USE_TUYA_MESH_WEB
/* While a proxy connect is in progress the stack hears no ADV replies (docs/protocol.md), so a query that timed out
 * around such an attempt says nothing about the lamp. 2 s covers the 1.5 s reply timeout of a query. */
static bool radio_deaf(void) { return g_proxy_connecting || esp_timer_get_time() - g_proxy_change_us < 2000000LL; }
#endif
static uint8_t g_proxy_handle;
static uint8_t g_proxy_mac[6]; /* BD address of the connected proxy */
static esp_timer_handle_t g_proxy_guard;

/* A link that answers no filter status is not a mesh proxy. 2026-12-04: the board connected to a lamp during its
 * reset power cycles and kept the link for minutes after the lamp had reset; a connected lamp sends no pairing adverts,
 * so it could not be found or paired until "Start provisioning" dropped the link. Healthy lamps answer in ~0.5 s. */
static esp_timer_handle_t g_filter_timer;
static void filter_timeout_cb(void *arg) {
  (void) arg;
  if (!g_proxy_conn) return;
  status("proxy %02X:%02X:%02X:%02X:%02X:%02X gave no filter status: link dropped", g_proxy_mac[0], g_proxy_mac[1],
         g_proxy_mac[2], g_proxy_mac[3], g_proxy_mac[4], g_proxy_mac[5]);
  esp_ble_mesh_proxy_client_disconnect(g_proxy_handle);
}
static void filter_timer_start(void) {
  if (g_filter_timer == NULL) {
    const esp_timer_create_args_t a = {.callback = filter_timeout_cb, .name = "proxy_filter"};
    if (esp_timer_create(&a, &g_filter_timer) != ESP_OK) return;
  }
  esp_timer_stop(g_filter_timer);
  esp_timer_start_once(g_filter_timer, 5 * 1000000LL);
}

static void proxy_guard_cb(void *arg) {
  (void) arg;
  if (cfg_wait_proxy) {
    cfg_wait_proxy = false;
    mark_skip(cfg_addr);
    status("configuration of 0x%04X gave up: no proxy connection (it is retried when a proxy connects)", cfg_addr);
    q_config_done(false);
  }
}

static bool resume_pending_config(void) {
  if (cfg_wait_proxy || cfg_step != CFG_IDLE) return false;
  const esp_ble_mesh_node_t **t = esp_ble_mesh_provisioner_get_node_table_entry();
  for (uint16_t i = 0; t != NULL && i < NODE_TABLE_LEN; i++) {
    if (t[i] == NULL) continue;
    const uint16_t a = t[i]->unicast_addr;
    if (addr_in(g_known, g_known_n, a) || addr_in(g_skip, g_skip_n, a)) continue;
    cfg_addr = a;
    cfg_retry = 0;
    status("resuming configuration of 0x%04X", a);
    cfg_start();
    return true;
  }
  return false;
}

static void proxy_guard_start(void) {
  if (g_proxy_guard == NULL) {
    const esp_timer_create_args_t a = {.callback = proxy_guard_cb, .name = "proxy_guard"};
    if (esp_timer_create(&a, &g_proxy_guard) != ESP_OK) return;
  }
  esp_timer_stop(g_proxy_guard);
  esp_timer_start_once(g_proxy_guard, 120 * 1000000LL); /* the lamp sends Node Identity for ~60 s first */
}

/* ------------------------------------------------ provisioning queue (several lamps in one go)
 * The lamps are provisioned one after another, each with its own window. The proxy connection stays off
 * for the whole queue (g_prov_busy); configuration of the new nodes runs afterwards from the proxy events. */
#define Q_MAX 8
static uint8_t g_q[Q_MAX][6];
static int g_q_n, g_q_i, g_q_ok, g_q_fail;
static uint32_t g_q_window_ms;
static bool g_q_active, g_q_added, g_q_linked;
static uint8_t g_q_uuid[16]; /* UUID of the lamp handed to the stack: the stack deletes queued devices by UUID only */
static bool g_q_settling; /* lamp configured: its proxy connection is kept until ~45 s after provisioning */
static int64_t g_q_prov_us;
static esp_timer_handle_t g_q_timer;

/* Lamps provisioned in this boot, to report when one goes back to unprovisioned (the Tuya lamps do that when the
 * set-up after provisioning does not satisfy them). */
static struct {
  uint8_t mac[6];
  int64_t us;
  bool reported;
} g_recent[Q_MAX];
static int g_recent_i;

static void recent_add(const uint8_t mac[6]) {
  memcpy(g_recent[g_recent_i].mac, mac, 6);
  g_recent[g_recent_i].us = esp_timer_get_time();
  g_recent[g_recent_i].reported = false;
  g_recent_i = (g_recent_i + 1) % Q_MAX;
}

static bool g_q_wait_cfg; /* the lamp just provisioned is being configured */

static void recent_check(const uint8_t mac[6], int64_t now) {
  for (int i = 0; i < Q_MAX; i++) {
    if (g_recent[i].us == 0 || g_recent[i].reported || memcmp(g_recent[i].mac, mac, 6) != 0) continue;
    const int64_t dt = now - g_recent[i].us;
    if (dt < 5000000LL || dt > 600000000LL) continue;
    g_recent[i].reported = true;
    status("lamp %02X:%02X:%02X:%02X:%02X:%02X went back to unprovisioned %d s after provisioning", mac[0], mac[1], mac[2],
           mac[3], mac[4], mac[5], (int) (dt / 1000000));
    /* The lamp being configured reset: stop retrying it and go on to the next one in the queue. */
    if (g_q_active && g_q_wait_cfg && cfg_step != CFG_IDLE && memcmp(g_q[g_q_i], mac, 6) == 0) {
      status("configuration of 0x%04X stopped: the lamp reset", cfg_addr);
      cfg_step = CFG_IDLE;
      mark_skip(cfg_addr);
      q_config_done(false);
    }
  }
}

static void q_start_current(void);

static void q_delete_current(void) {
  if (!g_q_added) return;
  esp_ble_mesh_device_delete_t del;
  memset(&del, 0, sizeof(del));
  memcpy(del.uuid, g_q_uuid, 16);
  del.flag = DEL_DEV_UUID_FLAG;
  int e = esp_ble_mesh_provisioner_delete_dev(&del);
  TLOGI("queue: removed %02X:%02X:%02X:%02X:%02X:%02X from the stack queue err=%d", g_q[g_q_i][0], g_q[g_q_i][1],
        g_q[g_q_i][2], g_q[g_q_i][3], g_q[g_q_i][4], g_q[g_q_i][5], e);
}

static void q_advance(bool ok, const char *why) {
  if (!g_q_active) return;
  const uint8_t *m = g_q[g_q_i];
  if (ok) {
    g_q_ok++;
  } else {
    g_q_fail++;
    status("lamp %02X:%02X:%02X:%02X:%02X:%02X skipped: %s", m[0], m[1], m[2], m[3], m[4], m[5], why);
    q_delete_current();
  }
  g_q_added = false;
  g_q_linked = false;
  g_q_settling = false;
  g_want_set = false;
  esp_timer_stop(g_q_timer);
  if (++g_q_i < g_q_n) {
    q_start_current();
  } else {
    g_q_active = false;
    g_prov_busy = false;
    status("provisioning queue finished: %d provisioned, %d skipped", g_q_ok, g_q_fail);
  }
}

static void q_timer_cb(void *arg) {
  (void) arg;
  if (g_q_settling) {
    q_advance(true, "");
    return;
  }
  q_advance(false, g_q_linked ? "link timeout" : "lamp not seen in the window");
}

static void q_config_done(bool ok) {
  if (!g_q_active || !g_q_wait_cfg) return;
  g_q_wait_cfg = false;
  if (ok) {
    /* The Tuya lamps decide ~30 s after provisioning whether to keep it: stay connected (and answer their time
     * requests) past that point before the next lamp's provisioning drops the connection. */
    const int64_t left = g_q_prov_us + 45 * 1000000LL - esp_timer_get_time();
    if (left > 1000000LL) {
      g_q_settling = true;
      esp_timer_stop(g_q_timer);
      esp_timer_start_once(g_q_timer, (uint64_t) left);
      status("lamp configured, keeping its connection for %d s", (int) (left / 1000000));
      return;
    }
  }
  q_advance(ok, "configuration failed");
}

static void q_start_current(void) {
  g_prov_busy = true;
  if (g_proxy_conn) esp_ble_mesh_proxy_client_disconnect(g_proxy_handle); /* the previous lamp's proxy */
  const uint8_t *m = g_q[g_q_i];
  memcpy(g_want_mac, m, 6);
  g_want_deadline_us = esp_timer_get_time() + (int64_t) g_q_window_ms * 1000;
  g_want_set = true;
  g_q_added = false;
  g_q_linked = false;
  esp_timer_stop(g_q_timer);
  esp_timer_start_once(g_q_timer, (uint64_t) g_q_window_ms * 1000);
  if (g_q_n > 1)
    status("waiting for %02X:%02X:%02X:%02X:%02X:%02X (%u s) [%d/%d]", m[0], m[1], m[2], m[3], m[4], m[5],
           (unsigned) (g_q_window_ms / 1000), g_q_i + 1, g_q_n);
  else
    status("waiting for %02X:%02X:%02X:%02X:%02X:%02X (%u s)", m[0], m[1], m[2], m[3], m[4], m[5],
           (unsigned) (g_q_window_ms / 1000));
}

/* ---- active proxy connect
 * The stack only connects on Network ID adverts (it ignores Node Identity ones) and lamps are often seen
 * sending only Node Identity. So, when no proxy connection is up, connect by address to the known nodes in turn.
 * The lamp's BD address is taken from the first 6 bytes of its device UUID (Tuya puts the MAC there; checked in the log). */
static esp_timer_handle_t g_act_timer;
static int g_act_i;
static uint8_t g_act_try;
static int64_t g_connecting_since_us;
static int64_t g_pending_until_us = 5 * 60 * 1000000LL; /* nodes awaiting configuration get priority until then */

static void act_cb(void *arg) {
  (void) arg;
  int64_t now = esp_timer_get_time();
  if (g_proxy_connecting && now - g_connecting_since_us > 32000000LL) {
    TLOGI("proxy: connect attempt timed out");
    proxy_connecting(false);
  }
  /* No proxy connect while lamps are being provisioned: while a connection is being made the ESP hears nothing on
   * the advertising bearer (seen in the logs: the lamp's answers stop at the moment a connect starts, for up to
   * 32 s), and the Tuya lamps take their configuration over the advertising bearer and must have it within 30 s. */
  if (g_q_active) return;
  if (g_proxy_conn || g_proxy_connecting || g_prov_busy) return;
  const uint16_t cnt = esp_ble_mesh_provisioner_get_prov_node_count();
  const esp_ble_mesh_node_t **nt = esp_ble_mesh_provisioner_get_node_table_entry();
  if (nt == NULL || cnt == 0) return;
  /* Nodes still waiting for their configuration come first (their own proxy is the way to reach them), then the
   * configured lamps in turn. Nodes that were given up on are left alone. */
  const esp_ble_mesh_node_t *nd = NULL;
  if (g_q_wait_cfg) { /* the lamp being configured: only its own proxy will do */
    for (uint16_t k = 0; k < NODE_TABLE_LEN; k++)
      if (nt[k] != NULL && nt[k]->unicast_addr == cfg_addr) nd = nt[k];
    if (nd == NULL) return;
  }
  for (int k = NODE_TABLE_LEN - 1; k >= 0 && nd == NULL && !g_q_wait_cfg && now < g_pending_until_us; k--) /* newest first */
    if (nt[k] != NULL && !addr_in(g_known, g_known_n, nt[k]->unicast_addr) && !addr_in(g_skip, g_skip_n, nt[k]->unicast_addr))
      nd = nt[k];
  if (nd == NULL && !g_q_wait_cfg) {
    for (uint16_t k = 0; k < NODE_TABLE_LEN; k++) {
      const esp_ble_mesh_node_t *c = nt[(g_act_i + k) % NODE_TABLE_LEN];
      if (c != NULL && addr_in(g_known, g_known_n, c->unicast_addr)) {
        nd = c;
        g_act_i = (g_act_i + k) % NODE_TABLE_LEN;
        break;
      }
    }
    if (nd == NULL) return;
  }
  if (!g_q_wait_cfg && !addr_in(g_known, g_known_n, nd->unicast_addr)) { /* a pending node: do not chase a phantom for ever */
    static uint16_t pend_addr;
    static int pend_tries;
    if (pend_addr != nd->unicast_addr) {
      pend_addr = nd->unicast_addr;
      pend_tries = 0;
    }
    if (++pend_tries > 3) {
      TLOGI("proxy: node 0x%04X does not answer, left alone until reboot", (unsigned) nd->unicast_addr);
      mark_skip(nd->unicast_addr);
      return;
    }
  }
  uint8_t mac[6];
  memcpy(mac, nd->dev_uuid, 6);
  uint8_t type = 0; /* public: Tuya lamps connect with this; the other type only leaves a stale attempt behind */
  proxy_connecting(true);
  g_connecting_since_us = now;
  int e = esp_ble_mesh_proxy_client_connect(mac, type, NET_IDX);
  TLOGI("proxy: active connect to node 0x%04X mac=%02X:%02X:%02X:%02X:%02X:%02X type=%u uuid=%02x%02x%02x%02x%02x%02x%02x%02x err=%d",
        (unsigned) nd->unicast_addr, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], (unsigned) type, nd->dev_uuid[0],
        nd->dev_uuid[1], nd->dev_uuid[2], nd->dev_uuid[3], nd->dev_uuid[4], nd->dev_uuid[5], nd->dev_uuid[6], nd->dev_uuid[7], e);
  if (e) proxy_connecting(false);
  g_act_i++;
}

static esp_timer_handle_t g_kick_timer;
static void kick_cb(void *arg) { act_cb(arg); }

static void act_start(void) {
  if (g_kick_timer == NULL) {
    esp_timer_create_args_t k = {.callback = kick_cb, .name = "tmesh_kick"};
    esp_timer_create(&k, &g_kick_timer);
  }
  if (g_act_timer == NULL) {
    esp_timer_create_args_t a = {.callback = act_cb, .name = "tmesh_act"};
    if (esp_timer_create(&a, &g_act_timer) != ESP_OK) return;
  }
  esp_timer_stop(g_act_timer);
  esp_timer_start_periodic(g_act_timer, 12 * 1000000ULL);
}

static void prov_cb(esp_ble_mesh_prov_cb_event_t event, esp_ble_mesh_prov_cb_param_t *param) {
  switch (event) {
    case ESP_BLE_MESH_PROXY_CLIENT_RECV_ADV_PKT_EVT: {
      {
        static int64_t last_log_us;
        int64_t t = esp_timer_get_time();
        if (t - last_log_us > 10000000LL) {
          last_log_us = t;
          const uint8_t *q = param->proxy_client_recv_adv_pkt.addr;
          TLOGI("proxy adv: %02X:%02X:%02X:%02X:%02X:%02X net_idx=%u rssi=%d conn=%d busy=%d", q[0], q[1], q[2], q[3], q[4],
                q[5], (unsigned) param->proxy_client_recv_adv_pkt.net_idx, (int) param->proxy_client_recv_adv_pkt.rssi,
                (int) g_proxy_conn, (int) g_prov_busy);
        }
      }
      if (g_proxy_conn || g_proxy_connecting) break;
      if (g_prov_busy && esp_timer_get_time() < g_want_deadline_us) break;
      const uint8_t *a = param->proxy_client_recv_adv_pkt.addr;
      proxy_connecting(true);
      int e = esp_ble_mesh_proxy_client_connect(param->proxy_client_recv_adv_pkt.addr,
                                                param->proxy_client_recv_adv_pkt.addr_type,
                                                param->proxy_client_recv_adv_pkt.net_idx);
      TLOGI("proxy: connecting to %02X:%02X:%02X:%02X:%02X:%02X err=%d", a[0], a[1], a[2], a[3], a[4], a[5], e);
      if (e) proxy_connecting(false);
      break;
    }
    case ESP_BLE_MESH_PROXY_CLIENT_CONNECT_COMP_EVT:
      TLOGI("proxy: connect complete err=%d", param->proxy_client_connect_comp.err_code);
      if (param->proxy_client_connect_comp.err_code) proxy_connecting(false);
      break;
    case ESP_BLE_MESH_PROXY_CLIENT_CONNECTED_EVT: {
      g_proxy_conn = true;
      proxy_connecting(false);
      g_proxy_handle = param->proxy_client_connected.conn_handle;
      memcpy(g_proxy_mac, param->proxy_client_connected.addr, 6);
      status("proxy connected handle=%u", (unsigned) g_proxy_handle);
      filter_timer_start();
      /* Blacklist filter = accept everything, so replies addressed to us are forwarded. */
      int e = esp_ble_mesh_proxy_client_set_filter_type(g_proxy_handle, param->proxy_client_connected.net_idx,
                                                        PROXY_FILTER_BLACKLIST);
      if (e) {
        TLOGE("proxy: set filter type failed: %d", e);
        if (cfg_wait_proxy) {
          cfg_wait_proxy = false;
          cfg_start();
        }
      }
      break;
    }
    case ESP_BLE_MESH_PROXY_CLIENT_RECV_FILTER_STATUS_EVT:
      TLOGI("proxy: filter status received");
      if (g_filter_timer != NULL) esp_timer_stop(g_filter_timer);
      if (cfg_wait_proxy) {
        cfg_wait_proxy = false;
        cfg_start();
      } else {
        resume_pending_config();
      }
      break;
    case ESP_BLE_MESH_PROXY_CLIENT_DISCONNECTED_EVT:
      TLOGI("proxy: disconnected reason=%d", (int) param->proxy_client_disconnected.reason);
      g_proxy_conn = false;
      proxy_connecting(false);
      break;
    case ESP_BLE_MESH_PROVISIONER_PROV_ENABLE_COMP_EVT:
      status("provisioner enabled err=%d", param->provisioner_prov_enable_comp.err_code);
      act_start();
      {
        const uint16_t cnt = esp_ble_mesh_provisioner_get_prov_node_count();
        const esp_ble_mesh_node_t **nt = esp_ble_mesh_provisioner_get_node_table_entry();
        TLOGI("node table: %u nodes", (unsigned) cnt);
        for (uint16_t i = 0; nt != NULL && i < NODE_TABLE_LEN; i++)
          if (nt[i] != NULL)
            TLOGI("node[%u]: addr=0x%04X elements=%u dev_uuid=%02x%02x%02x%02x%02x%02x...", (unsigned) i, (unsigned) nt[i]->unicast_addr,
                  (unsigned) nt[i]->element_num, nt[i]->dev_uuid[0], nt[i]->dev_uuid[1], nt[i]->dev_uuid[2], nt[i]->dev_uuid[3],
                  nt[i]->dev_uuid[4], nt[i]->dev_uuid[5]);
      }
      log_netkey_fingerprint();
      {
        const esp_ble_mesh_node_t **nt = esp_ble_mesh_provisioner_get_node_table_entry();
        for (uint16_t i = 0; nt != NULL && i < NODE_TABLE_LEN; i++)
          if (nt[i] != NULL && !addr_in(g_known, g_known_n, nt[i]->unicast_addr)) {
            TLOGI("node 0x%04X is not configured yet: replay list entries cleared", (unsigned) nt[i]->unicast_addr);
            rpl_forget(nt[i]->unicast_addr, nt[i]->element_num);
          }
      }
      if (esp_ble_mesh_provisioner_add_local_app_key(g_app_key, NET_IDX, APP_IDX) != ESP_OK) {
        bind_local_models(); /* key already present (restored from NVS) */
      }
      break;
    case ESP_BLE_MESH_PROVISIONER_ADD_LOCAL_APP_KEY_COMP_EVT:
      TLOGI("local app key add err=%d", param->provisioner_add_app_key_comp.err_code);
      bind_local_models();
      break;
    case ESP_BLE_MESH_PROVISIONER_RECV_UNPROV_ADV_PKT_EVT: {
      const uint8_t *mac = param->provisioner_recv_unprov_adv_pkt.addr;
      static uint8_t last_mac[6];
      static int64_t last_us;
      int64_t now = esp_timer_get_time();
      OBSERVE(TMESH_OBS_FOUND, 0, mac, param->provisioner_recv_unprov_adv_pkt.rssi);
      if (memcmp(mac, last_mac, 6) != 0 || now - last_us > 30000000LL) {
        memcpy(last_mac, mac, 6);
        last_us = now;
        char m[20];
        snprintf(m, sizeof(m), "%02X:%02X:%02X:%02X:%02X:%02X", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
        emit(TMESH_EV_UNPROV, 0, 0, m);
      }
      recent_check(mac, now);
      if (!g_want_set || now > g_want_deadline_us || memcmp(mac, g_want_mac, 6) != 0) break;
      g_want_set = false; /* one device per request */
      esp_ble_mesh_unprov_dev_add_t add;
      memset(&add, 0, sizeof(add));
      memcpy(add.addr, mac, 6);
      add.addr_type = param->provisioner_recv_unprov_adv_pkt.addr_type;
      memcpy(add.uuid, param->provisioner_recv_unprov_adv_pkt.dev_uuid, 16);
      add.oob_info = param->provisioner_recv_unprov_adv_pkt.oob_info;
      add.bearer = param->provisioner_recv_unprov_adv_pkt.bearer;
      int e = esp_ble_mesh_provisioner_add_unprov_dev(
          &add, ADD_DEV_RM_AFTER_PROV_FLAG | ADD_DEV_START_PROV_NOW_FLAG | ADD_DEV_FLUSHABLE_DEV_FLAG);
      g_q_added = (e == 0);
      memcpy(g_q_uuid, add.uuid, 16);
      status("provisioning started (%d)", e);
      break;
    }
    case ESP_BLE_MESH_PROVISIONER_PROV_LINK_OPEN_EVT:
      status("provisioning link open");
      if (g_q_active) {
        g_q_linked = true;
        esp_timer_stop(g_q_timer);
        esp_timer_start_once(g_q_timer, 90 * 1000000ULL); /* PB-GATT provisioning itself takes 30-60 s */
      }
      break;
    case ESP_BLE_MESH_PROVISIONER_PROV_LINK_CLOSE_EVT:
      status("provisioning link closed reason=%d", param->provisioner_prov_link_close.reason);
      if (g_q_active && g_q_linked) q_advance(false, "link closed before the lamp was provisioned");
      break;
    case ESP_BLE_MESH_PROVISIONER_PROV_COMPLETE_EVT: {
      cfg_addr = param->provisioner_prov_complete.unicast_addr;
      rpl_forget(cfg_addr, param->provisioner_prov_complete.element_num);
      g_pending_until_us = esp_timer_get_time() + 5 * 60 * 1000000LL;
      status("provisioned unicast 0x%04X elements=%d", cfg_addr, param->provisioner_prov_complete.element_num);
      recent_add(param->provisioner_prov_complete.device_uuid); /* Tuya: the MAC is the first 6 bytes of the UUID */
      cfg_retry = 0;
      if (g_q_active) {
        /* Configure this lamp before provisioning the next: Tuya lamps seem to drop an unconfigured provisioning. */
        g_q_linked = false;
        g_q_added = false;
        g_want_set = false;
        g_q_wait_cfg = true;
        g_q_prov_us = esp_timer_get_time();
        esp_timer_stop(g_q_timer);
        g_prov_busy = true; /* no adv-triggered proxy connections; the active connect goes to this node */
        /* A connect attempt left over from before the queue (to a node that went away) must not hold us up. */
        if (!g_proxy_conn) proxy_connecting(false);
        /* configured over the advertising bearer; no proxy connect until the queue is done (act_cb) */
      }
      /* Start at once: the lamp allows 30 s for the configuration and a proxy connection takes 5-25 s (or never comes).
       * Without one the messages go out on the advertising bearer; the proxy connection, when up, carries the retries. */
      cfg_wait_proxy = false;
      status("configuring 0x%04X%s", cfg_addr, g_proxy_conn ? "" : " (no proxy connection yet)");
      cfg_start();
      break;
    }
    default: break;
  }
}

int tmesh_core_provision_list(const uint8_t macs[][6], int n, uint32_t window_ms) {
  if (n < 1 || n > Q_MAX) return -1;
  if (g_q_timer == NULL) {
    esp_timer_create_args_t a = {.callback = q_timer_cb, .name = "tmesh_queue"};
    if (esp_timer_create(&a, &g_q_timer) != ESP_OK) return -2;
  }
  if (g_q_active) return 1; /* already running: ignore repeated button presses */
  esp_timer_stop(g_q_timer);
  int q = 0;
  {
    /* A node left over from an earlier failed attempt with the same lamp would confuse the new one: drop it. A lamp
     * that was configured (it has a slot) is never dropped: it is left out of the queue instead. 2026-11-28: the
     * MACs of three working lamps left in the field deleted them and freed their slots. */
    const esp_ble_mesh_node_t **nt = esp_ble_mesh_provisioner_get_node_table_entry();
    uint16_t del[8];
    int nd = 0;
    for (int i = 0; i < n; i++) {
      bool paired = false;
      for (uint16_t k = 0; nt != NULL && k < NODE_TABLE_LEN; k++) {
        if (nt[k] == NULL || memcmp(nt[k]->dev_uuid, macs[i], 6) != 0) continue;
        if (addr_in(g_known, g_known_n, nt[k]->unicast_addr)) {
          paired = true;
          status("lamp %02X:%02X:%02X:%02X:%02X:%02X is already paired as 0x%04X, skipped", macs[i][0], macs[i][1],
                 macs[i][2], macs[i][3], macs[i][4], macs[i][5], (unsigned) nt[k]->unicast_addr);
        } else if (nd < 8) {
          del[nd++] = nt[k]->unicast_addr;
        }
      }
      if (!paired) memcpy(g_q[q++], macs[i], 6);
    }
    for (int k = 0; k < nd; k++) {
      int e = esp_ble_mesh_provisioner_delete_node_with_addr(del[k]);
      TLOGI("provision: removed stale node 0x%04X err=%d", (unsigned) del[k], e);
    }
  }
  if (q == 0) {
    status("nothing to pair: every lamp in the list is already paired");
    return 2;
  }
  n = q;
  g_q_n = n;
  g_q_i = g_q_ok = g_q_fail = 0;
  g_q_window_ms = window_ms;
  g_q_active = true;
  g_prov_busy = true;
  if (g_proxy_conn) {
    /* A live proxy connection to another lamp seems to upset a new PB-GATT link: drop it for the window. */
    int de = esp_ble_mesh_proxy_client_disconnect(g_proxy_handle);
    TLOGI("provision: dropping proxy connection handle=%u err=%d", (unsigned) g_proxy_handle, de);
  }
  q_start_current();
  return 0;
}

int tmesh_core_provision(const uint8_t mac[6], uint32_t window_ms) {
  uint8_t one[1][6];
  memcpy(one[0], mac, 6);
  return tmesh_core_provision_list((const uint8_t(*)[6]) one, 1, window_ms);
}

void tmesh_core_cancel(void) {
  g_want_set = false;
  g_prov_busy = false;
  g_q_active = false;
  g_q_settling = false;
  g_q_wait_cfg = false;
  if (g_q_timer != NULL) esp_timer_stop(g_q_timer);
  status("provisioning cancelled");
}

#ifdef USE_TUYA_MESH_WEB
_Static_assert(TMESH_MAX_NODES == CONFIG_BLE_MESH_MAX_PROV_NODES, "TMESH_MAX_NODES must match the stack's node table");

size_t tmesh_core_nodes(tmesh_node_info_t *out, size_t max) {
  const uint16_t cnt = esp_ble_mesh_provisioner_get_prov_node_count();
  const esp_ble_mesh_node_t **nt = esp_ble_mesh_provisioner_get_node_table_entry();
  size_t k = 0;
  /* the table has CONFIG_BLE_MESH_MAX_PROV_NODES entries, with gaps; cnt counts the used ones */
  for (uint16_t i = 0; nt != NULL && i < NODE_TABLE_LEN && k < cnt && k < max; i++) {
    if (nt[i] == NULL) continue;
    out[k].addr = nt[i]->unicast_addr;
    memcpy(out[k].mac, nt[i]->dev_uuid, 6); /* Tuya: the MAC is the first 6 bytes of the UUID */
    out[k].has_key = devkey_known(nt[i]);
    k++;
  }
  return k;
}

static void addr_drop(uint16_t *a, int *n, uint16_t v) {
  for (int i = 0; i < *n; i++)
    if (a[i] == v) {
      a[i] = a[--*n];
      return;
    }
}

int tmesh_core_node_delete(uint16_t addr) {
  const int e = esp_ble_mesh_provisioner_delete_node_with_addr(addr);
  /* Pairing the same lamp again must configure it from scratch and not skip it as already done. */
  addr_drop(g_known, &g_known_n, addr);
  addr_drop(g_skip, &g_skip_n, addr);
  status("node 0x%04X deleted from the board err=%d", (unsigned) addr, e);
  return e;
}

bool tmesh_core_cmd_busy(uint16_t addr) { return seq_busy(addr) || (g_reset_addr != 0 && g_reset_addr == addr); }

void tmesh_core_progress(tmesh_progress_t *out) {
  out->active = g_q_active;
  out->index = (uint8_t) g_q_i;
  out->total = (uint8_t) g_q_n;
  out->ok = (uint8_t) g_q_ok;
  out->failed = (uint8_t) g_q_fail;
}
#endif

int tmesh_core_init(const uint8_t app_key[16], tmesh_event_cb_t ev_cb, tmesh_state_cb_t state_cb, void *ctx) {
  memcpy(g_app_key, app_key, 16);
  g_ev_cb = ev_cb;
  g_state_cb = state_cb;
  g_ctx = ctx;

  esp_err_t err;
#if CONFIG_IDF_TARGET_ESP32 /* only the classic ESP32 has Classic BT memory to release */
  err = esp_bt_controller_mem_release(ESP_BT_MODE_CLASSIC_BT);
  if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return err;
#endif
  esp_bt_controller_config_t bt_cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
  if ((err = esp_bt_controller_init(&bt_cfg)) != ESP_OK) return err;
  if ((err = esp_bt_controller_enable(ESP_BT_MODE_BLE)) != ESP_OK) return err;
  if ((err = esp_bluedroid_init()) != ESP_OK) return err;
  if ((err = esp_bluedroid_enable()) != ESP_OK) return err;

  const uint8_t *addr = esp_bt_dev_get_address();
  if (addr) memcpy(g_dev_uuid + 2, addr, 6);

  esp_ble_mesh_register_prov_callback(prov_cb);
  esp_ble_mesh_register_config_client_callback(cfg_client_cb);
  esp_ble_mesh_register_generic_client_callback(generic_client_cb);
  esp_ble_mesh_register_light_client_callback(light_client_cb);
  esp_ble_mesh_register_custom_model_callback(tuya_model_cb);
  if ((err = esp_ble_mesh_init(&provision, &composition)) != ESP_OK) return err;
  /* The mesh stack sets the local ATT MTU to 23 at init, but PB-GATT needs >= 69: single-element lamps send the
   * 69-byte Public Key notification in one piece ("invalid response/indicate pkt size: 69, PDU size: 23"). */
  err = esp_ble_gatt_set_local_mtu(247);
  TLOGI("gatt local mtu 247 -> %d", (int) err);
  if ((err = esp_ble_mesh_provisioner_prov_enable(ESP_BLE_MESH_PROV_ADV | ESP_BLE_MESH_PROV_GATT)) != ESP_OK) return err;
  return ESP_OK;
}
