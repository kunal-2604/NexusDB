# NEXUS DB

NEXUS DB is a single-node, document-oriented NoSQL database built from scratch in **C++20**, featuring a slotted-page disk storage engine, buffer pool, primary & secondary indexes (hash and B+ tree), a JSON query language with rule-based planning and `EXPLAIN`, and a companion Python intelligence package.

## Repository Layout

```text
NexusDB/
├── CMakeLists.txt             # Root C++20 build configuration
├── cmake/                     # CMake toolchain helpers
├── database-engine/           # C++20 storage, index, query engine, and CLI
│   ├── CMakeLists.txt
│   ├── include/nexus/         # Public engine headers
│   └── src/                   # Engine implementation & nexus_db CLI/REPL
├── intelligence/              # Python 3.11+ intelligence package
│   ├── pyproject.toml
│   ├── requirements-dev.txt
│   └── nexus_intelligence/
└── scripts/                   # Build helper scripts (Windows & Linux)
```

## Prerequisites

- **C++20 compiler** (MSVC 19.29+ / VS 2019 16.11+, GCC 11+, or Clang 14+)
- **CMake >= 3.20** and Ninja (or Make / MSBuild)
- **Python >= 3.11** (for `nexus_intelligence`)

## Building

### Windows (PowerShell)
```powershell
powershell -ExecutionPolicy Bypass -File scripts\build.ps1
```

### Linux / macOS
```bash
./scripts/build.sh
```

Or manually with CMake:
```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j
```

## Running `nexus_db`

### Interactive Shell (REPL)
```powershell
.\build\database-engine\nexus_db.exe --db .\data\mydb repl myapp
```

Example commands inside the `nexus> ` prompt:
```text
create-collection users
create-index users idx_city address.city hash
create-index users idx_age age btree
insert users {"_id":"u1","name":"Asha","age":28,"address":{"city":"Pune"}}
insert users {"_id":"u2","name":"Rohan","age":35,"address":{"city":"Mumbai"}}
query {"collection":"users","filter":{"address.city":"Pune","age":{"$gte":20}},"projection":{"name":1,"age":1},"sort":{"age":-1}}
explain {"collection":"users","filter":{"age":{"$gte":20,"$lte":40}}}
check-consistency users
exit
```

### One-Shot CLI
```powershell
.\build\database-engine\nexus_db.exe --help
```
