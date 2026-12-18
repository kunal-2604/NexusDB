"""Unified NexusDB Developer CLI (`nexus studio`, `nexus start`, `nexus db`, `nexus connect`)."""

from __future__ import annotations

import argparse
import subprocess
import sys
from pathlib import Path

from nexus_intelligence.ai.providers import GROQ_FREE_OPEN_SOURCE_MODELS
from nexus_intelligence.studio.__main__ import main as studio_main
from nexus_intelligence.studio.runtime import (
    NexusRuntimeManager,
    find_dashboard_dir,
    find_nexus_binary,
)


def _print_help() -> None:
    print(
        "NexusDB Developer CLI v0.1.0\n\n"
        "Commands:\n"
        "  nexus studio [--port 8787] [--no-browser]   Open NexusDB Studio GUI & Control Center\n"
        "  nexus start  [--port 8080] [--gateway-port 8000] [--auth] [--data-dir <dir>]\n"
        "                                              Start Storage Engine + API/AI Gateway\n"
        "  nexus stop                                  Stop running Engine and Gateway services\n"
        "  nexus status                                Show PIDs, ports, and Groq readiness\n"
        "  nexus connect [--db <name>]                 Print SDK & REST code snippets\n"
        "  nexus db [nexus_db args...]                 Run Core Engine CLI or interactive REPL\n"
        "  nexus doctor                                Verify installation, binaries, and .env\n"
    )


def _cmd_start(argv: list[str]) -> int:
    p = argparse.ArgumentParser(prog="nexus start")
    p.add_argument("--data-dir", default="")
    p.add_argument("--port", type=int, default=8080, help="C++ storage server port")
    p.add_argument("--gateway-port", type=int, default=8000, help="Unified API & AI gateway port")
    p.add_argument("--auth", action="store_true", help="Enable generated dev API key auth")
    p.add_argument("--api-key", default="", help="Explicit admin API key (implies --auth)")
    p.add_argument("--model", default=GROQ_FREE_OPEN_SOURCE_MODELS[0], help="Groq AI model")
    args = p.parse_args(argv)

    mgr = NexusRuntimeManager()
    auth_mode = "dev_key" if (args.auth or args.api_key) else "anonymous"
    res = mgr.start_stack(
        data_dir=args.data_dir or None,
        engine_port=args.port,
        gateway_port=args.gateway_port,
        auth_mode=auth_mode,
        dev_api_key=args.api_key,
        ai_model=args.model,
    )
    eng = res["engine"]
    gw = res["gateway"]
    print(f"Engine running   : {eng['url']} (pid={eng['pid']}, data={eng['data_dir']})")
    print(f"Gateway + AI     : {gw['url']} (pid={gw['pid']}, model={gw['ai_model']})")
    if "api_key" in res:
        print(f"Generated API Key: {res['api_key']}")
    print("Dashboard UI     :", gw["url"] if find_dashboard_dir() else "(not built)")
    print("\nQuick test: nexus connect")
    return 0


def _cmd_stop() -> int:
    res = NexusRuntimeManager().stop_all()
    print(f"Stopped gateway={res['gateway'].get('stopped')} engine={res['engine'].get('stopped')}")
    return 0


def _cmd_status() -> int:
    st = NexusRuntimeManager().status()
    eng = st["engine"]
    gw = st["gateway"]
    print(f"Home Dir    : {st['home_dir']}")
    print(
        f"Engine      : {'RUNNING' if eng.get('healthy') else 'STOPPED'} "
        f"url={eng.get('url')} pid={eng.get('pid', '-')} auth={eng.get('auth_mode', '-')}"
    )
    print(
        f"Gateway+AI  : {'RUNNING' if gw.get('healthy') else 'STOPPED'} "
        f"url={gw.get('url')} pid={gw.get('pid', '-')} model={gw.get('ai_model', '-')}"
    )
    print(f"Groq Key    : {'CONFIGURED' if st['groq_key_configured'] else 'NOT SET'}")
    print(f"Studio Dist : {st['binaries']['dashboard_dir'] or 'NOT BUILT'}")
    return 0


