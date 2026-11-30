# Веб-интерфейс моста Tuya Mesh Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Отключаемая веб-страница на самой плате: слоты и связь с лампами, привязка, логи, версия прошивки, скачивание конфига слотов.

**Architecture:** Страница (один HTML) опрашивает плату раз в 2 с (`GET /api/state`) и шлёт действия (`POST /api/action`). Вся логика без железа (связь с лампами, список найденных, буфер логов, разбор действий, JSON) лежит в `web_logic.*` на чистом C++17 и тестируется на компьютере; `web.cpp` соединяет её с HTTP, `web_hub.cpp` с хабом, ядро на C только сообщает о событиях.

**Tech Stack:** ESPHome 2026.10.2, ESP-IDF 5.5.6, `web_server_base` + `web_server_idf` (без компонента `web_server`), C++17, C, HTML/JS без библиотек, Python 3.12 (только стандартная библиотека для мока).

**Spec:** [docs/superpowers/specs/2026-11-30-web-interface-design.md](../specs/2026-11-30-web-interface-design.md). Вид страницы: [docs/superpowers/prototypes/web-interface.html](../prototypes/web-interface.html). При расхождении главнее спецификация.

## Global Constraints

- Правила `AGENTS.md` обязательны. Не менять формат `SlotTable` и разметку флеша. Не удалять запись узла, стоящего в слоте. Ядро на C, лог в нём `TLOGI/TLOGW/TLOGE`. Всё, что трогает сущности и таблицу слотов, выполняется в основном цикле.
- Значения из `esphome/secrets.yaml` и `tuya/` не печатать и не коммитить. В файлах только примерные MAC вида `DC:23:4F:70:12:34`.
- Код и комментарии на английском; страница, README и `docs/` на русском. Комментарии объясняют «почему».
- Без `web:` в сборке нет кода только для страницы: всё под `USE_TUYA_MESH_WEB`. Обе сборки компилируются без новых предупреждений в `tuya_mesh*`.
- Страница: без библиотек и внешних запросов, ширина от 360 px, светлая и тёмная темы.
- Страница открыта = запрос состояния не позже **10 с** назад. Опрос страницы раз в **2 с**; «нет связи» после **3** неудач.
- Лампы: не чаще **1** запроса в секунду; OK и LOST не чаще раза в **15 с**; повтор не раньше **3 с**; **3** таймаута подряд = LOST; не опрашивать во время привязки, цепочки команд и **3 с** после неё.
- Найденные: **16** строк, живут **60 с**. Лог: **64 КБ** в PSRAM, в ответе не больше **8 КБ**, в браузере **20 000** строк.
- Версия `1.1.0`, `project.name: "tuya-mesh.bridge"`. Логин `admin`, порт `80`, пароль в примере `tuya-mesh-admin`, HTTP Digest, заголовок `X-Tuya-Mesh: 1` для `POST`.
- Допуски: внутренней памяти не больше **+25 КБ**, свободно не меньше **30 КБ** при открытой странице; прошивка не больше **+150 КБ**.
- Ветка `feat/web-interface`; коммит после каждой задачи, с атрибуцией из системного напоминания. Без push и merge без просьбы владельца.
- Прошивка платы и переключение ламп только после явного согласия владельца.

## Review Focus

- Плата всё время подключается к прокси и не слышит ответы: лампы остаются «проверяется», ложного «не отвечает» нет (тест в задаче 2).
- Телефон и компьютер открыты одновременно: каждый получает все строки лога по своему курсору (тест в задаче 3).
- Действие с устаревшего экрана, когда слоты уже изменили из Sprut.Hub (удалить запись лампы, вставшей в слот; переместить из пустого): плата отклоняет (тест в задаче 4).
- Строки лога с кавычками, `<`, ANSI-кодами, обрезанным UTF-8: JSON остаётся верным, на странице это текст (задачи 3, 4, 8).
- Страницу закрыли посреди «мигнуть» или привязки: лампа возвращается в прежнее состояние, привязка продолжается (задачи 4, 9).

## Файлы

Пути от корня; `C/` = `esphome/components/tuya_mesh/`.

| Файл | Ответственность |
|---|---|
| `C/slot_table.h` (новый) | `SlotTable`, `SlotMacs`, `swap_slots`; без зависимостей |
| `C/web_logic.h/.cpp` (новые) | чистая логика и JSON |
| `C/web_hub.cpp` (новый) | методы `TuyaMeshHub` для страницы |
| `C/web.h/.cpp` (новые) | компонент `TuyaMeshWeb`: HTTP, снимок, сбор логов |
| `C/web/index.html` (новый) | страница |
| `C/tuya_mesh.h/.cpp`, `C/tuya_mesh_core.h/.c`, `C/__init__.py` | доработки |
| `esphome/web.yaml` (новый), `esphome/tuya-mesh.yaml`, `esphome/secrets.yaml.example` | настройка |
| `tests/run.sh`, `tests/web_logic_test.cpp`, `tests/contract_test.py` (новые) | проверки на компьютере |
| `tools/web_mock.py` (новый) | страница без платы |

---

### Task 1: Ветка, исходные замеры, версия прошивки

**Files:** Modify: `esphome/tuya-mesh.yaml`. Temporary (не коммитить): `esphome/measure.yaml`.

**Interfaces:** Produces: макрос `ESPHOME_PROJECT_VERSION`; исходные числа (прошивка, статическая память, свободная куча) в описании коммита.

