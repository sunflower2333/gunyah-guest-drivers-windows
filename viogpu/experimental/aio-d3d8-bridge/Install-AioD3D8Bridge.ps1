#requires -Version 5.1
[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$Executable,
    [Parameter(Mandatory)][string]$BridgeDll
)
$ErrorActionPreference = 'Stop'
Set-StrictMode -Version Latest

$exe = Get-Item -LiteralPath $Executable
$dll = Get-Item -LiteralPath $BridgeDll
$knownAio = '3B56973CAE4EF69E7DB05AAECB100291D391FEF79C20D70D2E85D9CCDAB1E95F'
if ((Get-FileHash -LiteralPath $exe.FullName).Hash -cne $knownAio) {
    throw 'Expected the original x86 AIO Graphics Test 2.0.1 executable'
}

$binary = [IO.File]::OpenRead($dll.FullName)
try {
    $header = [IO.BinaryReader]::new($binary)
    if ($header.ReadUInt16() -ne 0x5a4d) { throw 'Expected a PE DLL' }
    $binary.Position = 0x3c
    $binary.Position = $header.ReadUInt32()
    if ($header.ReadUInt32() -ne 0x4550 -or $header.ReadUInt16() -ne 0x14c) {
        throw 'Expected an x86 PE DLL'
    }
    # The PE signature and 20-byte COFF header precede the optional header.
    $binary.Position += 16
    if (($header.ReadUInt16() -band 0x2000) -eq 0) { throw 'Expected a PE DLL' }
} finally {
    $binary.Dispose()
}

$name = 'DroidVM.AIO.D3D8Bridge.x86'
$assemblyDir = Join-Path $exe.DirectoryName $name
$assemblyManifest = Join-Path $assemblyDir "$name.manifest"
$appManifest = "$($exe.FullName).manifest"
$installedDll = Join-Path $assemblyDir 'd3d8.dll'
$assemblyText = @"
<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<assembly xmlns="urn:schemas-microsoft-com:asm.v1" manifestVersion="1.0">
  <assemblyIdentity type="win32" name="$name" version="1.0.0.0" processorArchitecture="x86" />
  <file name="d3d8.dll" />
</assembly>
"@
$appText = @"
<?xml version="1.0" encoding="UTF-8" standalone="yes"?>
<assembly xmlns="urn:schemas-microsoft-com:asm.v1" manifestVersion="1.0">
  <assemblyIdentity type="win32" name="DroidVM.AIO.GraphicsTest" version="1.0.0.0" processorArchitecture="x86" />
  <dependency>
    <dependentAssembly>
      <assemblyIdentity type="win32" name="$name" version="1.0.0.0" processorArchitecture="x86" />
    </dependentAssembly>
  </dependency>
</assembly>
"@
$dllHash = (Get-FileHash -LiteralPath $dll.FullName).Hash
if ((Test-Path -LiteralPath $assemblyDir) -or (Test-Path -LiteralPath $appManifest)) {
    if ((Test-Path -LiteralPath $installedDll -PathType Leaf) -and
        (Test-Path -LiteralPath $assemblyManifest -PathType Leaf) -and
        (Test-Path -LiteralPath $appManifest -PathType Leaf) -and
        (Get-FileHash -LiteralPath $installedDll).Hash -ceq $dllHash -and
        ((Get-Content -Raw -LiteralPath $assemblyManifest) -replace "\r\n", "\n").TrimEnd() -ceq ($assemblyText -replace "\r\n", "\n").TrimEnd() -and
        ((Get-Content -Raw -LiteralPath $appManifest) -replace "\r\n", "\n").TrimEnd() -ceq ($appText -replace "\r\n", "\n").TrimEnd()) {
        [pscustomobject]@{ Executable = $exe.FullName; Bridge = $installedDll; SHA256 = $dllHash }
        return
    }
    throw 'An existing manifest or private assembly differs'
}
if (Get-Process -Name $exe.BaseName -ErrorAction SilentlyContinue) {
    throw 'Close the x86 AIO Graphics Test before installing the bridge'
}

$originalWrite = $exe.LastWriteTimeUtc
$directoryCreated = $false
$manifestPublished = $false
$utf8 = [Text.UTF8Encoding]::new($false)
$tempManifest = "$appManifest.$([Guid]::NewGuid().ToString('N')).tmp"
try {
    New-Item -ItemType Directory -Path $assemblyDir | Out-Null
    $directoryCreated = $true
    [IO.File]::Copy($dll.FullName, $installedDll)
    [IO.File]::WriteAllText($assemblyManifest, $assemblyText, $utf8)
    [IO.File]::WriteAllText($tempManifest, $appText, $utf8)
    [IO.File]::Move($tempManifest, $appManifest)
    $manifestPublished = $true

    # Windows caches the activation context using the executable timestamp.
    [IO.File]::SetLastWriteTimeUtc($exe.FullName, [DateTime]::UtcNow)
} catch {
    if ($manifestPublished) { Remove-Item -LiteralPath $appManifest }
    if (Test-Path -LiteralPath $tempManifest) { Remove-Item -LiteralPath $tempManifest }
    if ($directoryCreated) { Remove-Item -LiteralPath $assemblyDir -Recurse }
    [IO.File]::SetLastWriteTimeUtc($exe.FullName, $originalWrite)
    throw
}
[pscustomobject]@{ Executable = $exe.FullName; Bridge = $installedDll; SHA256 = $dllHash }
