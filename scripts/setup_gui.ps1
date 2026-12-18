param(
    [switch]$Silent,
    [ValidateSet("Full", "StudioOnly")]
    [string]$Mode = "Full",
    [string]$InstallDir = "$env:LOCALAPPDATA\NexusDB",
    [switch]$NoPath,
    [switch]$NoShortcuts
)

$ErrorActionPreference = "Stop"
$ProgressPreference = "SilentlyContinue"
Add-Type -AssemblyName System.IO.Compression.FileSystem
$StageRoot = $PSScriptRoot
$ZipPath = Join-Path $StageRoot "nexusdb_payload.zip"

function Invoke-PayloadInstall {
    param(
        [string]$TargetDir,
        [string]$SelectedMode,
        [bool]$CreateShortcuts,
        [bool]$SkipPath
    )
    if (-not (Test-Path $ZipPath)) {
        throw "Installer payload archive 'nexusdb_payload.zip' is missing."
    }
    $ExtractDir = Join-Path ([System.IO.Path]::GetTempPath()) ("nexus_extract_" + [guid]::NewGuid().ToString("N"))
    New-Item -ItemType Directory -Force -Path $ExtractDir | Out-Null
    try {
        [System.IO.Compression.ZipFile]::ExtractToDirectory($ZipPath, $ExtractDir)

        $PythonExe = $null
        $cmdPy = Get-Command python -ErrorAction SilentlyContinue
        if ($cmdPy) { $PythonExe = $cmdPy.Source }
        if (-not $PythonExe) {
            $cmdPy3 = Get-Command py -ErrorAction SilentlyContinue
            if ($cmdPy3) {
                $r = & py -3 -c "import sys; print(sys.executable)" 2>$null
                if ($LASTEXITCODE -eq 0 -and $r) { $PythonExe = $r.Trim() }
            }
        }
        if (-not $PythonExe) {
            throw "Python 3.11 or newer was not found on PATH. Please install Python 3.11+ first."
        }

        $BinDir = Join-Path $TargetDir "bin"
        $LibDir = Join-Path $TargetDir "lib"
        $StudioDir = Join-Path $TargetDir "studio"
        New-Item -ItemType Directory -Force -Path $BinDir, $LibDir, $StudioDir | Out-Null

        # Stop any active NexusDB services before replacing binaries or runtime files
        $prevNexus = Join-Path $BinDir "nexus.cmd"
        if (Test-Path $prevNexus) {
            try { & cmd /c "`"$prevNexus`" stop" 2>$null | Out-Null } catch { }
        }
        Get-Process -ErrorAction SilentlyContinue | Where-Object {
            $_.ProcessName -in @("nexus_server", "nexus_db", "nexus_bench") -or
            ($_.Path -and $_.Path.StartsWith($TargetDir, [System.StringComparison]::OrdinalIgnoreCase))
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

        Invoke-WithRetry { Copy-Item -Force (Join-Path $ExtractDir "bin\*") $BinDir }
        if (Test-Path (Join-Path $LibDir "nexus_intelligence")) {
            Invoke-WithRetry { Remove-Item -Recurse -Force (Join-Path $LibDir "nexus_intelligence") }
        }
        Invoke-WithRetry { Copy-Item -Recurse -Force (Join-Path $ExtractDir "lib\nexus_intelligence") (Join-Path $LibDir "nexus_intelligence") }
        Invoke-WithRetry {
            Get-ChildItem -Force $StudioDir | Remove-Item -Recurse -Force
            Copy-Item -Recurse -Force (Join-Path $ExtractDir "studio\*") $StudioDir
        }

        $NexusCmd = @"
@echo off
setlocal
set "NEXUS_INSTALL_DIR=$TargetDir"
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
`$InstallDir = '$TargetDir'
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
            try { Remove-Item -Recurse -Force `$targetSub -ErrorAction Stop; break }
            catch { Start-Sleep -Milliseconds 300; if (`$i -eq 11) { throw } }
        }
    }
}
if (`$RemoveUserData) {
    `$dataHome = Join-Path `$env:USERPROFILE '.nexusdb'
    if (Test-Path `$dataHome) { Remove-Item -Recurse -Force `$dataHome }
}
try { Remove-Item -Recurse -Force `$InstallDir -ErrorAction Stop }
catch { Start-Process -WindowStyle Hidden cmd.exe -ArgumentList "/c ping -n 2 127.0.0.1 >nul & rmdir /s /q `"`$InstallDir`"" }
Write-Host 'NexusDB uninstalled cleanly.' -ForegroundColor Green
"@
        Set-Content -Path (Join-Path $TargetDir "uninstall.ps1") -Value $UninstallPs1 -Encoding UTF8

        if ($SelectedMode -eq "Full" -and -not $SkipPath) {
            $cur = [Environment]::GetEnvironmentVariable("Path", "User")
            $items = if ($cur) { $cur -split ";" | Where-Object { $_ } } else { @() }
            if (-not ($items | Where-Object { $_.TrimEnd("\") -eq $BinDir.TrimEnd("\") })) {
                [Environment]::SetEnvironmentVariable("Path", (($items + $BinDir) -join ";"), "User")
            }
        }

        if ($CreateShortcuts) {
            $wsh = New-Object -ComObject WScript.Shell
            $vbsTarget = Join-Path $BinDir "nexus-studio.vbs"
            foreach ($lnk in @(
                (Join-Path ([Environment]::GetFolderPath("Desktop")) "NexusDB Studio.lnk"),
                (Join-Path ([Environment]::GetFolderPath("Programs")) "NexusDB\NexusDB Studio.lnk")
            )) {
                $parent = Split-Path -Parent $lnk
                New-Item -ItemType Directory -Force -Path $parent | Out-Null
                $sc = $wsh.CreateShortcut($lnk)
                $sc.TargetPath = "$env:WINDIR\System32\wscript.exe"
                $sc.Arguments = "`"$vbsTarget`""
                $sc.WorkingDirectory = $TargetDir
                $sc.Description = "Launch NexusDB Studio"
                $sc.Save()
            }
        }
    } finally {
        if (Test-Path $ExtractDir) { Remove-Item -Recurse -Force $ExtractDir -ErrorAction SilentlyContinue }
    }
}

if ($Silent) {
    Invoke-PayloadInstall -TargetDir $InstallDir -SelectedMode $Mode -CreateShortcuts (-not $NoShortcuts) -SkipPath ([bool]$NoPath)
    Write-Host "NexusDB Setup ($Mode) completed at $InstallDir"
    exit 0
}

Add-Type -AssemblyName System.Windows.Forms
Add-Type -AssemblyName System.Drawing

$form = New-Object System.Windows.Forms.Form
$form.Text = "NexusDB Setup (v0.1.0)"
$form.Size = New-Object System.Drawing.Size(520, 410)
$form.StartPosition = "CenterScreen"
$form.FormBorderStyle = "FixedDialog"
$form.MaximizeBox = $false
$form.BackColor = [System.Drawing.Color]::FromArgb(19, 21, 27)
$form.ForeColor = [System.Drawing.Color]::FromArgb(243, 244, 246)
$form.Font = New-Object System.Drawing.Font("Segoe UI", 9.5)

$title = New-Object System.Windows.Forms.Label
$title.Text = "Install NexusDB"
$title.Font = New-Object System.Drawing.Font("Segoe UI", 16, [System.Drawing.FontStyle]::Bold)
$title.Location = New-Object System.Drawing.Point(24, 20)
$title.Size = New-Object System.Drawing.Size(450, 32)
$form.Controls.Add($title)

$sub = New-Object System.Windows.Forms.Label
$sub.Text = "Choose which components to install on this machine:"
$sub.ForeColor = [System.Drawing.Color]::FromArgb(156, 163, 175)
$sub.Location = New-Object System.Drawing.Point(24, 54)
$sub.Size = New-Object System.Drawing.Size(450, 22)
$form.Controls.Add($sub)

$rbFull = New-Object System.Windows.Forms.RadioButton
$rbFull.Text = "Studio + CLI (Recommended) — Desktop Studio UI + global 'nexus' CLI on PATH"
$rbFull.Checked = $true
$rbFull.Location = New-Object System.Drawing.Point(28, 88)
$rbFull.Size = New-Object System.Drawing.Size(460, 28)
$form.Controls.Add($rbFull)

$rbStudio = New-Object System.Windows.Forms.RadioButton
$rbStudio.Text = "Studio Only — Desktop & Start Menu Studio app (leaves terminal PATH untouched)"
$rbStudio.Location = New-Object System.Drawing.Point(28, 120)
$rbStudio.Size = New-Object System.Drawing.Size(460, 28)
$form.Controls.Add($rbStudio)

$lblDir = New-Object System.Windows.Forms.Label
$lblDir.Text = "Destination folder:"
$lblDir.Location = New-Object System.Drawing.Point(24, 164)
$lblDir.Size = New-Object System.Drawing.Size(200, 20)
$form.Controls.Add($lblDir)

$txtDir = New-Object System.Windows.Forms.TextBox
$txtDir.Text = $InstallDir
$txtDir.BackColor = [System.Drawing.Color]::FromArgb(12, 13, 16)
$txtDir.ForeColor = [System.Drawing.Color]::White
$txtDir.Location = New-Object System.Drawing.Point(24, 188)
$txtDir.Size = New-Object System.Drawing.Size(375, 25)
$form.Controls.Add($txtDir)

$btnBrowse = New-Object System.Windows.Forms.Button
$btnBrowse.Text = "Browse"
$btnBrowse.FlatStyle = "Flat"
$btnBrowse.Location = New-Object System.Drawing.Point(408, 187)
$btnBrowse.Size = New-Object System.Drawing.Size(76, 27)
$btnBrowse.Add_Click({
    $fbd = New-Object System.Windows.Forms.FolderBrowserDialog
    $fbd.SelectedPath = $txtDir.Text
    if ($fbd.ShowDialog() -eq "OK") { $txtDir.Text = $fbd.SelectedPath }
})
$form.Controls.Add($btnBrowse)

$chkShortcuts = New-Object System.Windows.Forms.CheckBox
$chkShortcuts.Text = "Create Desktop and Start Menu shortcuts for NexusDB Studio"
$chkShortcuts.Checked = $true
$chkShortcuts.Location = New-Object System.Drawing.Point(26, 230)
$chkShortcuts.Size = New-Object System.Drawing.Size(450, 24)
$form.Controls.Add($chkShortcuts)

$chkLaunch = New-Object System.Windows.Forms.CheckBox
$chkLaunch.Text = "Launch NexusDB Studio after installation finishes"
$chkLaunch.Checked = $true
$chkLaunch.Location = New-Object System.Drawing.Point(26, 258)
$chkLaunch.Size = New-Object System.Drawing.Size(450, 24)
$form.Controls.Add($chkLaunch)

$statusLbl = New-Object System.Windows.Forms.Label
$statusLbl.Text = "Ready."
$statusLbl.ForeColor = [System.Drawing.Color]::FromArgb(156, 163, 175)
$statusLbl.Location = New-Object System.Drawing.Point(24, 294)
$statusLbl.Size = New-Object System.Drawing.Size(460, 22)
$form.Controls.Add($statusLbl)

$btnInstall = New-Object System.Windows.Forms.Button
$btnInstall.Text = "Install NexusDB"
$btnInstall.BackColor = [System.Drawing.Color]::FromArgb(245, 158, 11)
$btnInstall.ForeColor = [System.Drawing.Color]::FromArgb(17, 19, 24)
$btnInstall.FlatStyle = "Flat"
$btnInstall.Font = New-Object System.Drawing.Font("Segoe UI", 10, [System.Drawing.FontStyle]::Bold)
$btnInstall.Location = New-Object System.Drawing.Point(344, 326)
$btnInstall.Size = New-Object System.Drawing.Size(140, 34)
$btnInstall.Add_Click({
    $btnInstall.Enabled = $false
    $statusLbl.Text = "Extracting binaries and configuring shortcuts..."
    [System.Windows.Forms.Application]::DoEvents()
    try {
        $chosenMode = if ($rbStudio.Checked) { "StudioOnly" } else { "Full" }
        Invoke-PayloadInstall -TargetDir $txtDir.Text -SelectedMode $chosenMode -CreateShortcuts $chkShortcuts.Checked -SkipPath $false
        $statusLbl.Text = "Installed successfully!"
        if ($chkLaunch.Checked) {
            Start-Process "$env:WINDIR\System32\wscript.exe" "`"$(Join-Path $txtDir.Text 'bin\nexus-studio.vbs')`""
        }
        [System.Windows.Forms.MessageBox]::Show("NexusDB ($chosenMode) installed successfully!", "NexusDB Setup", "OK", "Information") | Out-Null
        $form.Close()
    } catch {
        $statusLbl.Text = "Installation failed."
        [System.Windows.Forms.MessageBox]::Show($_.Exception.Message, "Setup Error", "OK", "Error") | Out-Null
        $btnInstall.Enabled = $true
    }
})
$form.Controls.Add($btnInstall)

[void]$form.ShowDialog()
