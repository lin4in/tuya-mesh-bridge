#pragma once

/* The bridge's web page (tuya_mesh "web:" option): GET / (the page), GET /api/state, POST /api/action, all behind
 * HTTP Digest. Built only with USE_TUYA_MESH_WEB. The page polls every 2 s while visible; the board counts it as open
 * while a state request came in the last 10 s, and only then polls the lamps and keeps log lines. */

#include "esphome/core/defines.h"

#ifdef USE_TUYA_MESH_WEB

#include <atomic>
#include <cstddef>
#include <cstdint>

#include "esphome/components/web_server_base/web_server_base.h"
#include "esphome/core/component.h"
#include "esphome/core/helpers.h"

#include "tuya_mesh.h"
#include "web_logic.h"

namespace esphome::tuya_mesh {

class TuyaMeshWeb : public Component, public AsyncWebHandler {
 public:
  static constexpr uint32_t OPEN_FOR_MS = 10000;    // page counts as open this long after its last state request
  static constexpr uint32_t SNAPSHOT_MS = 500;      // state rebuilt this often while open
  static constexpr size_t LOG_BUFFER = 64 * 1024;   // in PSRAM
  static constexpr size_t LOG_PER_ANSWER = 8 * 1024;
  static constexpr size_t ROOMY_BLOCK = 40 * 1024;          // below this, a quarter of the log lines per answer
  static constexpr size_t MIN_BLOCK_FOR_STATE = 12 * 1024;  // below this, no state answer (503)

  void set_hub(TuyaMeshHub *hub) { this->hub_ = hub; }
  void set_base(web_server_base::WebServerBase *base) { this->base_ = base; }
  void set_page(const uint8_t *data, size_t size) {
    this->page_ = data;
    this->page_size_ = size;
  }

  void setup() override;
  void loop() override;
  void dump_config() override;
  float get_setup_priority() const override { return setup_priority::WIFI - 1.0f; }  // after the hub

  bool canHandle(AsyncWebServerRequest *request) const override { return true; }  // unknown paths get a 404
  void handleRequest(AsyncWebServerRequest *request) override;

 protected:
  void handle_state_(AsyncWebServerRequest *request);
  void handle_action_(AsyncWebServerRequest *request);
  void on_log_(uint8_t level, const char *message, size_t len);

  TuyaMeshHub *hub_{nullptr};
  web_server_base::WebServerBase *base_{nullptr};
  const uint8_t *page_{nullptr};
  size_t page_size_{0};

  /* lock_ guards snapshot_ and ring_: the HTTP task reads them, the main loop and every task that logs write them.
   * Nothing logs while holding it (the log callback takes it). */
  Mutex lock_;
  weblogic::Snapshot snapshot_{};
  weblogic::LogRing ring_;
  bool log_buffer_{false};

  std::atomic<bool> open_{false};  // read by the log callback on any task
  std::atomic<bool> polled_{false};
  std::atomic<uint32_t> last_poll_ms_{0};
  std::atomic<uint32_t> next_action_{1};
  bool snapshot_due_{false};
  uint32_t snapshot_ms_{0};
  uint32_t boot_{0};
  char url_buf_[AsyncWebServerRequest::URL_BUF_SIZE];  // HTTP task only
};

}  // namespace esphome::tuya_mesh

#endif  // USE_TUYA_MESH_WEB