- [ ] **Step 1:** `git switch -c feat/web-interface`; закоммитить спецификацию, прототип и этот план (`docs: web interface design and plan`).
- [ ] **Step 2:** `cd esphome && ../.venv/bin/esphome compile tuya-mesh.yaml`. Записать размер `.esphome/build/tuya-mesh-bridge/build/firmware.ota.bin` (сборка 28.11: 1 481 744 байт) и статическую память:

```bash
"$(ls ~/Library/Caches/esphome/idf/tools/xtensa-esp-elf/*/xtensa-esp-elf/bin/xtensa-esp32s3-elf-size | head -1)" -A esphome/.esphome/build/tuya-mesh-bridge/build/firmware.elf
```

Сумма `.dram0.dummy + .dram0.data + .noinit + .dram0.bss` (сборка 28.11: 162 632).

- [ ] **Step 3:** Создать `esphome/measure.yaml`:

```yaml
packages: {base: !include tuya-mesh.yaml}
interval:
  - interval: 10s
    then:
      - lambda: |-
          ESP_LOGW("heap", "internal free=%u min=%u", (unsigned) heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                   (unsigned) heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));
```

- [ ] **Step 4:** Спросить владельца о прошивке (перезагрузка, сценарии). При согласии: `compile` и `upload` для `measure.yaml`, `tools/logcap.py <host> 180 <scratchpad>/heap-base.log`, записать `free` и `min`. Без согласия: отметить, что исходной кучи нет, и взять в задаче 9 сборку без `web:`.
- [ ] **Step 5:** В `esphome:` добавить `project: {name: "tuya-mesh.bridge", version: "1.1.0"}`. `compile` проходит; `grep ESPHOME_PROJECT_VERSION .esphome/build/tuya-mesh-bridge/src/esphome/core/defines.h` показывает `"1.1.0"`.
- [ ] **Step 6:** Commit `feat: firmware version 1.1.0` с исходными числами в теле.

### Task 2: Таблица слотов с обменом и `LinkTracker`

**Files:** Create: `C/slot_table.h`, `C/web_logic.h`, `C/web_logic.cpp`, `tests/run.sh`, `tests/web_logic_test.cpp`. Modify: `C/tuya_mesh.h:15-32`, `C/tuya_mesh.cpp:245-300`.

**Interfaces:** Produces, namespace `esphome::tuya_mesh`:

```cpp
// slot_table.h: MAX_SLOTS, SlotTable, SlotMacs перенести без изменений
bool swap_slots(SlotTable &t, SlotMacs &m, size_t a, size_t b);  // false: a==b, вне диапазона, оба свободны

// web_logic.h, namespace esphome::tuya_mesh::weblogic
enum class Link : uint8_t { CHECKING, OK, LOST };
class LinkTracker {
 public:
  void reset();
  void set_slot(size_t i, uint16_t addr);            // 0 = free; тот же адрес ничего не сбрасывает
  int next_due(uint32_t now_ms, uint32_t blocked_mask) const;  // слот или -1
  void on_sent(size_t i, uint32_t now_ms);
  void on_answer(uint16_t addr, uint32_t now_ms);
  void on_timeout(uint16_t addr, uint32_t now_ms, bool radio_deaf);
  Link link(size_t i) const;
  int32_t answer_age_ms(size_t i, uint32_t now_ms) const;      // -1: не отвечала
};
```

Из очереди выбирается самый давно не опрошенный (ни разу не опрошенные первыми, затем меньший индекс). Интервал для слота: 15 с, если он `LOST` или `OK` без таймаутов после последнего ответа; иначе 3 с. Ответ обнуляет счётчик таймаутов. Разности времени беззнаковые.

- [ ] **Step 1:** `tests/run.sh` (исполняемый): `c++ -std=c++17 -Wall -Wextra -Werror -I<C> tests/web_logic_test.cpp <C>/web_logic.cpp -o "$(mktemp -d)/t"` и запуск; затем `python3 tests/contract_test.py`, если файл есть. В тесте макрос `CHECK(x)` (печатает файл и строку, выход 1), `main` вызывает тесты и печатает `OK`.
- [ ] **Step 2:** Тесты:

