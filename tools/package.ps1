<#
  Builds the player release: dist\goh_coop-<version>\ (and a .zip of it) with
    goh_coop_setup.exe      installer (finds the game, installs/updates/uninstalls)
    payload\                our own files only: goh_coop.asi, mod.info, main.pot, layout fragments
    README.txt
  No game files are included: the installer patches the player's own layouts.
  Usage: powershell -ExecutionPolicy Bypass -File tools\package.ps1 [-NoZip]
#>
param([switch]$NoZip)
$ErrorActionPreference = 'Stop'
$root = Resolve-Path (Join-Path $PSScriptRoot '..')
$ver = (Select-String -Path (Join-Path $root 'src\version_guard.h') -Pattern 'GOH_COOP_VERSION "([^"]+)"').Matches[0].Groups[1].Value
$name = "goh_coop-$ver"
$stage = Join-Path $root "dist\$name"
if (Test-Path $stage) { Remove-Item $stage -Recurse -Force }
$payload = Join-Path $stage 'payload'
New-Item -ItemType Directory -Force (Join-Path $payload 'layout') | Out-Null
Copy-Item (Join-Path $root 'build\Release\goh_coop_setup.exe') $stage
Copy-Item (Join-Path $root 'build\Release\goh_coop.asi') $payload
Copy-Item (Join-Path $root 'mod_src\mod.info'), (Join-Path $root 'mod_src\main.pot') $payload
Copy-Item (Join-Path $root 'mod_src\layout\*.xml') (Join-Path $payload 'layout')
Copy-Item (Join-Path $PSScriptRoot 'package\README.txt') $stage
$pub = if (Test-Path (Join-Path $root 'public\LICENSE')) { Join-Path $root 'public' } else { $root }  # dev repo vs public repo
Copy-Item (Join-Path $pub 'THIRD_PARTY_NOTICES.txt'), (Join-Path $pub 'LICENSE') $stage
"$stage"
if ($NoZip) { return }
$zip = Join-Path $root "dist\$name.zip"
if (Test-Path $zip) { Remove-Item $zip }
Add-Type -AssemblyName System.IO.Compression, System.IO.Compression.FileSystem
# Entry names with forward slashes (the zip standard; backslashes confuse some unzippers).
$z = [IO.Compression.ZipFile]::Open($zip, [IO.Compression.ZipArchiveMode]::Create)
try {
  foreach ($f in Get-ChildItem $stage -Recurse -File) {
    $entry = "$name/" + $f.FullName.Substring($stage.Length + 1).Replace('\', '/')
    [IO.Compression.ZipFileExtensions]::CreateEntryFromFile($z, $f.FullName, $entry, [IO.Compression.CompressionLevel]::Optimal) | Out-Null
  }
} finally { $z.Dispose() }
$hash = (Get-FileHash $zip -Algorithm SHA256).Hash
[IO.File]::WriteAllText("$zip.sha256", "$hash  $name.zip`n")  # read by the installer's self-update
"$zip`nSHA-256 $hash"
