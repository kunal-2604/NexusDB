"""Localhost NexusDB Studio Control Server serving UI, service lifecycle API, and proxy."""

from __future__ import annotations

import json
import mimetypes
import threading
import urllib.error
import urllib.request
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from typing import Any

from nexus_intelligence.ai.providers import GROQ_FREE_OPEN_SOURCE_MODELS
from nexus_intelligence.studio.runtime import NexusRuntimeManager, find_dashboard_dir


def _json_bytes(obj: Any) -> bytes:
    return json.dumps(obj).encode("utf-8")


class NexusStudioControlServer:
    """Single-origin localhost Studio Control Center (`http://127.0.0.1:8787`)."""

    def __init__(
        self,
        *,
        runtime: NexusRuntimeManager | None = None,
        dashboard_dir: str | Path | None = None,
        host: str = "127.0.0.1",
        port: int = 8787,
    ) -> None:
        self._runtime = runtime or NexusRuntimeManager()
        self._dashboard_dir = Path(dashboard_dir) if dashboard_dir else find_dashboard_dir()
        self._host = host
        self._port = port
        self._httpd: ThreadingHTTPServer | None = None
        self._thread: threading.Thread | None = None

    @property
    def bound_port(self) -> int:
        if self._httpd is not None:
            return int(self._httpd.server_address[1])
        return self._port

    @property
    def url(self) -> str:
        return f"http://{self._host}:{self.bound_port}"

    def start(self) -> None:
        if self._httpd is not None:
            return
        ctrl = self

        class StudioHandler(BaseHTTPRequestHandler):
            protocol_version = "HTTP/1.1"

            def log_message(self, format: str, *args: object) -> None:  # noqa: A002
                return

            def _send(
                self,
                status: int,
                body: bytes,
                content_type: str = "application/json; charset=utf-8",
            ) -> None:
                self.send_response(status)
                self.send_header("Connection", "close")
                self.send_header("Content-Length", str(len(body)))
                self.send_header("Content-Type", content_type)
                self.send_header("Cache-Control", "no-store")
                self.end_headers()
                if body:
                    self.wfile.write(body)

            def _read_json(self) -> dict[str, Any]:
                length = int(self.headers.get("Content-Length", "0") or "0")
                raw = self.rfile.read(length) if length > 0 else b"{}"
                parsed = json.loads(raw.decode("utf-8")) if raw.strip() else {}
                return parsed if isinstance(parsed, dict) else {}

            def _dispatch(self, method: str) -> None:
                path = self.path.split("?", 1)[0]

                if path.startswith("/studio/api/"):
                    self._handle_control(method, path)
                    return

                if path.startswith("/v1/"):
                    self._proxy_to_active_stack(method)
                    return

                if method == "GET":
                    served = ctrl._serve_static(path)
                    if served is not None:
                        st, data, ctype = served
                        self._send(st, data, ctype)
                        return

                self._send(
                    404,
                    _json_bytes({"error": {"code": "NOT_FOUND", "message": "Route not found"}}),
                )

            def _handle_control(self, method: str, path: str) -> None:
                try:
                    if path == "/studio/api/status" and method == "GET":
                        self._send(200, _json_bytes(ctrl._runtime.status()))
                        return

                    if path == "/studio/api/logs" and method == "GET":
                        eng_logs = ctrl._runtime.read_logs("engine", tail=40)
                        gw_logs = ctrl._runtime.read_logs("gateway", tail=40)
                        self._send(200, _json_bytes({"engine": eng_logs, "gateway": gw_logs}))
                        return

                    payload = self._read_json() if method == "POST" else {}

                    if path == "/studio/api/engine/start" and method == "POST":
                        res = ctrl._runtime.start_engine(
                            data_dir=payload.get("data_dir") or None,
                            port=int(payload.get("port", 8080)),
                            auth_mode=str(payload.get("auth_mode", "anonymous")),
                            dev_api_key=str(payload.get("dev_api_key", "")),
                            rate_limit=int(payload.get("rate_limit", 600)),
                        )
                        self._send(200, _json_bytes(res))
                        return

                    if path == "/studio/api/engine/stop" and method == "POST":
                        self._send(200, _json_bytes(ctrl._runtime.stop_engine()))
                        return

                    if path == "/studio/api/gateway/start" and method == "POST":
                        res = ctrl._runtime.start_gateway(
                            port=int(payload.get("port", 8000)),
                            engine_url=payload.get("engine_url") or None,
                            ai_model=str(payload.get("ai_model", GROQ_FREE_OPEN_SOURCE_MODELS[0])),
                            groq_api_key=str(payload.get("groq_api_key", "")),
                        )
                        self._send(200, _json_bytes(res))
                        return

                    if path == "/studio/api/gateway/stop" and method == "POST":
                        self._send(200, _json_bytes(ctrl._runtime.stop_gateway()))
                        return

                    if path == "/studio/api/stack/start" and method == "POST":
                        res = ctrl._runtime.start_stack(
                            data_dir=payload.get("data_dir") or None,
                            engine_port=int(payload.get("engine_port", 8080)),
                            gateway_port=int(payload.get("gateway_port", 8000)),
                            auth_mode=str(payload.get("auth_mode", "anonymous")),
                            dev_api_key=str(payload.get("dev_api_key", "")),
                            ai_model=str(payload.get("ai_model", GROQ_FREE_OPEN_SOURCE_MODELS[0])),
                            groq_api_key=str(payload.get("groq_api_key", "")),
                        )
                        self._send(200, _json_bytes(res))
                        return

                    if path == "/studio/api/stack/stop" and method == "POST":
                        self._send(200, _json_bytes(ctrl._runtime.stop_all()))
                        return

                    if path == "/studio/api/groq-key" and method == "POST":
                        key_val = str(payload.get("groq_api_key", "")).strip()
                        if key_val:
                            ctrl._runtime.save_groq_api_key(key_val)
                        st_now = ctrl._runtime.status()
                        if st_now.get("gateway", {}).get("healthy"):
                            gw_cfg = st_now["gateway"]
                            ctrl._runtime.stop_gateway()
                            ctrl._runtime.start_gateway(
                                port=int(gw_cfg.get("port", 8000)),
                                engine_url=str(gw_cfg.get("engine_url") or ""),
                                ai_model=str(payload.get("ai_model") or gw_cfg.get("ai_model")),
                            )
                        self._send(200, _json_bytes({"groq_key_configured": True}))
                        return

                    if path == "/studio/api/seed" and method == "POST":
                        api_key = ""
                        auth = self.headers.get("Authorization", "")
                        if auth.lower().startswith("bearer "):
                            api_key = auth[7:].strip()
                        res = ctrl._runtime.seed_sample_dataset(
                            database=str(payload.get("database", "starter_app")),
                            collection=str(payload.get("collection", "catalog_items")),
                            api_key=api_key,
                        )
                        self._send(200, _json_bytes(res))
                        return

                    self._send(
                        404,
                        _json_bytes(
                            {
                                "error": {
                                    "code": "ROUTE_NOT_FOUND",
                                    "message": "Unknown control route",
                                }
                            }
                        ),
                    )
                except Exception as exc:
                    self._send(
                        400,
                        _json_bytes({"error": {"code": "CONTROL_ERROR", "message": str(exc)}}),
                    )

            def _proxy_to_active_stack(self, method: str) -> None:
                st = ctrl._runtime.status()
                gw = st.get("gateway") or {}
                eng = st.get("engine") or {}
                if gw.get("healthy"):
                    target_base = str(gw["url"])
                elif eng.get("healthy"):
                    target_base = str(eng["url"])
                else:
                    self._send(
                        503,
                        _json_bytes(
                            {
                                "error": {
                                    "code": "STACK_STOPPED",
                                    "message": (
                                        "Storage engine is stopped. "
                                        "Click 'Start Stack' in Launchpad."
                                    ),
                                }
                            }
                        ),
                    )
                    return

                length = int(self.headers.get("Content-Length", "0") or "0")
                body = self.rfile.read(length) if length > 0 else None
                fwd_headers: dict[str, str] = {"User-Agent": "NexusDB-Studio/1.0"}
                for k in ("authorization", "x-api-key", "content-type"):
                    val = self.headers.get(k)
                    if val:
                        fwd_headers[k] = val
                req = urllib.request.Request(
                    f"{target_base.rstrip('/')}{self.path}",
                    data=body,
                    method=method,
                    headers=fwd_headers,
                )
                try:
                    with urllib.request.urlopen(req, timeout=20.0) as resp:  # noqa: S310
                        self._send(
                            resp.status,
                            resp.read(),
                            resp.headers.get("Content-Type", "application/json; charset=utf-8"),
                        )
                except urllib.error.HTTPError as exc:
                    self._send(
                        exc.code,
                        exc.read(),
                        exc.headers.get("Content-Type", "application/json; charset=utf-8"),
                    )
                except Exception as exc:
                    self._send(
                        503,
                        _json_bytes(
                            {
                                "error": {
                                    "code": "UPSTREAM_UNREACHABLE",
                                    "message": f"Backend service unreachable: {exc}",
                                }
                            }
                        ),
                    )

            def do_GET(self) -> None:  # noqa: N802
                self._dispatch("GET")

            def do_POST(self) -> None:  # noqa: N802
                self._dispatch("POST")

            def do_PUT(self) -> None:  # noqa: N802
                self._dispatch("PUT")

            def do_PATCH(self) -> None:  # noqa: N802
                self._dispatch("PATCH")

            def do_DELETE(self) -> None:  # noqa: N802
                self._dispatch("DELETE")

        self._httpd = ThreadingHTTPServer((self._host, self._port), StudioHandler)
        self._thread = threading.Thread(target=self._httpd.serve_forever, daemon=True)
        self._thread.start()

    def stop(self) -> None:
        if self._httpd is not None:
            self._httpd.shutdown()
            self._httpd.server_close()
            self._httpd = None
        if self._thread is not None:
            self._thread.join(timeout=5)
            self._thread = None

    def _serve_static(self, raw_path: str) -> tuple[int, bytes, str] | None:
        if self._dashboard_dir is None or not self._dashboard_dir.is_dir():
            fallback = (
                "<!doctype html><html><body "
                "style='font-family:sans-serif;background:#0b101b;color:#e6edf7;padding:40px'>"
                "<h1>NexusDB Studio Control Server</h1>"
                "<p>Dashboard static bundle not built yet. "
                "Run <code>cd dashboard &amp;&amp; npm run build</code>.</p>"
                "</body></html>"
            )
            return 200, fallback.encode("utf-8"), "text/html; charset=utf-8"

        root = self._dashboard_dir.resolve()
        rel = raw_path.lstrip("/") or "index.html"
        candidate = (root / rel).resolve()
        try:
            candidate.relative_to(root)
        except ValueError:
            return None
        if not candidate.is_file():
            if "." not in Path(rel).name:
                idx = root / "index.html"
                if idx.is_file():
                    return 200, idx.read_bytes(), "text/html; charset=utf-8"
            return None
        ctype, _ = mimetypes.guess_type(str(candidate))
        if not ctype:
            ctype = "application/octet-stream"
        elif ctype.startswith("text/") or ctype == "application/javascript":
            ctype = f"{ctype}; charset=utf-8"
        return 200, candidate.read_bytes(), ctype
