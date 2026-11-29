# Agent notes — HueLeaf E-Ink DevKit

## Toolchain
- ESP-IDF **v5.5.x** is installed **natively on Windows**, not in WSL. The two machines use different roots; `idf-env.ps1` checks both and uses whichever exists:
  - tools `C:\Espressif\tools` (IDF source `D:\Codes\espressif\.espressif\v5.5.5\esp-idf`)
  - tools `D:\Codes\esp\Espressif\tools` (IDF source `D:\Codes\esp\Espressif\frameworks\esp-idf-v5.5.6`)
  - `idf-env.ps1` finds the Python venv + IDF source under these roots and runs `idf.py` directly; `export.ps1` / the installer profile is only a fallback
  - `-IdfProfile <path>` overrides the search
  - target chip: `esp32c5`
- Do not migrate this project to WSL, containers, or another toolchain: the compiler, python venv and
  openocd are Windows-native and already installed.

## Build
DSH starts every shell with `-NoProfile`, so the IDF environment is not active by default.

```powershell
.\build.ps1                                   # builds examples\3.7einkDvb
.\build.ps1 -Project examples\<name>          # another example
```

Equivalent one-liner (the environment detection lives in `idf-env.ps1`; direct mode exposes the
resolved interpreter/paths as `$global:IdfPython` / `$global:IdfPy`, because `idf.py` itself is not
placed on `PATH`):

```powershell
. (Join-Path $PSScriptRoot 'idf-env.ps1'); Enable-IdfEnvironment
& $global:IdfPython $global:IdfPy -C examples\3.7einkDvb build
```

Artifacts land in `examples\3.7einkDvb\build\` (`3.7einkDvb.bin`, `bootloader\bootloader.bin`,
`partition_table\partition-table.bin`). A successful build ends with `Project build complete.`

## Auto build loop (agent verification)
Agent shells cannot run `idf.py` itself: DSH blocks the named pipes/asyncio subprocess layer it uses
(see «Permission mode»). Builds go through the external watcher instead:

1. Ask the user to start the watcher once in a normal PowerShell window and keep it open:
   `powershell -ExecutionPolicy Bypass -File .\build-watch.ps1`
   If auto-detection fails, add `-IdfProfile 'D:\path\to\Microsoft.v*.PowerShell_profile.ps1'`.
   The watcher resolves the IDF environment **once at startup**, so restart it after editing
   `idf-env.ps1`, `build.ps1` or `build-watch.ps1`.
2. It rebuilds 3 s after anything under `examples\3.7einkDvb\main` (or the project's
   `CMakeLists.txt`, `sdkconfig`, `sdkconfig.defaults`, `partitions.csv`) changes.
3. Outputs: `.esp-build\last.log` (full log), `.esp-build\status.txt`
   (`BUILDING <ts>`, then `OK exit=0 ...` or `FAILED exit=<code> ...`),
   `.esp-build\heartbeat.txt` (refreshed every 10 s, proves the watcher is alive),
   `.esp-build\history.log`.
4. Poll `status.txt` from the workspace after editing; a new `OK/FAILED` line means the build
   finished. `.esp-build/` is gitignored.

Flash / monitor (needs the board on a COM port; PID/VID is in the dev docs). Same environment
bootstrap as above, from a normal PowerShell window:

```powershell
. .\idf-env.ps1; Enable-IdfEnvironment
& $global:IdfPython $global:IdfPy -C examples\3.7einkDvb -p COM3 flash monitor
```

## Permission mode
`idf.py` cannot run from a DSH shell at all, regardless of the sandbox mode: DSH blocks the named
pipes that Python's `asyncio` subprocess layer needs, so the build dies with
`PermissionError: [WinError 5]` or a missing `idf_py_stderr_output_*` file. Run builds through
`build-watch.ps1` / `build.ps1` from a normal PowerShell window. This workspace still expects
**danger-full-access** so file edits and analysis commands are not restricted.

## Paths
Keep the repository path ASCII-only. `kconfgen` decodes `config.env` with the system code page (GBK on this
machine) and fails with `UnicodeDecodeError` when the project path contains non-ASCII characters.