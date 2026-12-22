# SPDX-License-Identifier: MIT
# Reproduce the former 128 KiB automatic path storage while keeping every
# current flat dependency name and initialization step identical.
param([Parameter(Mandatory)][string]$Mesa, [string]$Output = 'opengl-legacy')
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest
$source = [IO.File]::ReadAllText((Join-Path $PSScriptRoot 'icd-proxy.cpp'))
$start = $source.IndexOf('struct ScopedModulePaths')
$end = $source.IndexOf('static bool sibling_path', $start)
if ($start -lt 0 -or $end -lt 0) { throw 'Proxy storage source changed' }
$old = $source.Substring($start, $end - $start)
if ($old -notmatch 'HeapAlloc' -or $old -notmatch 'HeapFree' -or $old -notmatch 'SetLastError') {
    throw 'Expected fixed heap-storage implementation not found'
}
$control = @'
struct ScopedModulePaths
{
    ModulePaths automatic;
    ModulePaths *value = &automatic;
};

'@
$path = Join-Path ([IO.Path]::GetTempPath()) ('viogpu-flat-stack-control-' + [guid]::NewGuid().ToString('N') + '.cpp')
[IO.File]::WriteAllText($path, $source.Remove($start, $end - $start).Insert($start, $control))
try {
    & "$PSScriptRoot/build-proxy.ps1" -Mesa $Mesa -Output $Output -ProxySource $path
} finally {
    Remove-Item -LiteralPath $path -ErrorAction SilentlyContinue
}
