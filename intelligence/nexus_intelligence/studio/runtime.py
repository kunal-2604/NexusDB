"""Cross-platform process lifecycle & environment manager for NexusDB services."""

from __future__ import annotations

import json
import os
import secrets
import shutil
import signal
import subprocess
import sys
import threading
import time
import urllib.error
import urllib.request
from datetime import UTC, datetime
from pathlib import Path
from typing import Any

from nexus_intelligence.ai.providers import GROQ_FREE_OPEN_SOURCE_MODELS, load_dotenv_into_env


def _utc_now_iso() -> str:
    return datetime.now(UTC).strftime("%Y-%m-%dT%H:%M:%SZ")


def find_nexus_binary(name: str) -> Path | None:
    """Locate a compiled NexusDB executable (`nexus_db`, `nexus_server`, `nexus_bench`)."""
    ext = ".exe" if os.name == "nt" else ""
    filename = f"{name}{ext}"
    candidates: list[Path] = []

    nexus_bin_dir = os.environ.get("NEXUS_BIN_DIR", "").strip()
    if nexus_bin_dir:
        candidates.append(Path(nexus_bin_dir) / filename)

    nexus_install_dir = os.environ.get("NEXUS_INSTALL_DIR", "").strip()
    if nexus_install_dir:
        candidates.append(Path(nexus_install_dir) / "bin" / filename)

    nexus_home = os.environ.get("NEXUS_HOME", "").strip()
    if nexus_home:
        candidates.append(Path(nexus_home) / "bin" / filename)

    # Installed layout: <install_root>/lib/nexus_intelligence/studio/runtime.py -> bin/
    runtime_file = Path(__file__).resolve()
    candidates.append(runtime_file.parents[3] / "bin" / filename)

    # Installed venv layout: <install_root>/venv/Scripts/python.exe -> <install_root>/bin/
    exe_dir = Path(sys.executable).resolve().parent
    candidates.append(exe_dir / filename)
    candidates.append(exe_dir.parent.parent / "bin" / filename)

    # Repo layout: intelligence/nexus_intelligence/studio/runtime.py -> repo root is parents[3]
    repo_root = runtime_file.parents[3]
    candidates.extend(
        [
            repo_root / "build" / "database-engine" / filename,
            repo_root / "build" / "database-engine" / "Debug" / filename,
            repo_root / "build" / "database-engine" / "Release" / filename,
        ]
    )

    for p in candidates:
        if p.is_file():
            return p

    found = shutil.which(filename) or shutil.which(name)
    return Path(found) if found else None


def find_dashboard_dir() -> Path | None:
    """Locate built static React + TypeScript Studio assets (`index.html`)."""
    env_dir = os.environ.get("NEXUS_DASHBOARD_DIR", "").strip()
    nexus_home = os.environ.get("NEXUS_HOME", "").strip()
    exe_root = Path(sys.executable).resolve().parent.parent.parent
    repo_root = Path(__file__).resolve().parents[3]

    candidates: list[Path] = []
    if env_dir:
        candidates.append(Path(env_dir))
    if nexus_home:
        candidates.append(Path(nexus_home) / "studio")
    candidates.extend(
        [
            exe_root / "studio",
            repo_root / "dashboard" / "dist",
        ]
    )
    for c in candidates:
        if (c / "index.html").is_file():
            return c
    return None


def is_pid_alive(pid: int) -> bool:
    """Check whether an OS process PID is currently alive."""
    if pid <= 0:
        return False
    if os.name == "nt":
        import ctypes

        PROCESS_QUERY_LIMITED_INFORMATION = 0x1000
        STILL_ACTIVE = 259
        handle = ctypes.windll.kernel32.OpenProcess(  # type: ignore[attr-defined]
            PROCESS_QUERY_LIMITED_INFORMATION, False, pid
        )
        if not handle:
            return False
        try:
            code = ctypes.c_ulong(0)
            ok = ctypes.windll.kernel32.GetExitCodeProcess(  # type: ignore[attr-defined]
                handle, ctypes.byref(code)
            )
            return bool(ok) and code.value == STILL_ACTIVE
        finally:
            ctypes.windll.kernel32.CloseHandle(handle)  # type: ignore[attr-defined]
    try:
        os.kill(pid, 0)
        return True
    except OSError:
        return False