def _cmd_connect(argv: list[str]) -> int:
    p = argparse.ArgumentParser(prog="nexus connect")
    p.add_argument("--db", default="myapp")
    p.add_argument("--collection", default="items")
    args = p.parse_args(argv)

    st = NexusRuntimeManager().status()
    gw = st["gateway"]
    eng = st["engine"]
    base_url = gw["url"] if gw.get("healthy") else eng["url"]
    auth_mode = eng.get("auth_mode", "anonymous")
    key_hint = 'os.environ["NEXUS_API_KEY"]' if auth_mode == "dev_key" else "None"

    print(
        f"# NexusDB Endpoint: {base_url} (auth={auth_mode})\n\n"
        "## Python SDK\n"
        "from nexus_intelligence.sdk import NexusClient\n"
        f'with NexusClient("{base_url}", api_key={key_hint}) as client:\n'
        f'    db = client.database("{args.db}")\n'
        f'    if "{args.db}" not in client.list_databases():\n'
        f'        db = client.create_database("{args.db}")\n'
        f'    col = db.collection("{args.collection}")\n'
        f'    if "{args.collection}" not in db.list_collections():\n'
        f'        col = db.create_collection("{args.collection}")\n'
        '    col.insert({"name": "hello nexus", "status": "active"})\n'
        '    print(col.find({"status": "active"}))\n\n'
        "## REST (curl)\n"
        f"curl {base_url}/v1/health\n"
    )
    return 0


def _cmd_db(argv: list[str]) -> int:
    exe = find_nexus_binary("nexus_db")
    if exe is None:
        print("Error: nexus_db binary not found. Run installer or build script.", file=sys.stderr)
        return 1

    if not argv:
        # Friendly default: open interactive REPL inside ~/.nexusdb/cli_default_db
        default_dir = Path(NexusRuntimeManager().home_dir) / "cli_default_db"
        cmd = [str(exe), "--db", str(default_dir), "repl", "default"]
    elif "--db" in argv or "--version" in argv or "--help" in argv or "-h" in argv:
        cmd = [str(exe), *argv]
    else:
        default_dir = Path(NexusRuntimeManager().home_dir) / "cli_default_db"
        cmd = [str(exe), "--db", str(default_dir), *argv]

    return subprocess.run(cmd, check=False).returncode


def _cmd_doctor() -> int:
    st = NexusRuntimeManager().status()
    bins = st["binaries"]
    issues = 0
    for key in ("nexus_server", "nexus_db"):
        val = bins.get(key)
        mark = "OK" if val else "MISSING"
        if not val:
            issues += 1
        print(f"[{mark}] {key}: {val or 'not found'}")
    dash = bins.get("dashboard_dir")
    print(f"[{'OK' if dash else 'WARN'}] dashboard_dir: {dash or 'not built'}")
    groq_msg = (
        "set" if st["groq_key_configured"] else "not configured (needed only for LLM AI queries)"
    )
    print(f"[{'OK' if st['groq_key_configured'] else 'INFO'}] groq_api_key: {groq_msg}")
    print(f"[OK] nexus_home: {st['home_dir']}")
    return 1 if issues else 0


def main(argv: list[str] | None = None) -> int:
    raw = list(sys.argv[1:] if argv is None else argv)
    if not raw or raw[0] in ("-h", "--help", "help"):
        _print_help()
        return 0

    sub = raw[0]
    rest = raw[1:]
    if sub in ("-v", "--version"):
        print("nexus CLI v0.1.0")
        return 0
    if sub == "studio":
        return studio_main(rest)
    if sub == "start":
        return _cmd_start(rest)
    if sub == "stop":
        return _cmd_stop()
    if sub == "status":
        return _cmd_status()
    if sub == "connect":
        return _cmd_connect(rest)
    if sub == "db":
        return _cmd_db(rest)
    if sub == "doctor":
        return _cmd_doctor()

    print(f"Unknown command '{sub}'. Run 'nexus --help'.", file=sys.stderr)
    return 1


if __name__ == "__main__":
    raise SystemExit(main())
