param(
    [string]$InstallDir = "$env:LOCALAPPDATA\NexusDB",
    [ValidateSet("Full", "StudioOnly")]
    [string]$Mode = "Full",
    [string]$PayloadDir = "",
    [switch]$SkipBuild,
    [switch]$NoPath,
    [switch]$NoShortcuts
)

$ErrorActionPreference = "Stop"
$RepoRoot = (Resolve-Path (Join-Path $PSScriptRoot "..")).Path

Write-Host "=== NexusDB Installer ($Mode) ===" -ForegroundColor Cyan
Write-Host "InstallDir : $InstallDir"

function Resolve-PythonExe {
    if ($PayloadDir -eq "") {
        $venvPy = Join-Path $RepoRoot "intelligence\.venv\Scripts\python.exe"
        if (Test-Path $venvPy) { return $venvPy }
    }
    $cmdPy = Get-Command python -ErrorAction SilentlyContinue
    if ($cmdPy) { return $cmdPy.Source }
    $cmdPy3 = Get-Command py -ErrorAction SilentlyContinue
    if ($cmdPy3) {
        $resolved = & py -3 -c "import sys; print(sys.executable)" 2>$null
        if ($LASTEXITCODE -eq 0 -and $resolved) { return $resolved.Trim() }
    }
    throw "Python 3.11+ was not found on PATH. Install Python 3.11+ and re-run setup."
}

function Find-Binary([string]$Name) {
    if ($PayloadDir -ne "") {
        $p = Join-Path $PayloadDir "bin\$Name.exe"
        if (Test-Path $p) { return $p }
        return $null
    }
    $cands = @(
        (Join-Path $RepoRoot "build\database-engine\$Name.exe"),
        (Join-Path $RepoRoot "build\database-engine\Release\$Name.exe"),
        (Join-Path $RepoRoot "build\database-engine\Debug\$Name.exe")
    )
    foreach ($c in $cands) {
        if (Test-Path $c) { return $c }
    }
    return $null
}

if ($PayloadDir -eq "" -and -not $SkipBuild) {
    if (-not (Find-Binary "nexus_db") -or -not (Find-Binary "nexus_server")) {
        Write-Host "[1/4] Building C++ database engine binaries..." -ForegroundColor Yellow
        & powershell -ExecutionPolicy Bypass -File (Join-Path $RepoRoot "scripts\build.ps1")
        if ($LASTEXITCODE -ne 0) { throw "Engine build failed." }
    }

    $DashIndex = Join-Path $RepoRoot "dashboard\dist\index.html"
    if (-not (Test-Path $DashIndex)) {
        Write-Host "[2/4] Building NexusDB Studio UI bundle..." -ForegroundColor Yellow
        Push-Location (Join-Path $RepoRoot "dashboard")
        try {
            if (-not (Test-Path "node_modules")) {
                & npm install
                if ($LASTEXITCODE -ne 0) { throw "npm install failed." }
            }
            & npm run build
            if ($LASTEXITCODE -ne 0) { throw "Dashboard build failed." }
        } finally {
            Pop-Location
        }
    }
}

$PythonExe = Resolve-PythonExe
$BinDir = Join-Path $InstallDir "bin"
$LibDir = Join-Path $InstallDir "lib"
$StudioDir = Join-Path $InstallDir "studio"

Write-Host "[3/4] Copying binaries, runtime, and Studio assets..." -ForegroundColor Yellow
New-Item -ItemType Directory -Force -Path $BinDir, $LibDir, $StudioDir | Out-Null