def terminate_pid(pid: int, *, timeout_seconds: float = 0.5) -> None:
    """Gracefully terminate a process by PID, escalating if still alive after timeout."""
    if not is_pid_alive(pid):
        return
    if os.name == "nt":
        subprocess.run(
            ["taskkill", "/PID", str(pid), "/T"],
            capture_output=True,
            check=False,
        )
        deadline = time.monotonic() + timeout_seconds
        while time.monotonic() < deadline and is_pid_alive(pid):
            time.sleep(0.1)
        if is_pid_alive(pid):
            subprocess.run(
                ["taskkill", "/PID", str(pid), "/T", "/F"],
                capture_output=True,
                check=False,
            )
            force_deadline = time.monotonic() + 2.0
            while time.monotonic() < force_deadline and is_pid_alive(pid):
                time.sleep(0.05)
        return

    try:
        os.kill(pid, signal.SIGTERM)
    except OSError:
        return
    deadline = time.monotonic() + timeout_seconds
    while time.monotonic() < deadline and is_pid_alive(pid):
        time.sleep(0.1)
    if is_pid_alive(pid):
        try:
            os.kill(pid, signal.SIGKILL)
        except OSError:
            pass


def probe_http_health(url: str, *, timeout: float = 0.4) -> dict[str, Any] | None:
    """Probe `/v1/health` and return parsed JSON on HTTP 200, or `None`."""
    try:
        req = urllib.request.Request(f"{url.rstrip('/')}/v1/health", method="GET")
        with urllib.request.urlopen(req, timeout=timeout) as resp:  # noqa: S310
            if resp.status == 200:
                return dict(json.loads(resp.read().decode("utf-8")))
    except Exception:
        return None
    return None


