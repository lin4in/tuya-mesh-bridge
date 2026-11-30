"""Stand-in for the board's web interface, to work on the page without a board (standard library only).
Usage: python3 tools/web_mock.py [port]        (default 8099), then open http://localhost:8099/
Serves esphome/components/tuya_mesh/web/index.html as it is on disk (no login), /api/state and /api/action with
made-up lamps (example MACs only). Pairing is sped up to seconds.
Switch the mock with GET /mock/<mode>: normal, notready, offline, reboot (once), dropped (once), reset,
zeroboot (once: the answer an earlier board build gave right after the page was opened, {"ready":false,"boot":0}).
The JSON shape must match the board's: tests/contract_test.py compares state(0) with state_json."""
import json
import pathlib
import random
import re
import sys
import threading
import time
import urllib.parse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

PAGE = pathlib.Path(__file__).resolve().parent.parent / "esphome/components/tuya_mesh/web/index.html"
FW = {"version": "1.1.0", "built": "2026-11-30 14:20:00 +0300", "esphome": "2026.10.2"}
P = "DC:23:4F:70:"  # example MACs (README placeholder prefix)
MAC_RE = re.compile(r"^([0-9A-Fa-f]{2}:){5}[0-9A-Fa-f]{2}$")
LOCK = threading.RLock()


def hexa(a: int) -> str:
    return f"0x{a:04X}"


