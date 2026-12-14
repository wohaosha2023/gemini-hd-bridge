param(
    [ValidateSet('release','debug')][string]$Variant = 'release',
    [string]$IdfPath = "$env:USERPROFILE/esp/esp-idf-v5.5.1",
    [string]$ToolsPath = "$env:USERPROFILE/esp/tools-v5.5.1"
)
$ErrorActionPreference = 'Stop'
$projectRoot = Split-Path $PSScriptRoot -Parent
$buildRoot = "$env:USERPROFILE/esp/builds/gemini-hd-bridge-$Variant"
$pythonEnv = Get-ChildItem -LiteralPath "$ToolsPath/python_env" -Directory |
    Where-Object Name -Like 'idf5.5_py*_env' | Select-Object -First 1
if (!$pythonEnv) { throw "ESP-IDF Python environment missing: $ToolsPath" }
$env:IDF_TOOLS_PATH = $ToolsPath
$env:PATH = "$($pythonEnv.FullName)/Scripts;" + $env:PATH
. "$IdfPath/export.ps1"
New-Item -ItemType Directory -Force $buildRoot | Out-Null
Copy-Item -LiteralPath "$projectRoot/sdkconfig.$Variant" -Destination "$buildRoot/sdkconfig"
Push-Location $projectRoot
try {
    & "$($pythonEnv.FullName)/Scripts/python.exe" "$IdfPath/tools/idf.py" `
        -B $buildRoot -D "SDKCONFIG=$buildRoot/sdkconfig" build
    if ($LASTEXITCODE -ne 0) { throw "ESP-IDF build failed: $LASTEXITCODE" }
    Write-Host "Built $Variant firmware: $buildRoot/gemini_hd_bridge.bin"
} finally {
    Pop-Location
}
