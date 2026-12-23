"""Issue #3 (3.1, 3.3): runs the shipped functions of both pages in a real browser."""
import pathlib
import re
import sys

try:
    from playwright.sync_api import sync_playwright
except ImportError:
    print("SKIP: python playwright not installed")
    sys.exit(77)

root = pathlib.Path(__file__).resolve().parents[3]
pages = [root / "firmware/standalone-v2/web/device-ui.html", root / "CoffeeRoast V2/roaster-ui.js"]


def line(source, start):
    return re.search("^" + re.escape(start) + ".*$", source, re.M).group(0)


with sync_playwright() as playwright:
    browser = playwright.chromium.launch()
    for path in pages:
        source = path.read_text()
        code = "\n".join((line(source, "function toast(text"),
                          line(source, "document.addEventListener('close'"),
                          line(source, "function fanPreviewValue()")))
        page = browser.new_page()
        page.set_content(
            "<style>#toast{position:fixed;right:8px;bottom:8px;background:#fff;z-index:9}.hidden{display:none}</style>"
            "<div id=toast class=hidden></div><dialog id=d><button>Aktivieren</button></dialog>"
            "<input id=calibrationFan type=number value=55>")
        page.add_script_tag(content="const $=s=>document.querySelector(s);const ui={};"
                            "const fanAccessibleMaximum=()=>100;const selectedDiagnosticFan=()=>30;" + code)
        visible = """() => { const r = $('#toast').getBoundingClientRect();
            return document.elementFromPoint(r.x + r.width / 2, r.y + r.height / 2) === $('#toast'); }"""
        page.evaluate("() => { $('#d').showModal(); toast('Fehler', true); }")
        assert page.evaluate(visible), f"{path.name}: error hidden behind the dialog"
        page.evaluate("() => $('#d').close()")
        page.wait_for_function("() => $('#toast').parentNode === document.body")
        assert page.evaluate(visible), f"{path.name}: toast lost when the dialog closed"
        assert page.evaluate("() => { ui.fanPreviewSource = 'reference'; return fanPreviewValue(); }") == 55
        assert page.evaluate("() => { ui.fanPreviewSource = 'pid'; return fanPreviewValue(); }") == 30
        page.close()
    browser.close()
print("PASS dialog errors and fan preview value (device page and USB page)")