```cpp
static_assert(sizeof(SlotTable) == 56 && offsetof(SlotTable, addr) == 20, "stored layout must not change");
static_assert(sizeof(SlotMacs) == 76, "stored layout must not change");

static void test_swap() {
  SlotTable t{}; SlotMacs m{};
  t.addr[1] = 0x25; t.caps[1] = 7; m.mac[1][5] = 0x78; t.addr[4] = 0x28; t.caps[4] = 3; m.mac[4][5] = 0xE5;
  CHECK(swap_slots(t, m, 1, 4));
  CHECK(t.addr[1] == 0x28 && t.caps[1] == 3 && m.mac[1][5] == 0xE5 && t.addr[4] == 0x25 && m.mac[4][5] == 0x78);
  CHECK(swap_slots(t, m, 4, 8) && t.addr[8] == 0x25 && t.addr[4] == 0 && m.mac[4][5] == 0);  // move
  CHECK(!swap_slots(t, m, 2, 3)); CHECK(!swap_slots(t, m, 1, 1)); CHECK(!swap_slots(t, m, 1, 12));
}

static void test_link() {
  LinkTracker t; t.set_slot(0, 0x05); t.set_slot(1, 0x25);
  CHECK(t.next_due(1000, 0) == 0); t.on_sent(0, 1000);
  CHECK(t.next_due(1500, 0) == -1);
  CHECK(t.next_due(2000, 0) == 1); t.on_sent(1, 2000);
  t.on_answer(0x05, 2100); CHECK(t.link(0) == Link::OK && t.answer_age_ms(0, 6100) == 4000);
  t.on_timeout(0x25, 3500, false); CHECK(t.link(1) == Link::CHECKING);
  CHECK(t.next_due(4900, 0) == -1); CHECK(t.next_due(5000, 0) == 1); t.on_sent(1, 5000);
  t.on_timeout(0x25, 6500, false); t.on_sent(1, 8000); t.on_timeout(0x25, 9500, false);
  CHECK(t.link(1) == Link::LOST && t.answer_age_ms(1, 9500) == -1);
  CHECK(t.next_due(15900, 0) == -1); CHECK(t.next_due(16000, 0) == 0); CHECK(t.next_due(16000, 1u << 0) == -1);
  t.on_answer(0x25, 17000); CHECK(t.link(1) == Link::OK);
  t.set_slot(1, 0x25); CHECK(t.link(1) == Link::OK);
  t.set_slot(1, 0x30); CHECK(t.link(1) == Link::CHECKING && t.answer_age_ms(1, 17000) == -1);
  t.reset(); CHECK(t.link(0) == Link::CHECKING);
}

static void test_link_retry_of_ok_lamp() {
  LinkTracker t; t.set_slot(0, 0x05); t.on_sent(0, 1000); t.on_answer(0x05, 1100);
  t.on_sent(0, 16000); t.on_timeout(0x05, 17500, false);
  CHECK(t.link(0) == Link::OK && t.next_due(18900, 0) == -1 && t.next_due(19000, 0) == 0);
}

static void test_link_deaf_radio() {
  LinkTracker t; t.set_slot(0, 0x05);
  for (uint32_t i = 0; i < 10; i++) { t.on_sent(0, i * 3000); t.on_timeout(0x05, i * 3000 + 1500, true); }
  CHECK(t.link(0) == Link::CHECKING);
}
```

- [ ] **Step 3:** `tests/run.sh` падает на компиляции (нет файлов).
- [ ] **Step 4:** Реализовать `slot_table.h` и `LinkTracker`; `tuya_mesh.h` включает `slot_table.h`.
- [ ] **Step 5:** `tests/run.sh` печатает `OK`.
- [ ] **Step 6:** Текстовая команда `swap A B` в `slot_command_one_` (обе сборки): ответ `swapped slots 2 and 5`, при отказе `cannot swap slots A and B`; после успеха `save_()`, `save_macs_()`, `tmesh_core_query` для занятых из двух. Подсказку неизвестной команды дополнить `swap A B`. `compile` проходит.
- [ ] **Step 7:** Commit `feat: swap slots, link tracker`.

### Task 3: `FoundList` и `LogRing`

**Files:** Modify: `C/web_logic.h/.cpp`, `tests/web_logic_test.cpp`.

**Interfaces:** Produces:

```cpp
struct Found { uint8_t mac[6]; int8_t rssi; uint32_t seen_ms; };
class FoundList {
 public:
  static constexpr size_t CAP = 16; static constexpr uint32_t TTL_MS = 60000;
  void clear();
  void seen(const uint8_t mac[6], int8_t rssi, uint32_t now_ms);   // полный список: вытесняется самая давняя
  size_t snapshot(uint32_t now_ms, Found *out) const;              // живые, в порядке появления
  bool contains(const uint8_t mac[6], uint32_t now_ms) const;
};
struct LogLine { uint32_t seq; uint8_t level; std::string text; };
struct LogSlice { std::vector<LogLine> lines; uint32_t next; uint32_t dropped; };
class LogRing {
 public:
  static constexpr size_t LINE_MAX_LEN = 256;
  void attach(char *buf, size_t cap);    // память даёт вызывающий (на плате PSRAM)
  void clear();                          // нумерация продолжается
  void push(uint8_t level, const char *msg, size_t len);
  LogSlice read(uint32_t after, size_t max_bytes) const;
};
```

`read`: строки с номером больше `after`, не больше `max_bytes` текста (но минимум одна); `next` = номер последней отданной, иначе `after`; `dropped` = сколько вытеснено после `after` (при `after == 0` всегда 0). `after` больше последнего номера (плата перезагрузилась) читает с начала. `push` убирает ANSI-последовательности и хвостовые переводы строк, неверные и обрезанные байты UTF-8 заменяет на `?`, обрезает до 256.

- [ ] **Step 1:** Тесты:

