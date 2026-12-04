#include "web.h"

#ifdef USE_TUYA_MESH_WEB

#include <cstdlib>
#include <cstring>

#include "esp_heap_caps.h"
#include "esp_random.h"
#include "esphome/components/logger/logger.h"
#include "esphome/core/hal.h"
#include "esphome/core/log.h"

namespace esphome::tuya_mesh {

static const char *const TAG = "tuya_mesh.web";

void TuyaMeshWeb::setup() {
  do {
    this->boot_ = esp_random();
  } while (this->boot_ == 0);
  // Every answer carries the real boot id, also before the first snapshot: a 0 there made the page report a reboot.
  this->snapshot_.boot = this->boot_;
  // Log lines go to PSRAM; without it the page works, only without logs.
  RAMAllocator<char> alloc(RAMAllocator<char>::ALLOC_EXTERNAL);
  char *buf = alloc.allocate(LOG_BUFFER);
  if (buf != nullptr) {
    this->ring_.attach(buf, LOG_BUFFER);
    this->log_buffer_ = true;
  } else {
    ESP_LOGW(TAG, "no PSRAM for the log buffer: the page shows no logs");
  }
  if (logger::global_logger != nullptr)
    logger::global_logger->add_log_callback(
        this, [](void *self, uint8_t level, const char *tag, const char *message, size_t len) {
          (void) tag;
          static_cast<TuyaMeshWeb *>(self)->on_log_(level, message, len);
        });
  this->base_->init();
  this->base_->add_handler(this);  // wrapped in Digest auth (USE_WEBSERVER_AUTH)
}

void TuyaMeshWeb::dump_config() {
  ESP_LOGCONFIG(TAG, "Web page: port %u, page %u bytes (gzip), log buffer %s", (unsigned) this->base_->get_port(),
                (unsigned) this->page_size_, this->log_buffer_ ? "64 KB in PSRAM" : "none");
}

// Any task that logs, while the page is open. Must not log itself.
void TuyaMeshWeb::on_log_(uint8_t level, const char *message, size_t len) {
  if (!this->open_.load(std::memory_order_relaxed)) return;
  LockGuard g(this->lock_);
  this->ring_.push(level, message, len);
}

void TuyaMeshWeb::loop() {
  const uint32_t now = millis();
  const bool open = this->polled_ && weblogic::within(now, this->last_poll_ms_, OPEN_FOR_MS);  // stamped on the HTTP task
  if (open != this->open_) {
    {
      LockGuard g(this->lock_);
      this->ring_.clear();  // lines are kept only while someone looks
      if (!open) {
        this->snapshot_ = weblogic::Snapshot{};
        this->snapshot_.boot = this->boot_;
      }
    }
    this->open_ = open;
    this->hub_->web_set_open(open);
    this->snapshot_due_ = true;
  }
  this->hub_->web_tick(now);
  if (!open || (!this->snapshot_due_ && now - this->snapshot_ms_ < SNAPSHOT_MS)) return;
  weblogic::Snapshot s;
  this->hub_->web_snapshot(s, now);
  s.boot = this->boot_;
  s.heap_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
  {
    LockGuard g(this->lock_);
    this->snapshot_ = std::move(s);
  }
  this->snapshot_ms_ = now;
  this->snapshot_due_ = false;
}

/* ---------------------------------------------------------------- HTTP task */
void TuyaMeshWeb::handleRequest(AsyncWebServerRequest *request) {
  // Not on the stack: 2026-12-04 the httpd task (4512 bytes) had only 928 bytes left at its deepest with Digest auth
  // and a state answer. httpd serves one request at a time, so one buffer is enough.
  const StringRef url = request->url_to(this->url_buf_);
  const bool get = request->method() == HTTP_GET, post = request->method() == HTTP_POST;
  if (get && url == "/") {
    auto *res = request->beginResponse(200, "text/html; charset=utf-8", this->page_, this->page_size_);
    res->addHeader("Content-Encoding", "gzip");
    res->addHeader("Cache-Control", "no-cache");
    request->send(res);
  } else if (get && url == "/api/state") {
    this->handle_state_(request);
  } else if (post && url == "/api/action") {
    this->handle_action_(request);
  } else {
    request->send(404, "text/plain", "not found");
  }
}

static void send_error(AsyncWebServerRequest *request, int code, const std::string &text) {
  const std::string body = "{\"error\":" + weblogic::json_string(text) + "}";
  request->send(code, "application/json", body.c_str());
}

void TuyaMeshWeb::handle_state_(AsyncWebServerRequest *request) {
  this->last_poll_ms_ = millis();
  this->polled_ = true;
  // The answer is built in internal RAM (no PSRAM malloc in this build). A failed allocation would abort the board,
  // so with little contiguous RAM left the page gets fewer log lines, or a retry later.
  const size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
  if (largest < MIN_BLOCK_FOR_STATE) {
    send_error(request, 503, "the board is short of memory, try again");
    return;
  }
  const size_t log_bytes = largest < ROOMY_BLOCK ? LOG_PER_ANSWER / 4 : LOG_PER_ANSWER;
  const std::string after_s = request->arg("after");
  const uint32_t after = static_cast<uint32_t>(strtoul(after_s.c_str(), nullptr, 10));
  std::string body;
  {
    LockGuard g(this->lock_);
    body = weblogic::state_json(this->snapshot_, this->ring_.read(after, log_bytes));
  }
  // Sent straight from `body` (the std::string overload would copy it once more).
  auto *res = request->beginResponse(200, "application/json", reinterpret_cast<const uint8_t *>(body.data()),
                                     body.size());
  res->addHeader("Cache-Control", "no-store");
  request->send(res);
}

void TuyaMeshWeb::handle_action_(AsyncWebServerRequest *request) {
  // ESPHome answers with Access-Control-Allow-Origin: *, so another site could post a plain form here with the
  // browser's saved login. A custom header forces a CORS preflight, which fails without the login.
  const auto header = request->get_header("X-Tuya-Mesh");
  if (!header.has_value() || header.value() != "1") {
    send_error(request, 400, "missing header");
    return;
  }
  weblogic::Request r;
  std::string error;
  if (!weblogic::parse_request([request](const char *name) { return request->arg(name); }, r, error)) {
    send_error(request, 400, error);
    return;
  }
  tmesh_progress_t p;
  tmesh_core_progress(&p);
  if (p.active && r.act != weblogic::Act::CANCEL) {
    send_error(request, 409, "pairing is running: wait for it or cancel it");
    return;
  }
  this->last_poll_ms_ = millis();
  this->polled_ = true;
  const uint32_t id = this->next_action_++;
  // Slots, entities and the core belong to the main loop.
  this->defer([this, id, r]() {
    this->hub_->web_action(id, r);
    this->snapshot_due_ = true;
  });
  const std::string body = "{\"id\":" + std::to_string(id) + "}";
  request->send(200, "application/json", body.c_str());
}

}  // namespace esphome::tuya_mesh

#endif  // USE_TUYA_MESH_WEB
