# Build the ESP-IDF project (ESP-IDF v5.5.5, Windows install).
# Usage:  .\build.ps1                       # builds examples\3.7einkDvb
#         .\build.ps1 -Project examples\xxx # builds another example
[CmdletBinding()]
param(
    [string]$Project = 'examples\3.7einkDvb',
    [string]$IdfProfile = ''
)

$ErrorActionPreference = 'Stop'

. (Join-Path $PSScriptRoot 'idf-env.ps1')
Enable-IdfEnvironment -Explicit $IdfProfile -Project $Project

$proj = Join-Path $PSScriptRoot $Project
if (-not (Test-Path (Join-Path $proj 'CMakeLists.txt'))) { throw "not an ESP-IDF project: $proj" }

if ($global:IdfPy) {
    & $global:IdfPython $global:IdfPy -C $proj build
} else {
    idf.py -C $proj build
}
exit $LASTEXITCODE