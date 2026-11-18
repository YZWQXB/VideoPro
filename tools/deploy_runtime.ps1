# ---------------------------------------------------------------------------
# Runtime DLL deployment helper (invoked by qmake QMAKE_POST_LINK).
# Copies every *.dll from the given source folders next to the built exe.
# Kept pure ASCII on purpose: PowerShell 5.1 parses non-BOM files as ANSI,
# so Chinese comments here would corrupt the script.
#
# Usage:
#   powershell -NoProfile -ExecutionPolicy Bypass -File deploy_runtime.ps1
#       -Dest "debug/" -Dir1 "E:\path\ffmpeg\bin" -Dir2 "E:\path\opencv\bin"
#
# NOTE: separate -DirN parameters are used on purpose. When invoked through
# -File, "a,b" is NOT split into an array, so a single comma-separated
# argument would be treated as one bogus folder name.
# ---------------------------------------------------------------------------
param(
    [Parameter(Mandatory = $true)][string]$Dest,
    [string]$Dir1 = '',
    [string]$Dir2 = '',
    [string]$Dir3 = ''
)

$ErrorActionPreference = 'Continue'

if (-not (Test-Path -LiteralPath $Dest)) {
    try {
        New-Item -ItemType Directory -Path $Dest -Force | Out-Null
    } catch {
        Write-Host "[deploy] cannot create destination: $Dest"
        exit 0
    }
}

$destPath = (Resolve-Path -LiteralPath $Dest).Path
$srcDirs = @($Dir1, $Dir2, $Dir3) | Where-Object { -not [string]::IsNullOrWhiteSpace($_) }

foreach ($dir in $srcDirs) {
    if (-not (Test-Path -LiteralPath $dir)) {
        Write-Host "[deploy] skip missing folder: $dir"
        continue
    }

    $files = Get-ChildItem -LiteralPath $dir -Filter '*.dll' -File -ErrorAction SilentlyContinue
    $copied = 0
    foreach ($f in $files) {
        try {
            Copy-Item -LiteralPath $f.FullName -Destination (Join-Path $destPath $f.Name) -Force
            $copied++
        } catch {
            Write-Host "[deploy] failed: $($f.Name) - $($_.Exception.Message)"
        }
    }
    Write-Host "[deploy] $copied/$($files.Count) dll(s) -> $destPath"
}

exit 0