$prevNexus = Join-Path $BinDir "nexus.cmd"
if (Test-Path $prevNexus) {
    try { & cmd /c "`"$prevNexus`" stop" 2>$null | Out-Null } catch { }
}
Get-Process -ErrorAction SilentlyContinue | Where-Object {
    $_.ProcessName -in @("nexus_server", "nexus_db", "nexus_bench") -or
    ($_.Path -and $_.Path.StartsWith($InstallDir, [System.StringComparison]::OrdinalIgnoreCase))
} | Stop-Process -Force -ErrorAction SilentlyContinue
try {
    Get-CimInstance Win32_Process -Filter "Name = 'python.exe' OR Name = 'pythonw.exe'" -ErrorAction SilentlyContinue | Where-Object {
        $_.CommandLine -and ($_.CommandLine -match 'nexus_intelligence\.(studio|server)')
    } | ForEach-Object { Stop-Process -Id $_.ProcessId -Force -ErrorAction SilentlyContinue }
} catch { }
Start-Sleep -Milliseconds 300

function Invoke-WithRetry([scriptblock]$Action) {
    for ($attempt = 0; $attempt -lt 12; $attempt++) {
        try {
            & $Action
            return
        } catch {
            if ($attempt -eq 11) { throw }
            Start-Sleep -Milliseconds 300
        }
    }
}

foreach ($exeName in @("nexus_db", "nexus_server", "nexus_bench")) {
    $src = Find-Binary $exeName
    if ($src) {
        Invoke-WithRetry { Copy-Item -Force $src (Join-Path $BinDir "$exeName.exe") }
    } elseif ($exeName -ne "nexus_bench") {
        throw "Required binary '$exeName.exe' not found."
    }
}

$PkgSrc = if ($PayloadDir -ne "") { Join-Path $PayloadDir "lib\nexus_intelligence" } else { Join-Path $RepoRoot "intelligence\nexus_intelligence" }
$PkgDest = Join-Path $LibDir "nexus_intelligence"
if (Test-Path $PkgDest) { Invoke-WithRetry { Remove-Item -Recurse -Force $PkgDest } }
Invoke-WithRetry { Copy-Item -Recurse -Force $PkgSrc $PkgDest }

$DashSrc = if ($PayloadDir -ne "") { Join-Path $PayloadDir "studio" } else { Join-Path $RepoRoot "dashboard\dist" }
if (Test-Path $DashSrc) {
    Invoke-WithRetry {
        Get-ChildItem -Force $StudioDir | Remove-Item -Recurse -Force
        Copy-Item -Recurse -Force (Join-Path $DashSrc "*") $StudioDir
    }
}

$NexusCmd = @"
@echo off
setlocal
set "NEXUS_INSTALL_DIR=$InstallDir"
set "NEXUS_BIN_DIR=%NEXUS_INSTALL_DIR%\bin"
set "NEXUS_DASHBOARD_DIR=%NEXUS_INSTALL_DIR%\studio"
set "PYTHONPATH=%NEXUS_INSTALL_DIR%\lib;%PYTHONPATH%"
"$PythonExe" -m nexus_intelligence.cli %*
"@
Set-Content -Path (Join-Path $BinDir "nexus.cmd") -Value $NexusCmd -Encoding ASCII

$StudioVbs = @"
Set shell = CreateObject("WScript.Shell")
shell.Run """$BinDir\nexus.cmd"" studio", 0, False
"@
Set-Content -Path (Join-Path $BinDir "nexus-studio.vbs") -Value $StudioVbs -Encoding ASCII

$UninstallPs1 = @"
param([switch]`$RemoveUserData)
`$ErrorActionPreference = 'Stop'
`$InstallDir = '$InstallDir'
`$BinDir = Join-Path `$InstallDir 'bin'

`$userPath = [Environment]::GetEnvironmentVariable('Path', 'User')
if (`$userPath) {
    `$parts = `$userPath -split ';' | Where-Object { `$_ }
    if (`$parts | Where-Object { `$_.TrimEnd('\') -eq `$BinDir.TrimEnd('\') }) {
        `$filtered = (`$parts | Where-Object { `$_.TrimEnd('\') -ne `$BinDir.TrimEnd('\') }) -join ';'
        [Environment]::SetEnvironmentVariable('Path', `$filtered, 'User')
    }
}

try {
    `$desktopDir = [Environment]::GetFolderPath('Desktop')
    if (`$desktopDir) {
        `$desktopLnk = Join-Path `$desktopDir 'NexusDB Studio.lnk'
        if (Test-Path `$desktopLnk -ErrorAction SilentlyContinue) { Remove-Item -Force `$desktopLnk -ErrorAction SilentlyContinue }
    }
    `$programsDir = [Environment]::GetFolderPath('Programs')
    if (`$programsDir) {
        `$startMenuDir = Join-Path `$programsDir 'NexusDB'
        if (Test-Path `$startMenuDir -ErrorAction SilentlyContinue) { Remove-Item -Recurse -Force `$startMenuDir -ErrorAction SilentlyContinue }
    }
} catch { }

Get-Process -ErrorAction SilentlyContinue | Where-Object { `$_.Path -and `$_.Path.StartsWith(`$BinDir, [System.StringComparison]::OrdinalIgnoreCase) } | Stop-Process -Force -ErrorAction SilentlyContinue

foreach (`$sub in @('bin', 'lib', 'studio')) {
    `$targetSub = Join-Path `$InstallDir `$sub
    if (Test-Path `$targetSub) {
        for (`$i = 0; `$i -lt 12; `$i++) {
            try {
                Remove-Item -Recurse -Force `$targetSub -ErrorAction Stop
                break
            } catch {
                Start-Sleep -Milliseconds 300
                if (`$i -eq 11) { throw }
            }
        }
    }
}
if (`$RemoveUserData) {
    `$dataHome = Join-Path `$env:USERPROFILE '.nexusdb'
    if (Test-Path `$dataHome) { Remove-Item -Recurse -Force `$dataHome }
}
try {
    Remove-Item -Recurse -Force `$InstallDir -ErrorAction Stop
} catch {
    Start-Process -WindowStyle Hidden cmd.exe -ArgumentList "/c ping -n 2 127.0.0.1 >nul & rmdir /s /q `"`$InstallDir`""
}
Write-Host 'NexusDB uninstalled cleanly.' -ForegroundColor Green
"@
Set-Content -Path (Join-Path $InstallDir "uninstall.ps1") -Value $UninstallPs1 -Encoding UTF8

Write-Host "[4/4] Finalizing shortcuts & environment ($Mode)..." -ForegroundColor Yellow
if ($Mode -eq "Full" -and -not $NoPath) {
    $currentPath = [Environment]::GetEnvironmentVariable("Path", "User")
    $entries = @()
    if ($currentPath) { $entries = $currentPath -split ";" | Where-Object { $_ } }
    if (-not ($entries | Where-Object { $_.TrimEnd("\") -eq $BinDir.TrimEnd("\") })) {
        $newPath = (($entries + $BinDir) -join ";")
        [Environment]::SetEnvironmentVariable("Path", $newPath, "User")
        Write-Host "  Added $BinDir to User PATH." -ForegroundColor Green
    }
}

if (-not $NoShortcuts) {
    $wsh = New-Object -ComObject WScript.Shell
    $vbsTarget = Join-Path $BinDir "nexus-studio.vbs"
    foreach ($lnkPath in @(
        (Join-Path ([Environment]::GetFolderPath("Desktop")) "NexusDB Studio.lnk"),
        (Join-Path ([Environment]::GetFolderPath("Programs")) "NexusDB\NexusDB Studio.lnk")
    )) {
        $parent = Split-Path -Parent $lnkPath
        New-Item -ItemType Directory -Force -Path $parent | Out-Null
        $sc = $wsh.CreateShortcut($lnkPath)
        $sc.TargetPath = "$env:WINDIR\System32\wscript.exe"
        $sc.Arguments = "`"$vbsTarget`""
        $sc.WorkingDirectory = $InstallDir
        $sc.Description = "Launch NexusDB Studio & Local Database Control Center"
        $sc.Save()
    }
    Write-Host "  Created Desktop & Start Menu shortcuts for NexusDB Studio." -ForegroundColor Green
}

Write-Host "Installation complete!" -ForegroundColor Green