```cpp
static void test_found() {
  FoundList f; uint8_t a[6] = {0xDC, 0x23, 0x4F, 0x70, 0x12, 0x34}; Found out[FoundList::CAP];
  f.seen(a, -52, 1000); f.seen(a, -60, 2000);
  CHECK(f.snapshot(2000, out) == 1 && out[0].rssi == -60);
  CHECK(f.snapshot(62000, out) == 1 && f.snapshot(62001, out) == 0 && !f.contains(a, 62001));
  f.clear();
  for (uint8_t i = 0; i < 17; i++) { a[5] = i; f.seen(a, -50, 100 + i); }
  CHECK(f.snapshot(200, out) == 16); a[5] = 0; CHECK(!f.contains(a, 200));
}

static void test_log() {
  static char buf[512]; LogRing r; r.attach(buf, sizeof(buf));
  r.push(3, "one", 3); const char c[] = "\033[0;33mtwo\033[0m\n"; r.push(2, c, sizeof(c) - 1);
  LogSlice s = r.read(0, 8192);
  CHECK(s.lines.size() == 2 && s.lines[1].text == "two" && s.lines[1].level == 2 && s.next == 2 && s.dropped == 0);
  CHECK(r.read(1, 8192).lines.size() == 1 && r.read(0, 8192).lines.size() == 2);  // независимые курсоры
  CHECK(r.read(2, 8192).lines.empty() && r.read(2, 8192).next == 2);
  CHECK(r.read(999, 8192).lines.size() == 2);
  for (int i = 0; i < 100; i++) r.push(3, "01234567890123456789", 20);
  s = r.read(2, 8192);
  CHECK(s.dropped > 0 && s.lines.front().seq == 3 + s.dropped && s.next == 102);
  CHECK(r.read(0, 25).lines.size() == 1 && r.read(0, 5).lines.size() == 1 && r.read(0, 8192).dropped == 0);
  r.clear(); r.push(3, "a\xD0", 2); CHECK(r.read(102, 8192).lines.at(0).text == "a?");
  std::string big(400, 'x'); r.clear(); r.push(3, big.data(), big.size());
  CHECK(r.read(103, 8192).lines.at(0).text.size() == 256);
}
```

- [ ] **Step 2:** `tests/run.sh` падает; реализовать (кольцо записей `[seq, level, len, text]` в переданном буфере, без выделений в `push`); `tests/run.sh` печатает `OK`.
- [ ] **Step 3:** Commit `feat: discovery list and log ring`.

### Task 4: Действия, «мигнуть», JSON состояния

**Files:** Modify: `C/web_logic.h/.cpp`, `tests/web_logic_test.cpp`.

**Interfaces:** Produces:

```cpp
enum class Act : uint8_t { PROVISION, CANCEL, ASSIGN, MOVE, FREE, RESET, FORGET, RESET_NODE, DELETE_NODE, LIGHT, BLINK };
struct Request { Act act; uint8_t slot; uint8_t to; uint16_t addr; bool has_mac; uint8_t mac[6]; std::string macs; bool on; };
using Param = std::function<std::string(const char *)>;
bool parse_request(const Param &get, Request &out, std::string &error);
const char *refuse_reason(const Request &r, const uint16_t slot_addr[12], bool pairing, bool slot_lamp_advertising);  // nullptr = можно

class Blinker {
 public:
  struct Step { uint8_t slot; enum Kind : uint8_t { OFF, ON, RESTORE } kind; };
  bool start(uint8_t slot, uint32_t now_ms);     // false: этот слот уже мигает
  bool poll(uint32_t now_ms, Step &out);         // по одному созревшему шагу за вызов
  bool active(uint8_t slot) const;
};

struct SlotView { uint16_t addr; uint8_t mac[6]; bool has_mac, has_node; Link link; int32_t age_s; bool on, blink; };
struct NodeView { uint16_t addr; uint8_t mac[6]; bool has_key; };
struct FoundView { uint8_t mac[6]; int8_t rssi; uint32_t age_s; uint8_t slot; };  // slot 0 = ни в одном
struct JobView { bool active, shown, cancelled; uint8_t index, total, ok, failed; };
struct StepView { uint32_t id; std::string text; };
struct ResultView { uint32_t id; bool ok; std::string text; };
struct Snapshot {
  bool ready; uint32_t boot, heap_free; std::string version, built, esphome, status;
  JobView job; std::vector<StepView> steps; SlotView slots[12]; std::vector<NodeView> nodes;
  uint8_t records_used, records_max; std::vector<FoundView> found; std::vector<ResultView> results;
};
std::string state_json(const Snapshot &s, const LogSlice &log);
```

Параметры формы: `action` (`provision cancel assign move free reset forget reset_node delete_node light blink`), `slot` и `to` (1..12), `addr` (hex 0x0002..0x7FFF), `mac` (6 пар через `:`), `macs` (1..8 MAC через запятую или пробел), `on` (`0`/`1`). Обязательны только нужные действию: `assign` = `slot, addr[, mac]`; `move` = `slot, to` (разные); `light` = `slot, on`.

Отказы `refuse_reason` (английские тексты): привязка идёт, а действие не `cancel`; `free/reset/forget/light/blink/move` на свободном слоте; `assign` в занятый; `forget`, когда лампа слота не объявляется; `reset_node/delete_node` для адреса, стоящего в слоте.

`Blinker`: OFF сразу, затем ON, OFF, ON, OFF, ON и RESTORE с шагом 1000 мс.

JSON (ровно эти ключи; свободный слот `{"slot":6,"addr":null}`; при `ready=false` только `{"ready":false,"boot":N}`; `age` `null`, если не отвечала; `slot` у найденной `null`, если ни в одном):

```json
{"ready":true,"boot":123456,"heap":96000,"fw":{"version":"1.1.0","built":"2026-11-30 14:20:00 +0300","esphome":"2026.10.2"},
 "status":"provisioner enabled err=0",
 "job":{"active":false,"shown":false,"cancelled":false,"index":0,"total":0,"ok":0,"failed":0},
 "steps":[{"id":1,"text":"..."}],
 "slots":[{"slot":1,"addr":"0x0005","mac":"DC:23:4F:70:12:34","node":true,"link":"ok","age":4,"on":true,"blink":false}],
 "nodes":[{"addr":"0x0029","mac":"DC:23:4F:70:9A:01","key":true}],
 "records":{"used":9,"max":12},
 "found":[{"mac":"DC:23:4F:70:A1:10","rssi":-52,"age":3,"slot":null}],
 "results":[{"id":7,"ok":true,"text":"..."}],
 "log":{"next":42,"dropped":0,"lines":[{"n":42,"l":3,"t":"..."}]}}
```

