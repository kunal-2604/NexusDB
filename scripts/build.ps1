param(
    [switch]$Clean = $false,
    [string]$BuildType = "Debug"
)

$ErrorActionPreference = "Stop"
$RepoRoot = Split-Path -Parent $PSScriptRoot
Set-Location $RepoRoot

if (-not (Get-Command cmake -ErrorAction SilentlyContinue)) {
    $VsCandidates = @(
        "C:\Program Files (x86)\Microsoft Visual Studio\2019\BuildTools\VC\Auxiliary\Build\vcvars64.bat",
        "C:\Program Files\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat",
        "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat"
    )
    $Vcvars = $VsCandidates | Where-Object { Test-Path $_ } | Select-Object -First 1
    if ($Vcvars) {
        Write-Host "Loading MSVC environment from $Vcvars"
        $envLines = cmd /c "`"$Vcvars`" >nul && set"
        foreach ($line in $envLines) {
            if ($line -match "^([^=]+)=(.*)$") {
                [System.Environment]::SetEnvironmentVariable($matches[1], $matches[2], "Process")
            }
        }
    }
}

if ($Clean -and (Test-Path "build")) {
    Remove-Item -Recurse -Force "build"
}

$CmakeArgs = @("-S", ".", "-B", "build", "-DCMAKE_BUILD_TYPE=$BuildType")
if (Get-Command ninja -ErrorAction SilentlyContinue) {
    $CmakeArgs += @("-G", "Ninja")
}

cmake @CmakeArgs
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

cmake --build build
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

$ExePath = Join-Path $RepoRoot "build\database-engine\nexus_db.exe"
if (-not (Test-Path $ExePath)) {
    $ExePath = Join-Path $RepoRoot "build\database-engine\$BuildType\nexus_db.exe"
}
& $ExePath --version
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

$VenvPython = Join-Path $RepoRoot "intelligence\.venv\Scripts\python.exe"
if (Test-Path $VenvPython) {
    & $VenvPython -m ruff check intelligence
    if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
}