class Mock:
    def __init__(self):
        now = time.monotonic()
        self.boot = random.randint(1, 2**31)
        self.mode = "normal"
        self.drop_once = False
        self.zero_boot_once = False
        self.status = "provisioner enabled err=0"
        self.slots = [None] * 12

        def lamp(i, tail, addr, on, target, node=True):
            self.slots[i] = {"addr": addr, "mac": P + tail, "node": node, "on": on, "target": target,
                             "link": "checking", "reveal": now + 1.5 + i * 0.8, "answer": None, "blink": 0.0}

        lamp(0, "12:34", 0x05, True, "ok")
        lamp(1, "56:78", 0x25, True, "ok")
        lamp(2, "3A:C1", 0x26, False, "lost")
        lamp(3, "9B:02", 0x27, False, "lost")
        lamp(4, "77:E5", 0x28, True, "ok")
        lamp(6, "41:0D", 0x2A, False, "ok")
        lamp(7, "C8:19", 0x2B, False, "lost", node=False)
        self.nodes = [{"addr": 0x29, "mac": P + "9A:01", "key": True}, {"addr": 0x0C, "mac": P + "EE:40", "key": False}]
        self.found = [{"mac": P + t, "rssi": r, "seen": now} for t, r in
                      (("A1:10", -52), ("A1:11", -67), ("B7:F3", -88), ("9B:02", -60), ("EE:40", -71))]
        self.weak = {P + "B7:F3"}  # these drop their pairing (a failed lamp in the queue)
        self.next_addr = 0x2C
        self.job = {"active": False, "shown": False, "cancelled": False, "index": 0, "total": 0, "ok": 0, "failed": 0}
        self.queue, self.phase, self.phase_at = [], 0, 0.0
        self.steps, self.step_id = [], 0
        self.results = [{"id": 0, "ok": True, "text": "mock started"}]
        self.log, self.next_n, self.last_log = [], 1, now
        self.pending = []  # (time, callable)
        self.say("provisioner enabled err=0")
        self.add_log(3, "[I][tuya_mesh.web:61]: web page opened: polling the lamps")
        self.add_log(2, '[W][tuya_mesh:187]: <img src=x onerror=alert(1)> "q" & \\ test of escaping')

    # ------------------------------------------------------------ helpers
    def add_log(self, level, text):
        self.log.append((self.next_n, level, text))
        self.next_n += 1
        del self.log[:-2000]

    def say(self, text):
        self.status = text
        self.step_id += 1
        self.steps.append({"id": self.step_id, "text": text})
        del self.steps[:-20]
        self.add_log(3, f"I ({int(time.monotonic() * 1000)}) tuya_mesh_core: {text}")

    def result(self, rid, ok, text):
        self.results.append({"id": rid, "ok": ok, "text": text})
        del self.results[:-8]

    def free_slots(self):
        return [i for i, s in enumerate(self.slots) if s is None]

    def slot_of(self, mac):
        for i, s in enumerate(self.slots):
            if s and s["mac"] == mac:
                return i + 1
        return None

    # ------------------------------------------------------------ simulation
    def tick(self):
        now = time.monotonic()
        for at, fn in [p for p in self.pending if p[0] <= now]:
            self.pending.remove((at, fn))
            fn()
        for i, s in enumerate(self.slots):
            if not s:
                continue
            if s["link"] == "checking" and now >= s["reveal"]:
                s["link"] = "lost" if not s["node"] else s["target"]
                self.add_log(3 if s["link"] == "ok" else 2,
                             f"[D][tuya_mesh:540]: light status 0x{s['addr']:04X}" if s["link"] == "ok"
                             else f"W ({int(now * 1000)}) tuya_mesh_core: light timeout 0x{s['addr']:04X}")
            if s["link"] == "ok" and (s["answer"] is None or now - s["answer"] > 12 + i):
                s["answer"] = now
        for f in self.found:
            f["seen"] = now - random.random() * 4
        if now - self.last_log > 1.4 and self.mode != "offline":
            self.last_log = now
            live = [s for s in self.slots if s and s["link"] == "ok"]
            if live:
                s = random.choice(live)
                self.add_log(5, f"I ({int(now * 1000)}) tuya_mesh_core: light cb event=0 op=0x825D "
                                f"addr=0x{s['addr']:04X} err=0")
        self.pair_tick(now)

    def pair_tick(self, now):
        j = self.job
        if not j["active"] or now < self.phase_at:
            return
        mac = self.queue[j["index"]]
        if self.phase == 0:
            self.say(f"waiting for {mac} (120 s) [{j['index'] + 1}/{j['total']}]")
        elif self.phase == 1:
            self.say("provisioning link open")
        elif self.phase == 2:
            self.addr_now = self.next_addr
            self.next_addr += 1
            self.say(f"provisioned unicast {hexa(self.addr_now)} elements=1")
        elif self.phase == 3:
            self.say(f"configuring {hexa(self.addr_now)}")
        else:
            if mac in self.weak:
                j["failed"] += 1
                self.say(f"lamp {mac} went back to unprovisioned 34 s after provisioning")
            else:
                i = self.free_slots()[0]
                self.slots[i] = {"addr": self.addr_now, "mac": mac, "node": True, "on": True, "target": "ok",
                                 "link": "ok", "reveal": now, "answer": now, "blink": 0.0}
                self.found = [f for f in self.found if f["mac"] != mac]
                j["ok"] += 1
                self.say(f"light {i + 1} -> mesh {hexa(self.addr_now)} ready")
            if j["index"] + 1 < j["total"]:
                j["index"] += 1
                self.phase, self.phase_at = 0, now + 0.8
                return
            j["active"] = False
            self.say(f"provisioning queue finished: {j['ok']} provisioned, {j['failed']} skipped")
            return
        self.phase += 1
        self.phase_at = now + 1.2

    # ------------------------------------------------------------ API
    def state(self, after):
        with LOCK:
            self.tick()
            if self.zero_boot_once:
                self.zero_boot_once = False
                return {"ready": False, "boot": 0}
            if self.mode == "notready":
                return {"ready": False, "boot": self.boot}
            now = time.monotonic()
            slots = []
            for i, s in enumerate(self.slots):
                if s is None:
                    slots.append({"slot": i + 1, "addr": None})
                    continue
                slots.append({"slot": i + 1, "addr": hexa(s["addr"]), "mac": s["mac"], "node": s["node"],
                              "link": s["link"], "age": None if s["answer"] is None else int(now - s["answer"]),
                              "on": s["on"], "blink": s["blink"] > now})
            if after > self.next_n - 1:
                after = 0
            lines, size = [], 0
            for n, level, text in self.log:
                if n <= after:
                    continue
                if lines and size + len(text) > 8192:
                    break
                lines.append({"n": n, "l": level, "t": text})
                size += len(text)
            dropped = 12 if self.drop_once and after else 0
            self.drop_once = False
            records = sum(1 for s in self.slots if s and s["node"]) + len(self.nodes)
            return {
                "ready": True, "boot": self.boot, "heap": 96000 + random.randint(-2000, 2000), "fw": FW,
                "status": self.status, "job": dict(self.job), "steps": list(self.steps), "slots": slots,
                "nodes": [{"addr": hexa(n["addr"]), "mac": n["mac"], "key": n["key"]} for n in self.nodes],
                "records": {"used": records, "max": 12},
                "found": [{"mac": f["mac"], "rssi": f["rssi"], "age": int(now - f["seen"]),
                           "slot": self.slot_of(f["mac"])} for f in self.found],
                "results": list(self.results),
                "log": {"next": lines[-1]["n"] if lines else after, "dropped": dropped, "lines": lines},
            }

    def action(self, form):
        """-> (http code, body dict)"""
        with LOCK:
            self.tick()
            a = form.get("action", "")
            acts = {"provision", "cancel", "assign", "move", "free", "reset", "forget", "reset_node", "delete_node",
                    "light", "blink"}
            if a not in acts:
                return 400, {"error": f"unknown action '{a}'"}

            def slot_arg(name):
                v = form.get(name, "")
                return int(v) if v.isdigit() and 1 <= int(v) <= 12 else None

            slot, to = slot_arg("slot"), slot_arg("to")
            if a in ("assign", "move", "free", "reset", "forget", "light", "blink") and slot is None:
                return 400, {"error": "bad slot: use 1..12"}
            if a == "move" and (to is None or to == slot):
                return 400, {"error": "bad target slot: use 1..12"}
            addr = None
            if a in ("assign", "reset_node", "delete_node"):
                m = re.fullmatch(r"(0[xX])?([0-9A-Fa-f]{1,4})", form.get("addr", ""))
                addr = int(m.group(2), 16) if m else 0
                if not 2 <= addr <= 0x7FFF:
                    return 400, {"error": "bad mesh address: use 0x0002..0x7FFF"}
            mac = form.get("mac", "").upper()
            if a == "assign" and mac and not MAC_RE.match(mac):
                return 400, {"error": "bad MAC: six hex pairs separated by ':'"}
            macs = [m.upper() for m in re.split(r"[,; \r\n\t]+", form.get("macs", "")) if m]
            if a == "provision" and (not macs or len(macs) > 8 or not all(MAC_RE.match(m) for m in macs)):
                return 400, {"error": "bad MAC list: 1 to 8 MACs"}
            if a == "light" and form.get("on") not in ("0", "1"):
                return 400, {"error": "on must be 0 or 1"}

            def seen_arg(name):  # what the page showed in a slot, 0 = free
                v = form.get(name, "")
                if not v:
                    return None
                m = re.fullmatch(r"(0[xX])?([0-9A-Fa-f]{1,4})", v)
                return int(m.group(2), 16) if m and (v == "0" or 2 <= int(m.group(2), 16) <= 0x7FFF) else -1

            seen, to_seen = seen_arg("seen"), seen_arg("to_seen")
            if -1 in (seen, to_seen):
                return 400, {"error": "bad seen: a mesh address or 0"}
            if self.job["active"] and a != "cancel":
                return 409, {"error": "pairing is running: wait for it or cancel it"}
            if self.mode == "offline":
                return 503, {"error": "offline"}
            rid = self.next_id = getattr(self, "next_id", 0) + 1
            self.pending.append((time.monotonic() + 0.3, lambda: self.apply(rid, a, slot, to, addr, mac, macs, form, seen, to_seen)))
            return 200, {"id": rid}

    def apply(self, rid, a, slot, to, addr, mac, macs, form, seen=None, to_seen=None):
        s = self.slots[slot - 1] if slot else None
        in_slot = any(x and x["addr"] == addr for x in self.slots)
        cur = lambda n: self.slots[n - 1]["addr"] if self.slots[n - 1] else 0
        refuse = None
        if (seen is not None and slot and cur(slot) != seen) or (to_seen is not None and to and cur(to) != to_seen):
            refuse = "the slot changed since the page was drawn: check it and try again"
        elif a == "assign" and in_slot:
            refuse = "this lamp is already in a slot: move it from there"
        elif a in ("free", "reset", "forget", "light", "blink", "move") and s is None:
            refuse = "the slot is free"
        elif a == "assign" and s is not None:
            refuse = "the slot is taken: free it or move its lamp first"
        elif a in ("reset_node", "delete_node") and in_slot:
            refuse = "the lamp is in a slot: free the slot first"
        elif a == "forget" and not any(f["mac"] == s["mac"] for f in self.found):
            refuse = "the lamp in this slot is not in pairing mode"
        if refuse:
            return self.result(rid, False, refuse)
        now = time.monotonic()
        if a == "provision":
            self.queue = macs
            self.job = {"active": True, "shown": True, "cancelled": False, "index": 0, "total": len(macs), "ok": 0,
                        "failed": 0}
            self.phase, self.phase_at = 0, now
            return self.result(rid, True, "pairing started")
        if a == "cancel":
            was = self.job["active"]
            self.job.update(active=False, cancelled=True)
            self.say("provisioning cancelled")
            return self.result(rid, was, "pairing cancelled" if was else "pairing was not running")
        if a == "assign":
            node = next((n for n in self.nodes if n["addr"] == addr), None)
            if node:
                self.nodes.remove(node)
            self.slots[slot - 1] = {"addr": addr, "mac": node["mac"] if node else (mac or None),
                                    "node": bool(node or mac), "on": False, "target": "ok", "link": "checking",
                                    "reveal": now + 1.5, "answer": None, "blink": 0.0}
            text = f"slot {slot} -> {hexa(addr)}"
        elif a == "move":
            self.slots[slot - 1], self.slots[to - 1] = self.slots[to - 1], self.slots[slot - 1]
            text = f"swapped slots {slot} and {to}"
        elif a in ("free", "forget", "reset"):
            self.slots[slot - 1] = None
            if a == "free" and s["node"]:
                self.nodes.append({"addr": s["addr"], "mac": s["mac"], "key": True})
                text = f"slot {slot} freed (lamp {hexa(s['addr'])} stays paired; {slot}={hexa(s['addr'])} puts it back)"
            elif a == "forget":
                text = f"slot {slot} freed, record {hexa(s['addr'])} deleted (err=0): pair the lamp again"
            else:
                text = f"slot {slot} freed, resetting lamp {hexa(s['addr'])}"
                self.pending.append((now + 2, lambda: (self.say(f"lamp {hexa(s['addr'])} reset: it is back in pairing "
                                                                 "mode (node deleted err=0)"),
                                                        self.found.append({"mac": s["mac"], "rssi": -58, "seen": now}))))
        elif a == "reset_node":
            node = next((n for n in self.nodes if n["addr"] == addr), None)
            if not node or not node["key"]:
                return self.result(rid, False, f"no device key for {hexa(addr)}: reset the lamp by hand")
            self.nodes.remove(node)
            return self.result(rid, True, f"resetting lamp {hexa(addr)}")
        elif a == "delete_node":
            self.nodes = [n for n in self.nodes if n["addr"] != addr]
            return self.result(rid, True, f"record {hexa(addr)} deleted err=0")
        elif a == "light":
            s["on"] = form.get("on") == "1"
            return self.result(rid, True, f"Light {slot}: {'on' if s['on'] else 'off'}")
        else:  # blink
            if s["blink"] > now:
                return self.result(rid, False, f"Light {slot} is already blinking")
            s["blink"] = now + 6
            return self.result(rid, True, f"Light {slot} blinks 3 times")
        self.say(text)
        self.result(rid, True, text)


