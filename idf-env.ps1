# idf-env.ps1 -- locate and activate the ESP-IDF PowerShell environment.
#
# The install path differs between the machines this project is built on, so
# build.ps1 and build-watch.ps1 dot-source this file instead of hard-coding
# C:\Espressif. If auto-detection misses your install, pass the profile
# explicitly:
#
#     .\build.ps1 -IdfProfile 'D:\Espressif\tools\Microsoft.v5.5.5.PowerShell_profile.ps1'
#     .\build.ps1 -IdfProfile 'D:\esp\v5.5.5\esp-idf\export.ps1'

function Find-IdfActivation {
    param([string]$Explicit)

    if ($Explicit) {
        $resolved = Resolve-Path -LiteralPath $Explicit -ErrorAction Stop
        return $resolved.Path
    }

    # Already activated in this shell (idf.py is a function or on PATH).
    if (Get-Command idf.py -ErrorAction SilentlyContinue) { return $null }

    # Known installs for the two machines this project is built on. Both are
    # candidates; the first one that exists wins. The dynamic search below is
    # only a fallback for a third layout.
    $known = @(
        'C:\Espressif\tools\Microsoft.v*.PowerShell_profile.ps1',
        'D:\Codes\esp\Espressif\tools\Microsoft.v*.PowerShell_profile.ps1',
        'D:\Codes\espressif\.espressif\v5.5.5\esp-idf\export.ps1',
        'D:\Codes\esp\Espressif\frameworks\esp-idf-v5.5.6\export.ps1',
        'C:\Espressif\frameworks\esp-idf-v*\export.ps1'
    )
    foreach ($pattern in $known) {
        $hit = Get-ChildItem -Path $pattern -ErrorAction SilentlyContinue |
            Sort-Object LastWriteTime -Descending | Select-Object -First 1
        if ($hit) { return $hit.FullName }
    }

    $patterns = New-Object System.Collections.Generic.List[string]
    if ($env:IDF_PATH) {
        $patterns.Add((Join-Path $env:IDF_PATH 'export.ps1'))
    }

    $roots = New-Object System.Collections.Generic.List[string]
    foreach ($drive in @('C:', 'D:', 'E:')) {
        if (-not (Test-Path "${drive}\")) { continue }
        Get-ChildItem "${drive}\" -Directory -ErrorAction SilentlyContinue |
            Where-Object { $_.Name -match 'esp' } |
            ForEach-Object { $roots.Add($_.FullName) }
    }
    if ($env:USERPROFILE) { $roots.Add((Join-Path $env:USERPROFILE 'esp')) }
    # This repo often sits next to the install: D:\Codes\esp\devkit-hueleaf_base
    # and D:\Codes\esp\Espressif. Search one level above the repo too.
    $roots.Add((Split-Path $PSScriptRoot -Parent))

    foreach ($root in ($roots | Select-Object -Unique)) {
        if (-not (Test-Path $root)) { continue }
        # Espressif installer: <root>\tools\Microsoft.v*.PowerShell_profile.ps1
        $patterns.Add((Join-Path $root 'tools\Microsoft.v*.PowerShell_profile.ps1'))
        # Framework clone / VS Code extension: <root>\frameworks\esp-idf-v*\export.ps1
        $patterns.Add((Join-Path $root 'frameworks\*\export.ps1'))
        # Common layouts: <root>\esp-idf\export.ps1 and <root>\v5.x\esp-idf\export.ps1
        $patterns.Add((Join-Path $root 'esp-idf\export.ps1'))
        $patterns.Add((Join-Path $root 'v*\esp-idf\export.ps1'))
        $patterns.Add((Join-Path $root 'export.ps1'))
        # One level down, e.g. <root>\Espressif\tools.
        $patterns.Add((Join-Path $root '*\tools\Microsoft.v*.PowerShell_profile.ps1'))
        $patterns.Add((Join-Path $root '*\frameworks\*\export.ps1'))
        $patterns.Add((Join-Path $root '*\esp-idf\export.ps1'))
        $patterns.Add((Join-Path $root '*\v*\esp-idf\export.ps1'))
        $patterns.Add((Join-Path $root '*\export.ps1'))
    }

    foreach ($pattern in $patterns) {
        $hit = Get-ChildItem -Path $pattern -ErrorAction SilentlyContinue |
            Sort-Object LastWriteTime -Descending | Select-Object -First 1
        if ($hit) { return $hit.FullName }
    }
    return $null
}

# Direct discovery (no export.ps1): find the Python venv and the IDF source
# under the known tool roots and run idf.py with them. This is what the build
# cache used and it sidesteps export.ps1 problems in restricted shells.
function Find-IdfDirect {
    $roots = @(
        'C:\Espressif',
        'D:\Codes\esp\Espressif',
        'D:\Codes\espressif\.espressif'
    )
    if ($env:USERPROFILE) { $roots += (Join-Path $env:USERPROFILE '.espressif') }

    $idfCandidates = New-Object System.Collections.Generic.List[object]
    foreach ($root in $roots) {
        if (-not (Test-Path $root)) { continue }
        Get-ChildItem (Join-Path $root 'frameworks\esp-idf-v*') -Directory -ErrorAction SilentlyContinue |
            ForEach-Object { $idfCandidates.Add($_) }
        Get-ChildItem (Join-Path $root 'v*\esp-idf') -Directory -ErrorAction SilentlyContinue |
            ForEach-Object { $idfCandidates.Add($_) }
        $plain = Join-Path $root 'esp-idf'
        if (Test-Path (Join-Path $plain 'tools\idf.py')) { $idfCandidates.Add((Get-Item $plain)) }
    }
    $idf = $idfCandidates |
        Where-Object { Test-Path (Join-Path $_.FullName 'tools\idf.py') } |
        Sort-Object LastWriteTime -Descending | Select-Object -First 1
    if (-not $idf) { return $null }

    # Pair the venv with the IDF version: python_env dirs are named
    # idf<major.minor>_py<ver>_env, and a machine may host more than one IDF
    # version. The version sits either in the directory name
    # (...\esp-idf-v5.5.6) or in its parent (...\v5.5.5\esp-idf).
    $idfVersion = $null
    if ($idf.FullName -match '(?i)esp-idf-v([0-9]+\.[0-9]+)') {
        $idfVersion = $Matches[1]
    } elseif ($idf.FullName -match '(?i)[\\/]v([0-9]+\.[0-9]+)(?:\.[0-9]+)*[\\/]esp-idf(?:[\\/]|$)') {
        $idfVersion = $Matches[1]
    }

    # Prefer a version-matched venv (searched across all roots first), then
    # fall back to whatever venv exists.
    $python = $null
    if ($idfVersion) {
        foreach ($root in $roots) {
            if ($python -or -not (Test-Path $root)) { continue }
            $python = Get-ChildItem (Join-Path $root "python_env\idf$($idfVersion)_py*\Scripts\python.exe") -ErrorAction SilentlyContinue |
                Sort-Object LastWriteTime -Descending | Select-Object -First 1
        }
    }
    $toolsRoot = $null
    foreach ($root in $roots) {
        if (-not (Test-Path $root)) { continue }
        if (-not $python) {
            $python = Get-ChildItem (Join-Path $root 'python_env\idf*_py*\Scripts\python.exe') -ErrorAction SilentlyContinue |
                Sort-Object LastWriteTime -Descending | Select-Object -First 1
        }
        if (-not $toolsRoot -and (Test-Path (Join-Path $root 'tools\ninja'))) { $toolsRoot = $root }
    }
    if (-not $python) { return $null }
    if (-not $toolsRoot) {
        $toolsRoot = Split-Path (Split-Path (Split-Path (Split-Path $python.FullName -Parent) -Parent) -Parent) -Parent
    }
    return [pscustomobject]@{
        Python    = $python.FullName
        IdfPath   = $idf.FullName
        ToolsPath = $toolsRoot
    }
}

# Prepend the native tools (ninja, cmake, git, ccache, toolchains) to PATH and
# set IDF_PYTHON_ENV_PATH. Find-IdfDirect only gives us the venv python and
# idf.py; idf.py itself still needs the rest of the toolchain on PATH
# (export.ps1 normally does this, but it cannot run without a proper python on
# PATH -- the WindowsApps stub shadows it). Managed tools go ahead of whatever
# is already on PATH (for example an unsupported system CMake).
function Add-IdfToolPaths {
    param([string]$ToolsRoot, [string]$PythonPath)

    if ($PythonPath) {
        $env:IDF_PYTHON_ENV_PATH = Split-Path (Split-Path $PythonPath -Parent) -Parent
        # Lowest priority here; subprocesses should still find the venv python.
        $env:PATH = (Split-Path $PythonPath -Parent) + ';' + $env:PATH
    }
    if (-not ($ToolsRoot -and (Test-Path $ToolsRoot))) { return }

    # Tool executables live under <IDF_TOOLS_PATH>\tools\<tool>\<ver>\...
    # (ninja, cmake, the toolchains, ...), while python_env sits directly
    # under <IDF_TOOLS_PATH>. Some layouts set IDF_TOOLS_PATH to the tools
    # directory itself; handle both.
    $toolBase = if (Test-Path (Join-Path $ToolsRoot 'tools\ninja')) {
        Join-Path $ToolsRoot 'tools'
    } else {
        $ToolsRoot
    }

    $patterns = @(
        'ninja\*',                                 # ninja.exe directly in the version dir
        'cmake\*\bin',
        'idf-git\*\cmd',
        'ccache\*\ccache-*',                       # ccache.exe directly in that dir
        'xtensa-esp-elf\*\xtensa-esp-elf\bin',
        'riscv32-esp-elf\*\riscv32-esp-elf\bin',
        'esp32ulp-elf\*\esp32ulp-elf\bin',
        'dfu-util\*'
    )
    $entries = New-Object System.Collections.Generic.List[string]
    foreach ($pattern in $patterns) {
        Get-ChildItem (Join-Path $toolBase $pattern) -Directory -ErrorAction SilentlyContinue |
            ForEach-Object { $entries.Add($_.FullName) }
    }
    if ($entries.Count) {
        $env:PATH = (($entries -join ';') + ';' + $env:PATH)
    }

    # The rom ELF directory feeds gen_gdbinit.py (debugging symbols); without
    # it cmake warns "ESP_ROM_ELF_DIR environment variable is not defined".
    $romElfs = Get-ChildItem (Join-Path $toolBase 'esp-rom-elfs\*') -Directory -ErrorAction SilentlyContinue |
        Sort-Object LastWriteTime -Descending | Select-Object -First 1
    if ($romElfs) { $env:ESP_ROM_ELF_DIR = $romElfs.FullName }
}

function Enable-IdfEnvironment {
    param([string]$Explicit, [string]$Project = '')

    # The compiler writes scratch files into TMP/TEMP, but gcc intermittently
    # fails with "Cannot create temporary file in <system TEMP>: Permission
    # denied" (seen even where plain writes to %TEMP% succeed, e.g. in
    # confined shells). Point the toolchain's temp variables at a
    # workspace-local directory instead; this only changes the environment of
    # processes started from this shell.
    $tmp = Join-Path $PSScriptRoot '.esp-build\tmp'
    try {
        New-Item -ItemType Directory -Force -Path $tmp -ErrorAction Stop | Out-Null
        foreach ($name in 'TMP', 'TEMP', 'TMPDIR') {
            Set-Item -Path ("env:" + $name) -Value $tmp
        }
    } catch {
        Write-Warning "Could not redirect toolchain temp dir to $tmp : $($_.Exception.Message)"
    }

    # Git is not in PATH after the tool setup on some installs; add the usual
    # location when present so the component manager and submodule checks work.
    $gitCmd = 'C:\Program Files\Git\cmd'
    if ((Test-Path (Join-Path $gitCmd 'git.exe')) -and ($env:PATH -notlike "*$gitCmd*")) {
        $env:PATH = "$gitCmd;$env:PATH"
    }

    if (Get-Command idf.py -ErrorAction SilentlyContinue) { return }

    if ($Explicit) {
        try {
            $activationCommand = Get-Command -Name $Explicit -ErrorAction Stop
            . $activationCommand
        } catch {
            Write-Warning "ESP-IDF profile failed: $($_.Exception.Message)"
        }
        if (Get-Command idf.py -ErrorAction SilentlyContinue) { return }
    }

    $direct = Find-IdfDirect
    if ($direct) {
        $env:IDF_PATH = $direct.IdfPath
        $env:IDF_TOOLS_PATH = $direct.ToolsPath
        # Put the managed toolchain, cmake and ninja ahead of whatever is on
        # the system PATH.
        Add-IdfToolPaths -ToolsRoot $direct.ToolsPath -PythonPath $direct.Python
        $global:IdfPython = $direct.Python
        $global:IdfPy = Join-Path $direct.IdfPath 'tools\idf.py'
        Write-Host "Using ESP-IDF: $($direct.IdfPath)"
        Write-Host "  python: $($direct.Python)"
        Write-Host "  tools:  $($direct.ToolsPath)"
        return
    }

    # Last resort: auto-detected export.ps1 / installer profile.
    $activation = @(Find-IdfActivation) | Select-Object -First 1
    if ($activation) {
        $activation = [string]$activation
        Write-Host "Activating ESP-IDF: $activation"
        try {
            $activationCommand = Get-Command -Name $activation -ErrorAction Stop
            . $activationCommand
        } catch {
            Write-Warning "ESP-IDF activation failed: $($_.Exception.Message)"
        }
    }
    if (Get-Command idf.py -ErrorAction SilentlyContinue) { return }

    # Reuse the absolute paths already stored in the build tree.
    if ($Project) {
        $cache = Join-Path $PSScriptRoot (Join-Path $Project 'build\CMakeCache.txt')
        if (Test-Path $cache) {
            $text = Get-Content -LiteralPath $cache -Raw
            $python = [regex]::Match($text, '(?m)^PYTHON:UNINITIALIZED=(.+)$').Groups[1].Value.Trim()
            $idfPath = [regex]::Match($text, '(?m)^esp-idf_SOURCE_DIR:STATIC=(.+)$').Groups[1].Value.Trim()
            $idfPath = $idfPath -replace '/', '\'
            if ($python -and $idfPath) {
                $env:IDF_PATH = $idfPath
                if (-not $env:IDF_TOOLS_PATH) {
                    $env:IDF_TOOLS_PATH = Split-Path (Split-Path (Split-Path (Split-Path $python -Parent) -Parent) -Parent) -Parent
                }
                Add-IdfToolPaths -ToolsRoot $env:IDF_TOOLS_PATH -PythonPath $python
                $global:IdfPython = $python
                $global:IdfPy = Join-Path $idfPath 'tools\idf.py'
                Write-Host "Using idf.py from the build cache: $global:IdfPy"
                return
            }
        }
    }
    throw ('ESP-IDF not found. Install it, activate it in this shell, or pass ' +
           '-IdfProfile <path to Microsoft.v*.PowerShell_profile.ps1 or esp-idf\export.ps1>.')
}