`link`: `checking | ok | lost`. Неизвестный MAC: `null`.

- [ ] **Step 1:** Тесты:

```cpp
static Param params(std::map<std::string, std::string> m) {
  return [m](const char *k) { auto i = m.find(k); return i == m.end() ? std::string() : i->second; };
}
static void test_parse() {
  Request r; std::string e;
  CHECK(parse_request(params({{"action","move"},{"slot","2"},{"to","5"}}), r, e) && r.act == Act::MOVE && r.slot == 2 && r.to == 5);
  CHECK(parse_request(params({{"action","assign"},{"slot","6"},{"addr","0x002C"}}), r, e) && r.addr == 0x2C && !r.has_mac);
  const std::vector<std::map<std::string, std::string>> bad = {
    {{"action","nope"}}, {{"action","free"},{"slot","0"}}, {{"action","free"},{"slot","13"}}, {{"action","free"},{"slot","2x"}},
    {{"action","move"},{"slot","2"},{"to","2"}}, {{"action","assign"},{"slot","6"},{"addr","0x0001"}},
    {{"action","assign"},{"slot","6"},{"addr","0x8000"}}, {{"action","assign"},{"slot","6"},{"addr","zz"}},
    {{"action","assign"},{"slot","6"},{"addr","0x2C"},{"mac","DC:23"}}, {{"action","provision"},{"macs",""}},
    {{"action","light"},{"slot","1"},{"on","yes"}}};
  for (const auto &m : bad) { e.clear(); CHECK(!parse_request(params(m), r, e) && !e.empty()); }
}
static void test_refuse() {
  uint16_t a[12] = {0x05}; Request r{};
  r.act = Act::DELETE_NODE; r.addr = 0x05; CHECK(refuse_reason(r, a, false, false));
  r.addr = 0x29; CHECK(!refuse_reason(r, a, false, false)); CHECK(refuse_reason(r, a, true, false));
  r.act = Act::CANCEL; CHECK(!refuse_reason(r, a, true, false));
  r.act = Act::MOVE; r.slot = 2; r.to = 1; CHECK(refuse_reason(r, a, false, false));
  r.act = Act::ASSIGN; r.slot = 1; CHECK(refuse_reason(r, a, false, false));
  r.act = Act::FORGET; r.slot = 1; CHECK(refuse_reason(r, a, false, false)); CHECK(!refuse_reason(r, a, false, true));
}
static void test_blink() {
  Blinker b; Blinker::Step s;
  CHECK(b.start(2, 0) && !b.start(2, 10));
  const Blinker::Step::Kind want[] = {Blinker::Step::OFF, Blinker::Step::ON, Blinker::Step::OFF, Blinker::Step::ON,
                                      Blinker::Step::OFF, Blinker::Step::ON, Blinker::Step::RESTORE};
  for (uint32_t i = 0; i < 7; i++) {
    CHECK(b.poll(i * 1000, s) && s.slot == 2 && s.kind == want[i]); CHECK(!b.poll(i * 1000 + 500, s));
  }
  CHECK(!b.active(2));
}
static void test_json() {
  Snapshot s{}; s.ready = false; s.boot = 5;
  CHECK(state_json(s, {}) == "{\"ready\":false,\"boot\":5}");
  s.ready = true; s.status = "a\"b\\c\n<x>\x01"; s.slots[0].addr = 0x05;
  const std::string j = state_json(s, LogSlice{{{1, 3, "q\"t"}}, 1, 0});
  CHECK(j.find("a\\\"b\\\\c\\n<x>\\u0001") != std::string::npos);
  CHECK(j.find("{\"slot\":6,\"addr\":null}") != std::string::npos && j.find("\"mac\":null") != std::string::npos);
  CHECK(j.find("\"t\":\"q\\\"t\"") != std::string::npos);
}
```

- [ ] **Step 2:** `tests/run.sh` падает; реализовать; печатает `OK`.
- [ ] **Step 3:** Добавить в тестовый бинарник ключ `--sample`: печатает `state_json` снимка, где в каждом массиве есть элемент, а слот 1 занят. Проверка: `--sample` разбирается `python3 -m json.tool`.
- [ ] **Step 4:** Commit `feat: web actions, blink and state JSON`.

### Task 5: События и функции ядра

**Files:** Modify: `C/tuya_mesh_core.h`, `C/tuya_mesh_core.c`.

**Interfaces:** Produces (всё под `#ifdef USE_TUYA_MESH_WEB`; `.c` и `.h` включают `esphome/core/defines.h`):

```c
#define TMESH_MAX_NODES 12
typedef enum { TMESH_OBS_FOUND, TMESH_OBS_ANSWER, TMESH_OBS_TIMEOUT } tmesh_obs_t;
typedef struct { tmesh_obs_t kind; uint16_t addr; uint8_t mac[6]; int8_t rssi; bool radio_deaf; } tmesh_observation_t;
typedef void (*tmesh_observer_cb_t)(const tmesh_observation_t *o, void *ctx);   /* Bluetooth task */
void tmesh_core_set_observer(tmesh_observer_cb_t cb, void *ctx);                 /* NULL = off */
typedef struct { uint16_t addr; uint8_t mac[6]; bool has_key; } tmesh_node_info_t;
size_t tmesh_core_nodes(tmesh_node_info_t *out, size_t max);
int tmesh_core_node_delete(uint16_t addr);      /* record only; also forgets it in g_known and g_skip */
bool tmesh_core_cmd_busy(uint16_t addr);
typedef struct { bool active; uint8_t index, total, ok, failed; } tmesh_progress_t;
void tmesh_core_progress(tmesh_progress_t *out);
```

