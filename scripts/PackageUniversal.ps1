param(
    [string]$BuildDirectory = "build/Release",
    [string]$OutputDirectory = "dist"
)
$ErrorActionPreference = "Stop"
Add-Type -AssemblyName System.IO.Compression
Add-Type -AssemblyName System.IO.Compression.FileSystem

function Assert-X64Binary([string]$Path) {
    $stream = [IO.File]::OpenRead($Path)
    try {
        $reader = [IO.BinaryReader]::new($stream)
        if ($stream.Length -lt 64 -or $reader.ReadUInt16() -ne 0x5A4D) { throw "Invalid PE: $Path" }
        $stream.Position = 0x3c
        $offset = $reader.ReadUInt32()
        if ($offset -gt $stream.Length - 6) { throw "Invalid PE offset: $Path" }
        $stream.Position = $offset
        if ($reader.ReadUInt32() -ne 0x4550 -or $reader.ReadUInt16() -ne 0x8664) { throw "Not x64 PE: $Path" }
    } finally { $stream.Dispose() }
}

$asi = (Resolve-Path "$BuildDirectory/REUpscalerBridge.asi").Path
$shim = (Resolve-Path "$BuildDirectory/ffx_fsr2_api_x64.dll").Path
Assert-X64Binary $asi
Assert-X64Binary $shim
& "$BuildDirectory/bridge_tests.exe" $shim
if ($LASTEXITCODE -ne 0) { throw "Shim export tests failed" }
New-Item -ItemType Directory -Path $OutputDirectory -Force | Out-Null
$zipPath = [IO.Path]::GetFullPath((Join-Path $OutputDirectory "REUpscalerBridge.zip"))
if (Test-Path -LiteralPath $zipPath) { Remove-Item -LiteralPath $zipPath }
$zip = [IO.Compression.ZipFile]::Open($zipPath, [IO.Compression.ZipArchiveMode]::Create)
try {
    [IO.Compression.ZipFileExtensions]::CreateEntryFromFile($zip, $asi, "REUpscalerBridge.asi") | Out-Null
    [IO.Compression.ZipFileExtensions]::CreateEntryFromFile($zip, $shim, "ffx_fsr2_api_x64.dll") | Out-Null
} finally { $zip.Dispose() }
$zip = [IO.Compression.ZipFile]::OpenRead($zipPath)
try {
    $expected = @("REUpscalerBridge.asi", "ffx_fsr2_api_x64.dll")
    if ($zip.Entries.Count -ne 2) { throw "Unexpected ZIP inventory" }
    foreach ($name in $expected) {
        $entry = @($zip.Entries | Where-Object { $_.FullName -ceq $name })
        if ($entry.Count -ne 1) { throw "Missing or duplicate ZIP entry: $name" }
        $entry = $entry[0]
        if (!$entry -or $entry.Length -le 0) { throw "Missing or empty ZIP entry: $name" }
    }
} finally { $zip.Dispose() }
Write-Output "Validated $zipPath"
