# Installs or updates moondling/diatweaks from its newest GitHub release:
#   irm https://github.com/moondling/diatweaks/releases/latest/download/install.ps1 | iex
$ErrorActionPreference = 'Stop'
$ProgressPreference = 'SilentlyContinue'
if (-not (Get-AppxPackage TheBrowserCompany.Dia)) {
    Write-Host "Dia isn't installed. Get it from https://www.diabrowser.com first."
    return
}
$tmp = Join-Path ([IO.Path]::GetTempPath()) ("diatweaks-" + [guid]::NewGuid().ToString('N'))
New-Item -ItemType Directory $tmp | Out-Null
try {
    Write-Host 'Downloading diatweaks...'
    Invoke-WebRequest 'https://github.com/moondling/diatweaks/releases/latest/download/WinDiaTweaks.zip' -OutFile "$tmp\WinDiaTweaks.zip" -UseBasicParsing
    Expand-Archive "$tmp\WinDiaTweaks.zip" "$tmp\files"
    & "$tmp\files\diatweaks.exe" install
    if ($LASTEXITCODE) { throw "diatweaks didn't install (exit code $LASTEXITCODE)." }
} finally {
    Remove-Item -Recurse -Force $tmp -ErrorAction SilentlyContinue
}