- [ ] **Step 1:** FOUND: в `ESP_BLE_MESH_PROVISIONER_RECV_UNPROV_ADV_PKT_EVT` на каждое объявление (до 30-секундного прореживания), с `rssi`.
- [ ] **Step 2:** ANSWER: только настоящие сообщения от лампы: события SET/GET/PUBLISH с `error_code == 0` в `generic_client_cb` и `light_client_cb`, и `ESP_BLE_MESH_MODEL_OPERATION_EVT` в `tuya_model_cb`.
- [ ] **Step 3:** TIMEOUT: таймаут `GEN_ONOFF_GET`, `LIGHT_LIGHTNESS_GET`, `LIGHT_CTL_GET`. `radio_deaf` = идёт прокси-подключение или оно началось либо закончилось меньше 2 с назад (все места, где `g_proxy_connecting` становится `false`, отмечают время).
- [ ] **Step 4:** Остальные функции. `range_query`: не больше 2 попыток на адрес за загрузку, в комментарии причина (опрос страницы удвоил бы трафик).
- [ ] **Step 5:** `compile` проходит без новых предупреждений дважды: как есть и с временной строкой `cg.add_define("USE_TUYA_MESH_WEB")` в `to_code` (перед коммитом убрать). Commit `feat: core observations for the web page`.

### Task 6: Хаб

**Files:** Create: `C/web_hub.cpp`. Modify: `C/tuya_mesh.h`, `C/tuya_mesh.cpp`.

**Interfaces:** Consumes: задачи 2–5. Produces (public `TuyaMeshHub`, под макросом; вызываются из основного цикла):

```cpp
void web_set_open(bool open);
void web_tick(uint32_t now_ms);                         // опрос и мигание; мигание идёт и при закрытой странице
void web_action(uint32_t id, const weblogic::Request &r);
void web_snapshot(weblogic::Snapshot &out, uint32_t now_ms);
// TuyaMeshLight: void web_set(bool on); bool web_values(bool &on, float &brightness, float &kelvin) const;
```

- [ ] **Step 1:** `web_set_open(true)`: очистить `LinkTracker`, `FoundList`, шаги и результаты, `tmesh_core_set_observer`. `false`: снять наблюдателя и очистить. FOUND пишется прямо из задачи Bluetooth в `FoundList` под мьютексом (частое событие); ANSWER и TIMEOUT через безымянный `defer()`.
- [ ] **Step 2:** `web_tick`: обновить `set_slot` из таблицы; в маску блокировки занести слоты без записи узла, с `tmesh_core_cmd_busy` и с командой моложе 3 с (`send()` запоминает время); не опрашивать при `progress.active`; `next_due` → `tmesh_core_query` → `on_sent`. Шаги `Blinker` выполнять через `send()` с текущими яркостью и цветом сущности (яркость 0 заменить на 1.0); RESTORE шлёт состояние сущности на этот момент, поэтому команда из Sprut.Hub во время мигания побеждает.
- [ ] **Step 3:** `web_action`: сначала `refuse_reason`, затем: `provision` → `provision(macs)` (ok, если после вызова `progress.active`, иначе ok=false с текстом последнего статуса); `cancel` → `cancel_provisioning()` и признак отмены; `assign` → `assign_slot_`; `move` → тот же путь, что `swap`; `free`/`reset` → `slot_command_one_`; `forget` → `forget_slot`, затем `tmesh_core_node_delete`; `reset_node` → `tmesh_core_node_reset` (занято или нет ключа: ok=false); `delete_node` → `tmesh_core_node_delete`; `light` → `web_set`; `blink` → `Blinker::start`. Хранить 8 последних результатов; после изменения слотов `publish_slots_()`.
- [ ] **Step 4:** `web_snapshot`: слоты, узлы без слота, `records` (занято = число узлов, максимум `TMESH_MAX_NODES`), найденные с номером слота по MAC, ход привязки (`shown` после первой привязки при открытой странице), 20 последних строк статуса (из `publish_status_`), `heap_free` = свободная внутренняя память, `version` = `ESPHOME_PROJECT_VERSION` (пусто, если не задан), `built` = `App.get_build_time_string`, `esphome` = `ESPHOME_VERSION`.
- [ ] **Step 5:** `web_hub.cpp` целиком под `#ifdef USE_TUYA_MESH_WEB`. `compile` проходит как есть и с той же временной строкой `add_define`, что в задаче 5. Commit `feat: hub support for the web page`.

### Task 7: HTTP-компонент и настройка

**Files:** Create: `C/web.h`, `C/web.cpp`, `C/web/index.html` (заглушка: `<!doctype html><meta charset="utf-8"><title>Tuya Mesh Bridge</title>`), `esphome/web.yaml`. Modify: `C/__init__.py`, `esphome/tuya-mesh.yaml`, `esphome/secrets.yaml.example`.

**Interfaces:** Consumes: задача 6. Produces: `class TuyaMeshWeb : public Component, public AsyncWebHandler` с `set_hub`, `set_base`, `set_page(const uint8_t *, size_t)`; HTTP-контракт задачи 4.

- [ ] **Step 1:** Настройка:

```yaml
# esphome/web.yaml: web interface; comment out the packages line in tuya-mesh.yaml to build without it
tuya_mesh:
  web:
    port: 80
    username: admin
    password: !secret web_password
```

