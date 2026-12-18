#!/usr/bin/env bash
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
INSTALL_DIR="${NEXUS_INSTALL_DIR:-$HOME/.local/share/nexusdb}"
BIN_DIR="${NEXUS_BIN_DIR:-$HOME/.local/bin}"
MODE="full"

while [[ $# -gt 0 ]]; do
  case "$1" in
    --mode)
      MODE="${2:-full}"
      shift 2
      ;;
    --install-dir)
      INSTALL_DIR="${2:-$INSTALL_DIR}"
      shift 2
      ;;
    *)
      shift
      ;;
  esac
done

echo "=== NexusDB Installer (mode=$MODE) ==="

if [[ ! -x "$REPO_ROOT/build/database-engine/nexus_server" ]]; then
  "$REPO_ROOT/scripts/build.sh"
fi
if [[ ! -f "$REPO_ROOT/dashboard/dist/index.html" ]]; then
  (cd "$REPO_ROOT/dashboard" && npm install && npm run build)
fi

PYTHON_BIN="${PYTHON_BIN:-$(command -v python3)}"
mkdir -p "$INSTALL_DIR/bin" "$INSTALL_DIR/lib" "$INSTALL_DIR/studio"

cp -f "$REPO_ROOT/build/database-engine/nexus_db" "$INSTALL_DIR/bin/nexus_db"
cp -f "$REPO_ROOT/build/database-engine/nexus_server" "$INSTALL_DIR/bin/nexus_server"
if [[ -x "$REPO_ROOT/build/database-engine/nexus_bench" ]]; then
  cp -f "$REPO_ROOT/build/database-engine/nexus_bench" "$INSTALL_DIR/bin/nexus_bench"
fi

rm -rf "$INSTALL_DIR/lib/nexus_intelligence"
cp -r "$REPO_ROOT/intelligence/nexus_intelligence" "$INSTALL_DIR/lib/nexus_intelligence"
rm -rf "$INSTALL_DIR/studio/"*
cp -r "$REPO_ROOT/dashboard/dist/"* "$INSTALL_DIR/studio/"

cat > "$INSTALL_DIR/bin/nexus" <<EOF
#!/usr/bin/env bash
export NEXUS_INSTALL_DIR="$INSTALL_DIR"
export NEXUS_BIN_DIR="$INSTALL_DIR/bin"
export NEXUS_DASHBOARD_DIR="$INSTALL_DIR/studio"
export PYTHONPATH="$INSTALL_DIR/lib:\${PYTHONPATH:-}"
exec "$PYTHON_BIN" -m nexus_intelligence.cli "\$@"
EOF
chmod +x "$INSTALL_DIR/bin/nexus"

if [[ "$MODE" == "full" ]]; then
  mkdir -p "$BIN_DIR"
  ln -sf "$INSTALL_DIR/bin/nexus" "$BIN_DIR/nexus"
  ln -sf "$INSTALL_DIR/bin/nexus_db" "$BIN_DIR/nexus_db"
  ln -sf "$INSTALL_DIR/bin/nexus_server" "$BIN_DIR/nexus_server"
  echo "Installed Studio + CLI ('nexus' linked in $BIN_DIR)"
else
  echo "Installed Studio Only ($INSTALL_DIR/bin/nexus studio)"
fi
