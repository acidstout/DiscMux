# Regressionstest gegen eine eigene Disc oder ISO (Discs gehören nicht ins Repo).
# Vorher .\build.ps1 ausführen. Beispiel:
#   .\tests\regress.ps1 -Source I:\ -Title 35 -Packets 116024 -FaultDvd 200000-200063
#   .\tests\regress.ps1 -Source H:\ -Title 1 -Packets 22943 -FaultBd 300-302
# Prüft:
#   1. normale Sicherung: Rückgabe 0 und genau -Packets Pakete
#   2. mit simulierten Lesefehlern ohne --skip-errors: Abbruch, keine Datei bleibt
#   3. mit simulierten Lesefehlern und --skip-errors: Rückgabe 0, Hinweis auf
#      übersprungene Sektoren/Blöcke
param(
    [Parameter(Mandatory)][string]$Source,
    [int]$Title = 0,
    [Parameter(Mandatory)][long]$Packets,
    [string]$FaultDvd,   # Sektoren erster-letzter
    [string]$FaultBd     # MB von-bis
)

$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot
$cli = Join-Path $root 'dist\discmux.exe'
$fault = Join-Path $root 'build\fault\discmux_fault.exe'
$out = Join-Path $env:TEMP "discmux_regress_$PID.mkv"
$failed = 0

function Invoke-Save([string]$exe, [string[]]$extra) {
    $a = @('save', '-y') + $extra
    if ($Title) { $a += '--title', "$Title" }
    $a += $Source, $out
    $text = & $exe @a 2>&1 | Out-String
    [pscustomobject]@{ Code = $LASTEXITCODE; Text = $text }
}

function Test-Case([string]$name, [bool]$ok, [string]$detail) {
    if ($ok) { Write-Host "OK    $name" -ForegroundColor Green }
    else { Write-Host "FEHLER $name  $detail" -ForegroundColor Red; $script:failed++ }
}

try {
    $r = Invoke-Save $cli @()
    $n = if ($r.Text -match 'Fertig: (\d+) Pakete') { [long]$matches[1] } else { -1 }
    Test-Case 'normale Sicherung' ($r.Code -eq 0 -and $n -eq $Packets) "Rückgabe $($r.Code), $n statt $Packets Pakete"

    if ($FaultDvd -or $FaultBd) {
        if (-not (Test-Path $fault)) { throw "$fault fehlt – erst .\build.ps1 ausführen" }
        $env:DM_FAULT_DVD = $FaultDvd
        $env:DM_FAULT_BD = $FaultBd

        Remove-Item $out -ErrorAction SilentlyContinue
        $r = Invoke-Save $fault @()
        Test-Case 'Lesefehler bricht ab' ($r.Code -ne 0 -and $r.Text -match 'Lesefehler' -and -not (Test-Path $out)) "Rückgabe $($r.Code), Datei bleibt: $(Test-Path $out)"

        $r = Invoke-Save $fault @('--skip-errors')
        Test-Case 'Lesefehler übersprungen' ($r.Code -eq 0 -and $r.Text -match 'übersprungen') "Rückgabe $($r.Code)"
    }
}
finally {
    Remove-Item Env:DM_FAULT_DVD, Env:DM_FAULT_BD -ErrorAction SilentlyContinue
    Remove-Item $out -ErrorAction SilentlyContinue
}
if ($failed) { Write-Host "$failed Test(s) fehlgeschlagen" -ForegroundColor Red; exit 1 }
Write-Host 'Alle Tests bestanden' -ForegroundColor Green
