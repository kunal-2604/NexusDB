param(
    [string]$OutExe = ""
)

$ErrorActionPreference = "Stop"
$ProgressPreference = "SilentlyContinue"
Add-Type -AssemblyName System.IO.Compression.FileSystem
$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path
if ($OutExe -eq "") {
    $OutExe = Join-Path $RepoRoot "build\NexusDB-Setup.exe"
}

Write-Host "=== Building Standalone NexusDB-Setup.exe ===" -ForegroundColor Cyan

# 1. Build C++ binaries (including nexus_setup_stub.exe) and Dashboard UI bundle
& powershell -ExecutionPolicy Bypass -File (Join-Path $RepoRoot "scripts\build.ps1")
if ($LASTEXITCODE -ne 0) { throw "Engine build failed." }

$DashDist = Join-Path $RepoRoot "dashboard\dist"
if (-not (Test-Path (Join-Path $DashDist "index.html"))) {
    Push-Location (Join-Path $RepoRoot "dashboard")
    try {
        if (-not (Test-Path "node_modules")) { & npm install; if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE } }
        & npm run build
        if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
    } finally { Pop-Location }
}

function Find-Built([string]$Name) {
    foreach ($p in @(
        (Join-Path $RepoRoot "build\database-engine\$Name.exe"),
        (Join-Path $RepoRoot "build\database-engine\Release\$Name.exe"),
        (Join-Path $RepoRoot "build\database-engine\Debug\$Name.exe")
    )) {
        if (Test-Path $p) { return $p }
    }
    throw "Required built binary '$Name.exe' not found."
}

$StubExe = Find-Built "nexus_setup_stub"
$BinDb = Find-Built "nexus_db"
$BinSrv = Find-Built "nexus_server"
$BinBench = Find-Built "nexus_bench"

$WorkDir = Join-Path $RepoRoot "build\installer_stage"
if (Test-Path $WorkDir) { Remove-Item -Recurse -Force $WorkDir }
New-Item -ItemType Directory -Force -Path "$WorkDir\payload\bin", "$WorkDir\payload\lib", "$WorkDir\payload\studio", (Split-Path -Parent $OutExe) | Out-Null

Copy-Item -Force $BinDb "$WorkDir\payload\bin\"
Copy-Item -Force $BinSrv "$WorkDir\payload\bin\"
Copy-Item -Force $BinBench "$WorkDir\payload\bin\"
Copy-Item -Recurse -Force (Join-Path $RepoRoot "intelligence\nexus_intelligence") "$WorkDir\payload\lib\nexus_intelligence"
Get-ChildItem -Path "$WorkDir\payload\lib" -Recurse -Directory -Filter "__pycache__" | Remove-Item -Recurse -Force
Copy-Item -Recurse -Force (Join-Path $DashDist "*") "$WorkDir\payload\studio\"

$PayloadZip = Join-Path $WorkDir "nexusdb_payload.zip"
[System.IO.Compression.ZipFile]::CreateFromDirectory("$WorkDir\payload", $PayloadZip, [System.IO.Compression.CompressionLevel]::Optimal, $false)

$SetupPs1Path = Join-Path $RepoRoot "scripts\setup_gui.ps1"

# 2. Assemble self-extracting NexusDB-Setup.exe = [stub.exe][payload.zip][setup_gui.ps1][zip_len(u64)][ps1_len(u64)]["NXSETUP1"]
$stubBytes = [System.IO.File]::ReadAllBytes($StubExe)
$zipBytes = [System.IO.File]::ReadAllBytes($PayloadZip)
$ps1Bytes = [System.IO.File]::ReadAllBytes($SetupPs1Path)
$zipLenBytes = [System.BitConverter]::GetBytes([uint64]$zipBytes.LongLength)
$ps1LenBytes = [System.BitConverter]::GetBytes([uint64]$ps1Bytes.LongLength)
$magicBytes = [System.Text.Encoding]::ASCII.GetBytes("NXSETUP1")

$fs = [System.IO.File]::Open($OutExe, [System.IO.FileMode]::Create, [System.IO.FileAccess]::Write)
try {
    $fs.Write($stubBytes, 0, $stubBytes.Length)
    $fs.Write($zipBytes, 0, $zipBytes.Length)
    $fs.Write($ps1Bytes, 0, $ps1Bytes.Length)
    $fs.Write($zipLenBytes, 0, 8)
    $fs.Write($ps1LenBytes, 0, 8)
    $fs.Write($magicBytes, 0, 8)
} finally {
    $fs.Close()
}

Remove-Item -Recurse -Force $WorkDir
$sizeMb = [math]::Round((Get-Item $OutExe).Length / 1MB, 2)
Write-Host "Built standalone installer: $OutExe ($sizeMb MB)" -ForegroundColor Green