В `tuya-mesh.yaml` одной строкой `packages: {web: !include web.yaml}`. В `secrets.yaml.example` после Wi-Fi: `web_password: "tuya-mesh-admin"   # web interface login "admin": change it`. В рабочий файл добавить, не выводя содержимое:

```bash
grep -q '^web_password:' esphome/secrets.yaml || printf '\nweb_password: "tuya-mesh-admin"\n' >> esphome/secrets.yaml
```

- [ ] **Step 2:** `__init__.py`: опция `web` (`port` по умолчанию 80, `username` `admin`, `password` обязательный непустой); `AUTO_LOAD(config)` добавляет `web_server_base` только при `web`; при `web`: `add_define` `USE_TUYA_MESH_WEB`, `USE_WEBSERVER_AUTH`, `USE_WEBSERVER_AUTH_DIGEST`, порт и логин/пароль в `WebServerBase`, `logger.request_log_listener()`, `socket.consume_sockets(3, "tuya_mesh_web")`, страница `gzip.compress(..., mtime=0)` в `cg.progmem_array`. `FILTER_SOURCE_FILES` исключает `web.cpp`, `web_hub.cpp`, `web_logic.cpp` без макроса.
- [ ] **Step 3:** `web.cpp`:
  - `setup`: `base->init()`, `base->add_handler(this)` (он добавляет Digest), буфер 64 КБ через `RAMAllocator<char>(ALLOC_EXTERNAL)` (не выделился: страница работает без логов и пишет предупреждение), `add_log_callback`; `boot` = `esp_random()`.
  - приоритет `setup_priority::WIFI - 1.0f` (после хаба);
  - `loop`: переход открыта/закрыта → `hub->web_set_open`, очистка буфера; пока открыта, раз в 500 мс (и сразу после открытия и действия) строить `Snapshot` и менять под мьютексом; `web_tick` вызывается всегда.
  - Колбэк лога кладёт строку только при открытой странице, под мьютексом, и сам ничего не логирует.
  - `GET /`: страница с `Content-Encoding: gzip`, `Cache-Control: no-cache`. `GET /api/state?after=N`: отметить время запроса, `state_json(копия снимка, ring.read(N, 8192))`, `Cache-Control: no-store`.
  - `POST /api/action`: без `X-Tuya-Mesh: 1` → 400 `{"error":"missing header"}`; ошибка `parse_request` → 400; привязка идёт и действие не `cancel` → 409; иначе `{"id":N}` и `defer()`. Тексты ошибок через то же экранирование JSON.
  - В обработчиках нет крупных буферов на стеке (стек httpd 4,5 КБ) и обращений к сущностям.
- [ ] **Step 4:** `compile` с `web:` проходит; в `src/esphome/core/defines.h` есть `USE_TUYA_MESH_WEB`.
- [ ] **Step 5:** Закомментировать строку `packages`, `compile` проходит, `strings .esphome/build/tuya-mesh-bridge/build/firmware.elf | grep -c "X-Tuya-Mesh"` выводит `0`. Вернуть строку, `compile`.
- [ ] **Step 6:** Commit `feat: web server for the bridge (optional)`.

### Task 8: Страница и мок

**Files:** Modify: `C/web/index.html`. Create: `tools/web_mock.py`, `tests/contract_test.py`.

**Interfaces:** Consumes: JSON и действия задачи 4. Produces: `web_mock.state(after: int) -> dict`; `python3 tools/web_mock.py [port]` (по умолчанию 8099) отдаёт `/`, `/api/state`, `/api/action`.

- [ ] **Step 1:** `tests/contract_test.py`: собирает тестовый бинарник, берёт `--sample`, сравнивает рекурсивно наборы ключей и типы (null совместим с любым) с `web_mock.state(0)`; у массивов объединяет ключи всех элементов. Запуск падает: мока нет.
- [ ] **Step 2:** Мок с данными прототипа (слоты, «без слота», найденные, привязка по таймеру, строки лога); действия меняют его состояние; параметр `?scenario=notready|reboot|dropped` включает эти случаи; в логе строка `<img src=x onerror=alert(1)> "q"`. `tests/run.sh` печатает `OK`.
- [ ] **Step 3:** Страница: разметка и стили из прототипа без демо-кнопок, пометок «пример» и имитации; в подвале остаётся свободная внутренняя память (`heap`). Данные только из API:
  - один запрос за раз, таймаут 5 с, раз в 2 с, пока `!document.hidden`; после 3 неудач «нет связи», кнопки отключены;
  - `ready:false` показывает «подключаюсь»; смена `boot`: сброс курсора и строка «— плата перезагрузилась —»; `dropped > 0`: «— пропущено N строк —»; первая строка ленты «— Строки, записанные до открытия страницы, недоступны —»;
  - действия `POST` формой с `X-Tuya-Mesh: 1`; ошибка и результат по `id` показываются под шапкой;
  - всё из платы выводится через `textContent` или экранирование;
  - подтверждения «сбросить», «удалить запись», «забыть» и предупреждение о группах при перемещении: тексты из прототипа;
  - отключение «Привязать выбранные»: пусто, больше 8, мало свободных слотов, `records.used + выбранные (без тех, чей MAC уже в nodes) > 12`;
  - конфиг: файл `tuya-mesh-slots-ГГГГ-ММ-ДД.json` по формату спецификации, подпись «Ключей сети в файле нет»; поле «или адрес вручную» как в прототипе; лог скачивается файлом `.log`.
