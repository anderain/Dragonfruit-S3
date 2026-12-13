#requires -Version 5
<#
.SYNOPSIS
  Fetch the M5GFX 0.3.1 component used by the PaperS3 display backend.

.DESCRIPTION
  M5GFX is a ~50 MB vendored dependency and is intentionally gitignored. Run this
  once after cloning, before ./build.ps1:

    ./tools/fetch_m5gfx.ps1

  The component is unpacked into src/components/M5GFX (ESP-IDF picks it up via
  EXTRA_COMPONENT_DIRS in the top-level CMakeLists.txt).
#>
[CmdletBinding()]
param()

$ErrorActionPreference = 'Stop'
Set-Location -Path (Join-Path $PSScriptRoot '..')

$url = 'https://components-file.espressif.com/components/m5stack/m5gfx/0.3.1/m5stack__m5gfx-v0.3.1.zip'
$zip = 'src/components/M5GFX-0.3.1.zip'
$dst = 'src/components/M5GFX'

if (Test-Path $dst) {
    Write-Host "M5GFX already present: $dst" -ForegroundColor Green
    exit 0
}

Write-Host "==> Downloading M5GFX 0.3.1" -ForegroundColor Cyan
Invoke-WebRequest -Uri $url -OutFile $zip -UseBasicParsing

Write-Host "==> Unpacking to $dst" -ForegroundColor Cyan
New-Item -ItemType Directory -Force $dst | Out-Null
Expand-Archive -Path $zip -DestinationPath $dst -Force
Remove-Item $zip -Force

Write-Host "M5GFX ready." -ForegroundColor Green
