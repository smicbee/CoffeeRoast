#!/usr/bin/env python3
"""Phone-width browser regression: Auto-Stop must be visible, typeable and savable.

Runs the device page and the USB controller page in headless Chromium against the
loopback mock. Exit code 77 (CTest skip) when Playwright/Chromium is unavailable.
"""
import functools, importlib, sys, threading
from http.server import ThreadingHTTPServer
from pathlib import Path

try:
    from playwright.sync_api import sync_playwright, expect
except ImportError:
    print("SKIP: python playwright not installed"); sys.exit(77)

sys.dont_write_bytecode = True
HERE = Path(__file__).resolve().parent
USB = HERE.parents[2] / "CoffeeRoast V2"
sys.path.insert(0, str(HERE))
mock = importlib.import_module("mock_device_ui_server")
TYPES = {".html": "text/html", ".js": "text/javascript", ".css": "text/css"}
saved = []


class Handler(mock.Handler):
    usb = False

    def log_message(self, *args):
        pass

    def do_GET(self):
        path = self.path.split("?")[0]
        if self.usb and not path.startswith("/api/"):
            target = USB / ("roaster.html" if path == "/" else path.lstrip("/"))
            body = target.read_bytes() if target.is_file() else b""
            if target.name == "roaster-usb-bridge.js":
                body = b""  # no USB device here: let the real page UI talk HTTP to the mock
            self.send_response(200 if target.is_file() else 404)
            self.send_header("Content-Type", TYPES.get(target.suffix, "application/octet-stream"))
            self.send_header("Content-Length", str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            return
        super().do_GET()

    def do_PUT(self):
        if self.path == "/api/v1/auto-stop":
            saved.append({k.lower(): v for k, v in self.headers.items()})
        super().do_PUT()


def check(browser, name, usb, width):
    handler = type("H", (Handler,), {"usb": usb})
    server = ThreadingHTTPServer(("127.0.0.1", 0), handler)
    server.recovery = False
    threading.Thread(target=server.serve_forever, daemon=True).start()
    try:
        page = browser.new_page(viewport={"width": width, "height": 700}, is_mobile=True, has_touch=True)
        page.goto(f"http://127.0.0.1:{server.server_port}/")
        for selector in ("#autoStopTitle", "#autoStopMode", "#autoStopTime", "#autoStopSeconds",
                         "#saveAutoStopBtn", "#mobileRoastAction"):
            expect(page.locator(selector), f"{name}@{width} {selector}").to_be_visible(timeout=15000)
        for selector in ("#startBtn", "#stopBtn"):
            expect(page.locator(selector), f"{name}@{width} duplicate {selector}").to_be_hidden()
        expect(page.locator("#liveRecipe")).to_have_value("filter-origin", timeout=15000)
        tops = [page.locator(s).bounding_box()["y"] for s in (
            ".mobile-process-overview", "#roastBox", "#live .instrument", "#mobileRoastAction", "#controlBox")]
        assert tops == sorted(tops), f"{name}@{width}: Auto-Stop must follow the big button: {tops}"
        before = len(saved)
        page.locator("#autoStopTime").scroll_into_view_if_needed()
        page.locator("#autoStopTime").tap()
        page.keyboard.type("7")
        page.locator("#autoStopSeconds").tap()
        page.keyboard.press("Control+A")
        page.keyboard.type("30")
        page.wait_for_timeout(2500)  # polling must not overwrite the draft
        expect(page.locator("#autoStopTime")).to_have_value("7")
        expect(page.locator("#autoStopSeconds")).to_have_value("30")
        page.locator("#saveAutoStopBtn").tap()
        expect(page.locator("#autoStopTitle")).to_contain_text("07:30", timeout=10000)
        assert len(saved) == before + 1, saved
        assert saved[-1]["x-auto-stop-enabled"] == "1" and saved[-1]["x-auto-stop-mode"] == "time", saved[-1]
        assert saved[-1]["x-auto-stop-elapsed-ms"] == "450000", saved[-1]
        page.locator("#autoStopMode").select_option("temperature")
        expect(page.locator("#autoStopTemperature")).to_be_visible()
        expect(page.locator("#disableAutoStopBtn")).to_be_visible()
        page.locator("#disableAutoStopBtn").tap()
        expect(page.locator("#autoStopTitle")).to_have_text("Auto-Stop aus", timeout=10000)
        assert saved[-1]["x-auto-stop-enabled"] == "0", saved[-1]
        overflow = page.evaluate("document.documentElement.scrollWidth - innerWidth")
        assert overflow <= 0, f"{name}@{width}: horizontal overflow {overflow}px"
        page.close()
        print(f"PASS {name} {width}px: visible, typed 07:30, elapsedMs=450000, disabled again")
    finally:
        server.shutdown()
        server.server_close()
        mock.auto_stops.clear()


with sync_playwright() as playwright:
    try:
        chromium = playwright.chromium.launch()
    except Exception as error:  # browser binary missing
        print(f"SKIP: chromium unavailable: {error}"); sys.exit(77)
    for width in (320, 360, 620):
        check(chromium, "device", False, width)
        check(chromium, "usb", True, width)
    chromium.close()