- [ ] **Step 4:** Запустить мок через `preview_start` (`.claude/launch.json`, не коммитить) и в браузере пройти: все действия обеих таблиц; привязку и отмену; паузу, очистку, оба скачивания; три сценария; остановку мока («нет связи») и запуск; ширину 375 px без горизонтальной прокрутки; обе темы; строку с `<img>` видно как текст; консоль без ошибок; без внешних запросов.
- [ ] **Step 5:** `compile` проходит. Commit `feat: web page and mock server`.

### Task 9: Проверка на плате (вместе с владельцем)

**Files:** Temporary: `esphome/measure.yaml` (удалить в конце). Исправления по итогам в файлах задач 2–8.

- [x] **Step 1:** `tests/run.sh` и обе сборки проходят. Записать размеры обеих (как в задаче 1). Сделано 2026-11-30
  после правок по ревью: без `web:` 1 482 384 / 162 664, с `web:` 1 547 232 / 164 016 (прошивка / статическая
  внутренняя память); последняя сборка с `web:`, время сборки 19:44:37. Пароль `web_password` владелец сменил.
- [ ] **Step 2:** Предупредить о перезагрузке, получить согласие. В `measure.yaml` к строке кучи добавить запас стека
  задачи HTTP (стек 4512 байт, в обработчике буфер URL 513 байт и `snprintf`):
  `TaskHandle_t h = xTaskGetHandle("httpd"); if (h) ESP_LOGW("heap", "httpd stack free=%u", (unsigned) uxTaskGetStackHighWaterMark(h));`.
  Прошить `measure.yaml` без `web:`, 3 минуты лог: `free`, `min`. Прошить `measure.yaml` с `web:`.
- [ ] **Step 3:** Открыть `http://tuya-mesh-bridge.local/`: просит пароль, неверный отклоняется. Пароль не печатать
  и не передавать в командах: без входа `curl -s -o /dev/null -w "%{http_code}" -d action=cancel http://<host>/api/action`
  даёт 401; во вкладке страницы (вход уже есть) `fetch("api/action", {method: "POST", body: new URLSearchParams({action: "cancel"})}).then(r => r.status)`
  без заголовка даёт 400.
- [ ] **Step 4:** С открытой страницей 10 минут: `free`, `min` (допуски из Global Constraints), запас стека httpd,
  Sprut.Hub не теряет связь, версия и время сборки верны, Sprut.Hub видит то же устройство и сущности. Затем две
  вкладки сразу (телефон и компьютер): у обеих одинаковые строки лога; `min` во время привязки (поток строк лога);
  переподключение API при двух открытых вкладках (`tools/states.py`, Sprut.Hub). Закрыть вкладку больше чем на 10 с
  и открыть снова: строки «плата перезагрузилась» нет.
- [ ] **Step 5:** Спросить владельца, какие лампы можно трогать. Статусы (записать время определения); лампа без питания становится «не отвечает» в пределах минуты; «мигнуть» с закрытием страницы возвращает состояние; **«мигнуть» на выключенной лампе, глядя в Sprut.Hub: там лампа не переключается, после мигания лампа выключена**; обмен слотов и обратно; освободить и назначить; найденные; оба скачивания; строка `restore` принимается `tools/slot.py`. После «Удалить запись» прокси-подключения в логе продолжаются ко всем оставшимся лампам (исправление дыр в таблице узлов).
- [ ] **Step 6:** **Главное:** владелец сбрасывает одну лампу; «Забыть», привязка при открытой странице; в логе `node 0x.... configured` без `went back to unprovisioned`. Повторить с закрытием страницы посреди привязки. Неудача: на время привязки страница опрашивает раз в 5 с и плата не отдаёт строки лога; повторить.
- [ ] **Step 7:** Закрыть страницу: через 10 с в логе нет запросов состояния ламп. Прошить обычный `tuya-mesh.yaml`, удалить `measure.yaml`, записать все числа. Commit исправлений `fix: web interface board verification`.

Непройденный или непроверенный пункт не отмечать, а назвать в отчёте.

### Task 10: Документация

**Files:** Modify: `README.md`, `docs/protocol.md`, `esphome/README.md`, `AGENTS.md`, спецификация (статус).

- [ ] **Step 1:** `README.md`: раздел «Веб-интерфейс» (адрес, что умеет, пароль и «смените», без HTTPS, как отключить одной строкой, конфиг не является резервной копией, строку `restore` длиннее 200 символов вводить в `Slot command` частями, лог и конфиг содержат MAC); таблица размера «с веб-интерфейсом / без» (прошивка, статическая внутренняя память, свободная при открытой странице) только измеренными числами с версией ESPHome и датой; `swap A B` в таблице команд; `web_password` в «Установке»; английское резюме упоминает отключаемый интерфейс.
- [ ] **Step 2:** `docs/protocol.md`: опрос и статусы, прокси и «глухие» запросы, ограничение запроса диапазона, измеренное время определения. `esphome/README.md`: новые файлы, `tests/run.sh`, мок. `AGENTS.md`: команды тестов и мока, правило поднимать `project.version` при изменении поведения, две сборки перед завершением, строка «There are no unit tests» заменена.
- [ ] **Step 3:** `grep -rnE "192\.168\.|([0-9A-F]{2}:){5}[0-9A-F]{2}" README.md docs esphome/*.yaml` показывает только примерные `DC:23:4F:…`; `git status` без секретов, логов и `measure.yaml`.
- [ ] **Step 4:** Commit `docs: web interface`.
