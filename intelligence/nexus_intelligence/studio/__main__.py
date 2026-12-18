"""Launch NexusDB Studio Control Server and optionally open native app window/browser."""

from __future__ import annotations

import argparse
import os
import shutil
import signal
import subprocess
import sys
import time
import webbrowser
from pathlib import Path

from nexus_intelligence.studio.control_server import NexusStudioControlServer


def open_studio_window(url: str) -> None:
    """Open Studio in Chrome/Edge standalone app window if installed, else default browser."""
    if os.name == "nt":
        browser_candidates = [
            Path(os.environ.get("ProgramFiles(x86)", ""))
            / "Microsoft"
            / "Edge"
            / "Application"
            / "msedge.exe",
            Path(os.environ.get("ProgramFiles", ""))
            / "Microsoft"
            / "Edge"
            / "Application"
            / "msedge.exe",
            Path(os.environ.get("ProgramFiles", ""))
            / "Google"
            / "Chrome"
            / "Application"
            / "chrome.exe",
        ]
        for b in browser_candidates:
            if b.is_file():
                subprocess.Popen([str(b), f"--app={url}"])
                return
    else:
        for exe in ("google-chrome", "chromium", "microsoft-edge"):
            found = shutil.which(exe)
            if found:
                subprocess.Popen([found, f"--app={url}"])
                return
    webbrowser.open(url)


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        prog="nexus studio", description="NexusDB Studio Control Center"
    )
    parser.add_argument("--host", default="127.0.0.1")
    parser.add_argument("--port", type=int, default=8787)
    parser.add_argument("--no-browser", action="store_true")
    args = parser.parse_args(argv)

    srv = NexusStudioControlServer(host=args.host, port=args.port)
    srv.start()
    print(f"NexusDB Studio Control Center running at {srv.url}", flush=True)
    if not args.no_browser:
        open_studio_window(srv.url)

    stop = False

    def handle_sig(*_a: object) -> None:
        nonlocal stop
        stop = True

    signal.signal(signal.SIGINT, handle_sig)
    signal.signal(signal.SIGTERM, handle_sig)
    try:
        while not stop:
            time.sleep(0.15)
    finally:
        srv.stop()
    return 0


if __name__ == "__main__":
    sys.exit(main())
