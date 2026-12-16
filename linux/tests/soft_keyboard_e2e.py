#!/usr/bin/env python3
"""Phone soft keyboard -> viewer -> WebRTC -> X11 host, end to end.

Headless Chrome opens the viewer, focuses its soft-keyboard field and types
like Gboard does (per-word IME composition with autocorrect, then commits)
via DevTools Input.imeSetComposition / Input.insertText. An X window on the
host display records what was actually typed (x11_key_recorder). Checks the
exact text and the delay until the first character reaches the host.
Usage: soft_keyboard_e2e.py <viewer-url> <chrome> <recorder-out-file>
"""
import json
import sys
import tempfile
import threading
import time
import urllib.request
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tests" / "e2e"))
from release_smoke import launch_chrome  # noqa: E402
from smoke.cdp import CDPClient  # noqa: E402

WANT = "olá ação 123"


def main() -> int:
    url, chrome, out = sys.argv[1], sys.argv[2], Path(sys.argv[3])
    status_url = url.rstrip("/") + "/api/status"
    with tempfile.TemporaryDirectory(ignore_cleanup_errors=True) as prof:
        proc, ws = launch_chrome(chrome, Path(prof), headed=False)
        try:
            cdp = CDPClient(ws)
            page = next(t for t in cdp.call("Target.getTargets")["targetInfos"] if t["type"] == "page")
            sid = cdp.call("Target.attachToTarget", {"targetId": page["targetId"], "flatten": True})["sessionId"]
            loaded = threading.Event()
            cdp.on_event(lambda m, _p: loaded.set() if m == "Page.loadEventFired" else None)
            cdp.call("Page.enable", session_id=sid)
            cdp.call("Page.navigate", {"url": url}, session_id=sid)
            loaded.wait(20)
            # Wait for the WebRTC session and its input channel.
            deadline = time.time() + 30
            while time.time() < deadline:
                s = json.load(urllib.request.urlopen(status_url, timeout=2))
                if any(x.get("connectionState") == "connected" for x in s.get("sessions") or []):
                    break
                time.sleep(0.3)
            else:
                print("no connected session")
                return 1
            time.sleep(1.5)
            cdp.call("Runtime.evaluate", {"expression":
                     "const k=document.getElementById('softKeyboard'); k.value='\\u200b'; k.focus(); k.setSelectionRange(1,1); true"},
                     session_id=sid)

            def compose(text: str) -> None:
                cdp.call("Input.imeSetComposition",
                         {"text": text, "selectionStart": len(text), "selectionEnd": len(text)}, session_id=sid)
                time.sleep(0.12)

            def commit(text: str) -> None:
                cdp.call("Input.insertText", {"text": text}, session_id=sid)
                time.sleep(0.25)

            t_first = int(time.time() * 1000)
            for v in ("o", "ol", "ola", "olá"):      # autocorrect adds the accent
                compose(v)
            commit("olá")
            commit(" ")
            for v in ("a", "ac", "aca", "acao", "ação"):  # suggestion picked
                compose(v)
            commit("ação")
            commit(" ")
            commit("123")                          # digits: no composition
            cdp.close()
        finally:
            proc.terminate()
            proc.wait(timeout=10)

    for _ in range(100):
        if out.exists() and Path(str(out) + ".t").exists():
            break
        time.sleep(0.1)
    got = out.read_text(encoding="utf-8") if out.exists() else ""
    first_key = int(Path(str(out) + ".t").read_text().strip() or 0)
    delay = first_key - t_first if first_key else -1
    print(f"typed on host: {got!r} (want {WANT!r}); first key after {delay} ms")
    ok = got == WANT and 0 <= delay < 800
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
