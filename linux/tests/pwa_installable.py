#!/usr/bin/env python3
"""Ask Chrome itself whether the viewer is an installable PWA.

Opens the viewer in headless Chrome and calls the DevTools methods
Page.getAppManifest + Page.getInstallabilityErrors (the same checks behind
Chrome's "Install app"). http://127.0.0.1 counts as a secure context, so the
loopback URL exercises the HTTPS criteria.
Usage: pwa_installable.py <viewer-url> <chrome-path>
"""
import sys
import tempfile
import threading
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / "tests" / "e2e"))
from release_smoke import launch_chrome  # noqa: E402
from smoke.cdp import CDPClient  # noqa: E402


def main() -> int:
    url, chrome = sys.argv[1], sys.argv[2]
    # Chrome helper processes may still write the profile while it is removed.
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
            time.sleep(1.0)
            man = cdp.call("Page.getAppManifest", session_id=sid)
            errs = man.get("errors") or []
            inst = cdp.call("Page.getInstallabilityErrors", session_id=sid).get("installabilityErrors") or []
            print("manifest:", man.get("url"), "parse errors:", [e.get("message") for e in errs])
            print("installability errors:", [e.get("errorId") for e in inst] or "none")
            cdp.close()
            return 0 if man.get("url") and not errs and not inst else 1
        finally:
            proc.terminate()
            proc.wait(timeout=10)


if __name__ == "__main__":
    sys.exit(main())