MOCK = Mock()


def state(after: int) -> dict:
    return MOCK.state(after)


class Handler(BaseHTTPRequestHandler):
    def log_message(self, *args):
        pass

    def send(self, code, body, ctype="application/json"):
        data = body if isinstance(body, bytes) else json.dumps(body).encode()
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(data)))
        self.send_header("Cache-Control", "no-store")
        self.end_headers()
        self.wfile.write(data)

    def do_GET(self):
        global MOCK
        url = urllib.parse.urlsplit(self.path)
        if url.path == "/":
            return self.send(200, PAGE.read_bytes(), "text/html; charset=utf-8")
        if url.path == "/api/state":
            if MOCK.mode == "offline":
                return self.send(503, {"error": "offline"})
            after = urllib.parse.parse_qs(url.query).get("after", ["0"])[0]
            return self.send(200, state(int(after) if after.isdigit() else 0))
        if url.path.startswith("/mock/"):
            mode = url.path[6:]
            with LOCK:
                if mode == "reset":
                    MOCK = Mock()
                elif mode == "reboot":
                    MOCK.boot = random.randint(1, 2**31)
                    MOCK.log, MOCK.next_n = [], 1
                    MOCK.add_log(3, "[I][app:100]: ESPHome version 2026.10.2 (the board restarted)")
                elif mode == "dropped":
                    MOCK.drop_once = True
                elif mode == "zeroboot":
                    MOCK.zero_boot_once = True
                elif mode in ("normal", "notready", "offline"):
                    MOCK.mode = mode
                else:
                    return self.send(404, b"modes: normal notready offline reboot dropped zeroboot reset", "text/plain")
            return self.send(200, f"mock: {mode}".encode(), "text/plain")
        self.send(404, b"not found", "text/plain")

    def do_POST(self):
        if urllib.parse.urlsplit(self.path).path != "/api/action":
            return self.send(404, b"not found", "text/plain")
        if self.headers.get("X-Tuya-Mesh") != "1":
            return self.send(400, {"error": "missing header"})
        body = self.rfile.read(int(self.headers.get("Content-Length", "0"))).decode()
        form = {k: v[0] for k, v in urllib.parse.parse_qs(body, keep_blank_values=True).items()}
        self.send(*MOCK.action(form))


if __name__ == "__main__":
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 8099
    print(f"web mock on http://localhost:{port}/  (modes: /mock/normal notready offline reboot dropped reset)")
    ThreadingHTTPServer(("127.0.0.1", port), Handler).serve_forever()
