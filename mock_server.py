#!/usr/bin/env python3
"""
Local mock server for the Automatic School Bell dashboard.

This is a DEV-ONLY preview harness. It does NOT run the real firmware — the
`.ino` is ESP32 code that needs physical hardware. Instead it:

  1. Extracts the real DASHBOARD_HTML string out of AutomaticSchoolBell.ino
     (so the UI you see is exactly the one the device serves), and
  2. Fakes every REST endpoint the dashboard's JavaScript calls, using
     in-memory data, so the page is fully interactive.

Run:   python3 mock_server.py
Open:  http://localhost:8080
"""

import json
import re
import time
from datetime import datetime
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import urlparse, parse_qs

PORT = 8080
INO_FILE = Path(__file__).with_name("AutomaticSchoolBell.ino")
ADMIN_KEY = "ChangeMe_SetAStrongKey"  # matches the sketch's default


# ---------------------------------------------------------------------------
# Pull the real dashboard HTML out of the firmware source
# ---------------------------------------------------------------------------
def load_raw_html(var_name: str) -> str:
    """Pull a `const char VAR[] PROGMEM = R"rawhtml( ... )rawhtml";` literal
    out of the firmware source so the preview always matches the real page."""
    src = INO_FILE.read_text(encoding="utf-8", errors="replace")
    m = re.search(
        var_name + r'\[\]\s*PROGMEM\s*=\s*R"rawhtml\((.*?)\)rawhtml";',
        src,
        re.DOTALL,
    )
    if not m:
        raise SystemExit(f"Could not find {var_name} in the .ino file.")
    # The device's htmlProcessor() replaces %ADMIN_KEY% at serve time.
    return m.group(1).replace("%ADMIN_KEY%", ADMIN_KEY)


DASHBOARD_HTML = load_raw_html("DASHBOARD_HTML")
PORTAL_HTML = load_raw_html("PORTAL_HTML")


# ---------------------------------------------------------------------------
# Fake in-memory device state
# ---------------------------------------------------------------------------
STATE = {
    "profile": "Summer",
    "volume": 80,
    "muted": False,
    "files": ["assembly.mp3", "chime.mp3", "lunch.mp3", "period.mp3", "dispersal.mp3"],
    "schedules": {
        "Summer": [
            {"hour": 7, "minute": 30, "file": "assembly.mp3", "label": "Prayer Bell"},
            {"hour": 8, "minute": 0, "file": "chime.mp3", "label": "Period 1"},
            {"hour": 8, "minute": 45, "file": "chime.mp3", "label": "Period 2"},
            {"hour": 9, "minute": 30, "file": "chime.mp3", "label": "Period 3"},
            {"hour": 10, "minute": 15, "file": "lunch.mp3", "label": "Short Break"},
            {"hour": 11, "minute": 0, "file": "chime.mp3", "label": "Period 4"},
            {"hour": 12, "minute": 30, "file": "lunch.mp3", "label": "Lunch Break"},
            {"hour": 13, "minute": 15, "file": "chime.mp3", "label": "Period 5"},
            {"hour": 14, "minute": 45, "file": "dispersal.mp3", "label": "Dispersal"},
        ],
        "Winter": [
            {"hour": 8, "minute": 30, "file": "assembly.mp3", "label": "Prayer Bell"},
            {"hour": 9, "minute": 0, "file": "chime.mp3", "label": "Period 1"},
            {"hour": 13, "minute": 0, "file": "lunch.mp3", "label": "Lunch Break"},
            {"hour": 15, "minute": 30, "file": "dispersal.mp3", "label": "Dispersal"},
        ],
        "Exam": [
            {"hour": 9, "minute": 0, "file": "chime.mp3", "label": "Exam Start"},
            {"hour": 12, "minute": 0, "file": "chime.mp3", "label": "Exam End"},
        ],
    },
    # month (1-12) -> 32-bit day bitmask
    "holidays": {},
    "storage_total": 8 * 1024 * 1024 * 1024,  # 8 GB card
    "wifi": {"connected": True, "ssid": "Staffroom-WiFi", "ip": "192.168.1.42", "rssi": -58},
}


def used_bytes() -> int:
    # ~1.2 MB per fake track so the storage bar shows something believable
    return len(STATE["files"]) * 1_200_000


