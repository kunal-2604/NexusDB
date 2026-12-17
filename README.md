# NEXUS DB

NEXUS DB is a single-node, document-oriented NoSQL database built from scratch with a **C++20 core storage/query engine** and a **Python intelligence service** (with a TypeScript/React dashboard and client SDKs in later milestones).

- **Architecture Baseline:** [ARCHITECTURE.md](NEXUS_DB_Implementation_Plan/ARCHITECTURE.md)
- **Implementation Roadmap:** [ROADMAP.md](NEXUS_DB_Implementation_Plan/ROADMAP.md)
- **Version & Feature Policy:** [VERSION_AND_FEATURE_POLICY.md](docs/VERSION_AND_FEATURE_POLICY.md)
- **Developer Setup Guide:** [DEVELOPMENT.md](docs/DEVELOPMENT.md)

## Repository Layout

```text
NexusDB/
├── CMakeLists.txt                   # Root C++20 build & CTest configuration
├── .clang-format                    # C++ formatting rules
├── .editorconfig                    # Cross-editor formatting defaults
├── .gitignore                       # Build outputs, venvs, secrets, DB files
├── .github/workflows/ci.yml         # CI workflow (C++20 + Python)
├── database-engine/                 # C++20 database engine
│   ├── CMakeLists.txt
│   ├── include/nexus/
│   ├── src/
│   └── tests/
├── intelligence/                    # Python 3.11+ intelligence package
│   ├── pyproject.toml
│   ├── requirements-dev.txt
│   ├── nexus_intelligence/
│   └── tests/
├── tests/                           # Cross-component integration tests (later phases)
├── scripts/                         # Reproducible build & test helpers
└── docs/                            # Policies, developer docs, milestone reports
```

## Quick Start (Phase 00 Baseline)

### Prerequisites
- **C++20 compiler** (MSVC 19.29+ / VS 2019 16.11+, GCC 11+, or Clang 14+)
- **CMake >= 3.20** and Ninja (or Make / MSBuild)
- **Python >= 3.11**

### Build & Test on Windows (PowerShell)

If `cl.exe` and `cmake.exe` are not already on `PATH`, initialize the Visual Studio Build Tools environment first (for example `vcvars64.bat`), or use [scripts/build_and_test.ps1](scripts/build_and_test.ps1).

```powershell
# Clean C++20 build & test (using Ninja + MSVC)
Remove-Item -Recurse -Force build -ErrorAction SilentlyContinue
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build build
ctest --test-dir build --output-on-failure

# Run sample engine binary
.\build\database-engine\nexus_db.exe

# Python environment & pytest
python -m venv intelligence\.venv
.\intelligence\.venv\Scripts\python.exe -m pip install --upgrade pip
.\intelligence\.venv\Scripts\python.exe -m pip install -r intelligence\requirements-dev.txt
.\intelligence\.venv\Scripts\python.exe -m pip install --no-build-isolation --no-deps -e intelligence
.\intelligence\.venv\Scripts\python.exe -m pytest intelligence\tests
.\intelligence\.venv\Scripts\python.exe -m ruff check intelligence
```

### Build & Test on Linux / macOS

```bash
rm -rf build
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j
ctest --test-dir build --output-on-failure

./build/database-engine/nexus_db

python3 -m venv intelligence/.venv
intelligence/.venv/bin/python -m pip install --upgrade pip
intelligence/.venv/bin/python -m pip install -r intelligence/requirements-dev.txt
intelligence/.venv/bin/python -m pip install --no-build-isolation --no-deps -e intelligence
intelligence/.venv/bin/python -m pytest intelligence/tests
intelligence/.venv/bin/python -m ruff check intelligence
```

Or run the helper scripts:
- Windows: `powershell -ExecutionPolicy Bypass -File scripts/build_and_test.ps1`
- Linux/macOS: `./scripts/build_and_test.sh`

## Milestone Discipline

NEXUS DB is implemented sequentially from Phase 00 to Phase 12. Each phase is test-gated and verified with a completion report in `docs/milestones/`.

- **Current Milestone:** Phase 04 — Durable Document CRUD (disk-backed collections, `catalog.nxcat` persistence, `Serializer`, `_id -> RID` map rebuild on reopen, and consistency checks; WAL crash recovery arrives in Phase 07).
- **Logical Core API & Error Semantics:** [logical-database-core.md](docs/api/logical-database-core.md)
- **Storage Format v1 Specification:** [v1.md](docs/storage-format/v1.md)
- **Persistent Storage Engine Docs:** [persistent-storage-engine.md](docs/api/persistent-storage-engine.md)
- **Durable Document CRUD Docs:** [durable-document-crud.md](docs/api/durable-document-crud.md)
