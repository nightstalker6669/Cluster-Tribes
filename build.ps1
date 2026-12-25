param(
    [Parameter(Mandatory=$true)][string]$Sdk,
    [Parameter(Mandatory=$true)][string]$AsaApiLibrary,
    [Parameter(Mandatory=$true)][string]$Fmt,
    [Parameter(Mandatory=$true)][string]$Output
)
$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
$Sdk = (Resolve-Path $Sdk).Path
$AsaApiLibrary = (Resolve-Path $AsaApiLibrary).Path
$Fmt = (Resolve-Path $Fmt).Path
New-Item -ItemType Directory -Force $Output | Out-Null
$Output = (Resolve-Path $Output).Path
Push-Location $Output
try {
    $flags = @('/nologo', '/std:c++20', '/EHsc', '/utf-8', '/DUNICODE', '/D_UNICODE', '/DNOMINMAX', '/LD', '/Zi', '/O2')
    $includes = @("/I$Sdk", "/I$Sdk/API/UE", "/I$Sdk/API/UE/Windows", "/I$Fmt")
    $sources = @("$root/src/plugin.cpp", "$root/src/transport.cpp")
    $libraries = @('/link', '/DEBUG', '/INCREMENTAL:NO', '/OUT:ClusterTribes.dll', $AsaApiLibrary, 'winhttp.lib', 'ole32.lib')
    & cl.exe @flags @includes @sources @libraries
    if ($LASTEXITCODE -ne 0) { throw "C++ build failed ($LASTEXITCODE)" }
    Copy-Item "$root/config/PluginInfo.json" PluginInfo.json
} finally { Pop-Location }