class NexusRuntimeManager:
    """Coordinates start/stop/status/logs/seeding of local NexusDB processes."""

    def __init__(self, home_dir: str | Path | None = None) -> None:
        resolved = home_dir or os.environ.get("NEXUS_HOME") or (Path.home() / ".nexusdb")
        self.home_dir = Path(resolved)
        self.data_dir = self.home_dir / "data"
        self.jobs_dir = self.home_dir / "jobs"
        self.semantic_dir = self.home_dir / "semantic"
        self.logs_dir = self.home_dir / "logs"
        self.runtime_file = self.home_dir / "runtime.json"
        self.env_file = self.home_dir / ".env"
        self._lock = threading.Lock()
        for d in (self.home_dir, self.data_dir, self.jobs_dir, self.semantic_dir, self.logs_dir):
            d.mkdir(parents=True, exist_ok=True)

    def _load_state(self) -> dict[str, Any]:
        if not self.runtime_file.is_file():
            return {}
        try:
            data = json.loads(self.runtime_file.read_text(encoding="utf-8"))
            return data if isinstance(data, dict) else {}
        except Exception:
            return {}

    def _save_state(self, state: dict[str, Any]) -> None:
        tmp = self.runtime_file.with_suffix(".json.tmp")
        tmp.write_text(json.dumps(state, indent=2), encoding="utf-8")
        os.replace(tmp, self.runtime_file)

    @staticmethod
    def _spawn_kwargs() -> dict[str, Any]:
        if os.name == "nt":
            creationflags = getattr(subprocess, "CREATE_NEW_PROCESS_GROUP", 0x200) | getattr(
                subprocess, "CREATE_NO_WINDOW", 0x08000000
            )
            return {"creationflags": creationflags}
        return {"start_new_session": True}

    def save_groq_api_key(self, api_key: str) -> None:
        """Persist `GROQ_API_KEY` into `~/.nexusdb/.env` cleanly without logging secrets."""
        clean = api_key.strip()
        if not clean:
            return
        lines: list[str] = []
        if self.env_file.is_file():
            lines = [
                ln
                for ln in self.env_file.read_text(encoding="utf-8").splitlines()
                if not ln.strip().startswith("GROQ_API_KEY=")
            ]
        lines.append(f"GROQ_API_KEY={clean}")
        self.env_file.write_text("\n".join(lines) + "\n", encoding="utf-8")
        os.environ["GROQ_API_KEY"] = clean

    def is_groq_configured(self) -> bool:
        load_dotenv_into_env()
        return bool(os.environ.get("GROQ_API_KEY", "").strip())

    def _clean_stale_component(self, state: dict[str, Any], key: str) -> dict[str, Any] | None:
        comp = state.get(key)
        if not isinstance(comp, dict):
            return None
        pid = int(comp.get("pid", 0))
        url = str(comp.get("url", ""))
        health = probe_http_health(url) if url else None
        if health is None and not is_pid_alive(pid):
            state.pop(key, None)
            self._save_state(state)
            return None
        return {**comp, "alive": is_pid_alive(pid), "healthy": health is not None, "health": health}

    def status(self) -> dict[str, Any]:
        """Return live status for Engine, Gateway, Studio paths, and Groq key readiness."""
        with self._lock:
            state = self._load_state()
            eng = self._clean_stale_component(state, "engine")
            gw = self._clean_stale_component(state, "gateway")
        engine_bin = find_nexus_binary("nexus_server")
        cli_bin = find_nexus_binary("nexus_db")
        dash_dir = find_dashboard_dir()
        return {
            "home_dir": str(self.home_dir),
            "default_data_dir": str(self.data_dir),
            "binaries": {
                "nexus_server": str(engine_bin) if engine_bin else None,
                "nexus_db": str(cli_bin) if cli_bin else None,
                "dashboard_dir": str(dash_dir) if dash_dir else None,
            },
            "groq_key_configured": self.is_groq_configured(),
            "available_ai_models": list(GROQ_FREE_OPEN_SOURCE_MODELS),
            "engine": eng
            or {
                "running": False,
                "healthy": False,
                "url": "http://127.0.0.1:8080",
                "port": 8080,
                "data_dir": str(self.data_dir),
                "auth_mode": "anonymous",
            },
            "gateway": gw
            or {
                "running": False,
                "healthy": False,
                "url": "http://127.0.0.1:8000",
                "port": 8000,
                "ai_model": GROQ_FREE_OPEN_SOURCE_MODELS[0],
            },
        }

    def start_engine(
        self,
        *,
        data_dir: str | Path | None = None,
        port: int = 8080,
        host: str = "127.0.0.1",
        auth_mode: str = "anonymous",
        dev_api_key: str = "",
        rate_limit: int = 600,
    ) -> dict[str, Any]:
        """Start `nexus_server` detached and wait until `/v1/health` responds HTTP 200."""
        with self._lock:
            state = self._load_state()
            existing = self._clean_stale_component(state, "engine")
            if existing and existing.get("healthy"):
                return {**existing, "already_running": True}

            server_bin = find_nexus_binary("nexus_server")
            if server_bin is None:
                raise FileNotFoundError(
                    "Compiled 'nexus_server' binary not found. Build C++ engine or run installer."
                )

            resolved_data = Path(data_dir) if data_dir else self.data_dir
            resolved_data.mkdir(parents=True, exist_ok=True)

            cmd = [
                str(server_bin),
                "--data-dir",
                str(resolved_data),
                "--host",
                host,
                "--port",
                str(port),
                "--rate-limit",
                str(rate_limit),
                "--cors-origin",
                "*",
            ]
            child_env = os.environ.copy()
            generated_key: str | None = None
            mode = auth_mode.strip().lower()
            if mode == "dev_key":
                key_val = dev_api_key.strip() or f"nx_{secrets.token_urlsafe(18)}"
                child_env["NEXUS_STUDIO_ADMIN_KEY"] = key_val
                cmd.extend(["--dev-admin-key-env", "NEXUS_STUDIO_ADMIN_KEY"])
                if not dev_api_key.strip():
                    generated_key = key_val
            else:
                mode = "anonymous"
                cmd.append("--allow-anonymous")

            log_path = self.logs_dir / "engine.log"
            with log_path.open("a", encoding="utf-8") as log_fh:
                log_fh.write(f"\n[{_utc_now_iso()}] Starting nexus_server on {host}:{port}\n")
                proc = subprocess.Popen(
                    cmd,
                    stdout=log_fh,
                    stderr=subprocess.STDOUT,
                    env=child_env,
                    **self._spawn_kwargs(),
                )

            url = f"http://{host}:{port}"
            health: dict[str, Any] | None = None
            for _ in range(50):
                if proc.poll() is not None:
                    raise RuntimeError(
                        f"nexus_server exited (code {proc.returncode}); check {log_path}"
                    )
                health = probe_http_health(url)
                if health is not None:
                    break
                time.sleep(0.1)

            if health is None:
                terminate_pid(proc.pid)
                raise TimeoutError(f"Timed out waiting for nexus_server health at {url}")

            info = {
                "running": True,
                "healthy": True,
                "pid": proc.pid,
                "host": host,
                "port": port,
                "url": url,
                "data_dir": str(resolved_data),
                "auth_mode": mode,
                "started_at": _utc_now_iso(),
            }
            state["engine"] = info
            self._save_state(state)
            res = dict(info)
            if generated_key:
                res["generated_api_key"] = generated_key
            return res

    def stop_engine(self) -> dict[str, Any]:
        with self._lock:
            state = self._load_state()
            comp = state.pop("engine", None)
            self._save_state(state)
        if isinstance(comp, dict) and comp.get("pid"):
            terminate_pid(int(comp["pid"]))
            return {"stopped": True, "pid": int(comp["pid"])}
        return {"stopped": False, "reason": "not_running"}

    def start_gateway(
        self,
        *,
        port: int = 8000,
        host: str = "127.0.0.1",
        engine_url: str | None = None,
        ai_model: str = GROQ_FREE_OPEN_SOURCE_MODELS[0],
        groq_api_key: str = "",
    ) -> dict[str, Any]:
        """Start unified Python API Gateway & Intelligence Server."""
        if groq_api_key.strip():
            self.save_groq_api_key(groq_api_key)

        with self._lock:
            state = self._load_state()
            existing = self._clean_stale_component(state, "gateway")
            if existing and existing.get("healthy"):
                return {**existing, "already_running": True}

            target_engine = engine_url or str(
                (state.get("engine") or {}).get("url") or "http://127.0.0.1:8080"
            )
            cmd = [
                sys.executable,
                "-m",
                "nexus_intelligence.server",
                "--engine-url",
                target_engine,
                "--jobs-dir",
                str(self.jobs_dir),
                "--semantic-dir",
                str(self.semantic_dir),
                "--host",
                host,
                "--port",
                str(port),
                "--cors-origin",
                "*",
                "--ai-model",
                ai_model,
            ]
            dash = find_dashboard_dir()
            if dash is not None:
                cmd.extend(["--dashboard-dir", str(dash)])

            load_dotenv_into_env()
            child_env = os.environ.copy()
            log_path = self.logs_dir / "gateway.log"
            with log_path.open("a", encoding="utf-8") as log_fh:
                log_fh.write(f"\n[{_utc_now_iso()}] Starting nexus-gateway on {host}:{port}\n")
                proc = subprocess.Popen(
                    cmd,
                    stdout=log_fh,
                    stderr=subprocess.STDOUT,
                    env=child_env,
                    **self._spawn_kwargs(),
                )

            url = f"http://{host}:{port}"
            health: dict[str, Any] | None = None
            for _ in range(50):
                if proc.poll() is not None:
                    raise RuntimeError(
                        f"nexus-gateway exited (code {proc.returncode}); check {log_path}"
                    )
                health = probe_http_health(url)
                if health is not None:
                    break
                time.sleep(0.1)

            if health is None:
                terminate_pid(proc.pid)
                raise TimeoutError(f"Timed out waiting for nexus-gateway health at {url}")

            info = {
                "running": True,
                "healthy": True,
                "pid": proc.pid,
                "host": host,
                "port": port,
                "url": url,
                "engine_url": target_engine,
                "ai_model": ai_model,
                "started_at": _utc_now_iso(),
            }
            state["gateway"] = info
            self._save_state(state)
            return dict(info)

    def stop_gateway(self) -> dict[str, Any]:
        with self._lock:
            state = self._load_state()
            comp = state.pop("gateway", None)
            self._save_state(state)
        if isinstance(comp, dict) and comp.get("pid"):
            terminate_pid(int(comp["pid"]))
            return {"stopped": True, "pid": int(comp["pid"])}
        return {"stopped": False, "reason": "not_running"}

    def start_stack(
        self,
        *,
        data_dir: str | Path | None = None,
        engine_port: int = 8080,
        gateway_port: int = 8000,
        auth_mode: str = "anonymous",
        dev_api_key: str = "",
        ai_model: str = GROQ_FREE_OPEN_SOURCE_MODELS[0],
        groq_api_key: str = "",
    ) -> dict[str, Any]:
        """One-click startup of both Core Storage Engine and Unified Intelligence Gateway."""
        eng = self.start_engine(
            data_dir=data_dir,
            port=engine_port,
            auth_mode=auth_mode,
            dev_api_key=dev_api_key,
        )
        effective_key = eng.get("generated_api_key") or dev_api_key
        gw = self.start_gateway(
            port=gateway_port,
            engine_url=str(eng["url"]),
            ai_model=ai_model,
            groq_api_key=groq_api_key,
        )
        out: dict[str, Any] = {"engine": eng, "gateway": gw}
        if effective_key and auth_mode == "dev_key":
            out["api_key"] = effective_key
        return out

    def stop_all(self) -> dict[str, Any]:
        """Gracefully stop both Gateway and Storage Engine."""
        gw = self.stop_gateway()
        eng = self.stop_engine()
        return {"gateway": gw, "engine": eng}

    def read_logs(self, component: str = "engine", *, tail: int = 60) -> list[str]:
        fname = "engine.log" if component == "engine" else "gateway.log"
        path = self.logs_dir / fname
        if not path.is_file():
            return []
        lines = path.read_text(encoding="utf-8", errors="replace").splitlines()
        return lines[-tail:]

    def seed_sample_dataset(
        self,
        *,
        database: str = "starter_app",
        collection: str = "catalog_items",
        api_key: str = "",
    ) -> dict[str, Any]:
        """Populate a clean sample database with indexes & realistic docs for quick testing."""
        from nexus_intelligence.sdk import NexusClient

        st = self.status()
        gw = st.get("gateway") or {}
        eng = st.get("engine") or {}
        target_url = str(gw["url"]) if gw.get("running") else str(eng["url"])
        if not (gw.get("running") or eng.get("running")):
            raise RuntimeError("Start the Storage Engine before loading sample data")

        with NexusClient(target_url, api_key=api_key.strip() or None) as client:
            if database not in client.list_databases():
                db = client.create_database(database)
            else:
                db = client.database(database)
            if collection not in db.list_collections():
                col = db.create_collection(collection)
                col.create_index("idx_category", "category", index_type="hash")
                col.create_index("idx_price", "price_usd", index_type="btree")
            else:
                col = db.collection(collection)

            samples = [
                {
                    "_id": "item_01",
                    "name": "Nexus Edge Router",
                    "category": "networking",
                    "price_usd": 149,
                    "stock": 42,
                    "description": "Low-latency local mesh router with wired telemetry failover",
                },
                {
                    "_id": "item_02",
                    "name": "FlashVault NVMe Dock",
                    "category": "storage",
                    "price_usd": 89,
                    "stock": 120,
                    "description": (
                        "High endurance SSD storage enclosure for single-node durability"
                    ),
                },
                {
                    "_id": "item_03",
                    "name": "Chronos WAL Recorder",
                    "category": "storage",
                    "price_usd": 229,
                    "stock": 18,
                    "description": (
                        "Write-ahead transactional logging appliance with CRC verification"
                    ),
                },
                {
                    "_id": "item_04",
                    "name": "Pulse Metric Probe",
                    "category": "observability",
                    "price_usd": 64,
                    "stock": 75,
                    "description": "Real-time latency and cache hit ratio telemetry sensor",
                },
                {
                    "_id": "item_05",
                    "name": "VectorBeam Accelerator",
                    "category": "ai",
                    "price_usd": 399,
                    "stock": 9,
                    "description": "Semantic embedding search and hybrid filtering coprocessor",
                },
            ]
            batch_res = col.insert_batch(samples, idempotency="skip")
            if gw.get("running"):
                col.semantic_index(text_fields=["name", "category", "description"])
            return {
                "database": database,
                "collection": collection,
                "batch": batch_res,
            }