class Handler(BaseHTTPRequestHandler):
    def log_message(self, fmt, *args):  # quieter console
        print(f"  {self.command} {self.path.split('?')[0]}")

    # -- helpers ----------------------------------------------------------
    def _send(self, code, body, ctype="text/plain"):
        if isinstance(body, (dict, list)):
            body = json.dumps(body)
            ctype = "application/json"
        data = body.encode("utf-8") if isinstance(body, str) else body
        self.send_response(code)
        self.send_header("Content-Type", ctype)
        self.send_header("Content-Length", str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def _params(self):
        return {k: v[0] for k, v in parse_qs(urlparse(self.path).query).items()}

    def _authed(self, p):
        return p.get("key") == ADMIN_KEY

    def _schedule_json(self):
        events = STATE["schedules"][STATE["profile"]]
        return {
            "profile": STATE["profile"],
            "events": [
                {"index": i, "hour": e["hour"], "minute": e["minute"],
                 "file": e["file"], "label": e["label"]}
                for i, e in enumerate(events)
            ],
        }

    # -- routing ----------------------------------------------------------
    def do_GET(self):
        route = urlparse(self.path).path
        p = self._params()

        if route == "/":
            return self._send(200, DASHBOARD_HTML, "text/html")

        if route in ("/portal", "/setup"):
            # On the real device this page is what "/" serves while WiFi is
            # not yet connected; exposed here on its own path for previewing.
            return self._send(200, PORTAL_HTML, "text/html")

        if route == "/time":
            n = datetime.now()
            return self._send(200, {
                "yr": n.year, "mo": n.month, "d": n.day,
                "h": n.hour, "m": n.minute, "s": n.second,
                "w": int(n.strftime("%w")),
            })

        if route == "/get-volume":
            return self._send(200, str(STATE["volume"]))

        if route == "/api/bell-status":
            return self._send(200, {"playing": False, "preBell": False,
                                    "muted": STATE["muted"]})

        if route == "/api/list-files":
            return self._send(200, STATE["files"])

        if route == "/api/storage-info":
            return self._send(200, {"total": STATE["storage_total"], "used": used_bytes()})

        if route == "/api/get-schedule":
            return self._send(200, self._schedule_json())

        if route == "/api/get-holidays":
            month = int(p.get("month", 1))
            return self._send(200, {"mask": STATE["holidays"].get(month, 0)})

        if route == "/api/wifi-status":
            return self._send(200, STATE["wifi"])

        if route == "/api/_mock/toggle-wifi":
            # Preview-only helper: flip connected state so you can see both
            # the connected and disconnected header icon styles without hardware.
            STATE["wifi"]["connected"] = not STATE["wifi"]["connected"]
            return self._send(200, STATE["wifi"])

        if route == "/api/set-volume":
            if not self._authed(p):
                return self._send(401, "Unauthorized")
            STATE["volume"] = max(0, min(100, int(p.get("val", 80))))
            return self._send(200, "OK")

        return self._send(404, "Not Found")

    def do_POST(self):
        route = urlparse(self.path).path
        p = self._params()

        # read the body once: /save-wifi sends urlencoded fields here, /upload
        # sends a multipart file. The admin key always rides in the query string.
        length = int(self.headers.get("Content-Length", 0) or 0)
        raw = self.rfile.read(length).decode("utf-8", "replace") if length else ""
        if raw and "multipart/form-data" not in self.headers.get("Content-Type", ""):
            for k, v in parse_qs(raw).items():
                p.setdefault(k, v[0])

        # every POST endpoint in the sketch requires the admin key
        if not self._authed(p):
            return self._send(401, "Unauthorized")

        if route == "/api/toggle-mute":
            STATE["muted"] = not STATE["muted"]
            return self._send(200, "Muted Toggled")

        if route == "/api/change-profile":
            name = p.get("name")
            if name in STATE["schedules"]:
                STATE["profile"] = name
                return self._send(200, "OK")
            return self._send(400, "Invalid Request")

        if route == "/api/add-bell":
            events = STATE["schedules"][STATE["profile"]]
            hh, mm = int(p.get("hour", 0)), int(p.get("minute", 0))
            if any(e["hour"] == hh and e["minute"] == mm for e in events):
                return self._send(409, "Duplicate bell time")
            if len(events) >= 30:
                return self._send(429, "Cache Limit Reached")
            events.append({
                "hour": hh,
                "minute": mm,
                "file": p.get("file", ""),
                "label": p.get("label", "Bell") or "Bell",
            })
            events.sort(key=lambda e: (e["hour"], e["minute"]))  # sketch keeps it sorted
            return self._send(200, "OK")

        if route == "/api/delete-bell":
            events = STATE["schedules"][STATE["profile"]]
            idx = int(p.get("index", -1))
            if 0 <= idx < len(events):
                events.pop(idx)
                return self._send(200, "OK")
            return self._send(400, "Bad Index")

        if route == "/api/play-file":
            print(f"    [mock] ♪ would play {p.get('file')!r} over the PA")
            return self._send(200, "OK")

        if route == "/api/delete-file":
            f = p.get("file", "")
            if f in STATE["files"]:
                STATE["files"].remove(f)
                return self._send(200, "OK")
            return self._send(404, "Target File Missing")

        if route == "/api/save-holidays":
            month = int(p.get("month", 1))
            STATE["holidays"][month] = int(p.get("mask", 0))
            return self._send(200, "OK")

        if route == "/save-wifi":
            ssid = p.get("ssid", "").strip()
            if ssid:
                STATE["wifi"]["connected"] = True
                STATE["wifi"]["ssid"] = ssid
            return self._send(200, "<h3>Rebooting system...</h3>", "text/html")

        if route == "/upload":
            m = re.search(r'filename="([^"]*)"', raw)
            name = (m.group(1) if m else "").replace("\\", "/").split("/")[-1].strip()
            if name and name.lower().endswith(".mp3") and name not in STATE["files"]:
                STATE["files"].append(name)
            # mirror the firmware's response: brief message, then back to /
            return self._send(200,
                              "<h3>Track synchronized! Refreshing system.</h3>"
                              "<script>setTimeout(()=>window.location='/', 1500);</script>",
                              "text/html")

        return self._send(404, "Not Found")


if __name__ == "__main__":
    print("=" * 60)
    print(" Automatic School Bell — LOCAL UI PREVIEW (mock backend)")
    print("=" * 60)
    print(f"  Dashboard : http://localhost:{PORT}")
    print(f"  Admin key : {ADMIN_KEY}")
    print("  Data is fake & in-memory (resets on restart). Ctrl+C to stop.")
    print("=" * 60)
    ThreadingHTTPServer(("127.0.0.1", PORT), Handler).serve_forever()
