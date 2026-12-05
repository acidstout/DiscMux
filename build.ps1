# Baut dist\discmux.exe mit MSYS2 UCRT64 und kopiert die benötigten DLLs daneben.
#   .\build.ps1             mit Entschlüsselungs-DLLs (libaacs, libbdplus, libdvdcss)
#   .\build.ps1 -NoDecrypt  ohne sie (sauberes Paket)
#   .\build.ps1 -FFmpeg    das schlanke FFmpeg in deps\ffmpeg neu bauen
# FFmpeg kommt nicht von MSYS2 (dort mit allem, ~110 DLLs), sondern aus
# deps\build_ffmpeg.sh: nur die Teile, die DiscMux braucht.
param([switch]$NoDecrypt, [switch]$Debug, [switch]$FFmpeg)

$ErrorActionPreference = 'Stop'
Set-Location $PSScriptRoot

$msys = 'C:\msys64'
$ucrt = "$msys\ucrt64"
$env:PATH = "$ucrt\bin;$msys\usr\bin;$env:PATH"
$ff = "$PSScriptRoot\deps\ffmpeg"
if ($FFmpeg -or -not (Test-Path "$ff\lib\pkgconfig\libavformat.pc")) {
    if (-not (Test-Path deps\ffmpeg-*.tar.xz)) {
        throw 'deps\ffmpeg-9.1.tar.xz fehlt (von https://ffmpeg.org/releases/ laden, Signatur prüfen)'
    }
    $env:MSYSTEM = 'UCRT64'
    $env:CHERE_INVOKING = '1'
    Write-Host 'Baue FFmpeg (deps\build.log) ...'
    & bash -lc 'deps/build_ffmpeg.sh > deps/build.log 2>&1'
    if ($LASTEXITCODE) { throw 'FFmpeg-Build fehlgeschlagen (deps\build.log)' }
}
$env:PATH = "$ff\bin;$env:PATH"
$env:PKG_CONFIG_PATH = "$ff\lib\pkgconfig;$ucrt\lib\pkgconfig"

$pkgs = 'libbluray', 'dvdread', 'libavformat', 'libavcodec', 'libavutil'
$pc = (& pkg-config --cflags --libs @pkgs) -split '\s+' | Where-Object { $_ }
if ($LASTEXITCODE) { throw 'pkg-config fehlgeschlagen' }

$opt = if ($Debug) { '-O0', '-g' } else { '-O2', '-s' }
$warn = '-Wall', '-Wextra', '-Wpedantic', '-Werror', '-Wno-error=deprecated-declarations'

New-Item -ItemType Directory -Force dist | Out-Null
Remove-Item dist\*.dll -ErrorAction SilentlyContinue

# core (src\ without main.c) goes into both programs
$core = Get-ChildItem src\*.c | Where-Object Name -ne 'main.c' | ForEach-Object { $_.FullName }
New-Item -ItemType Directory -Force build | Out-Null
& windres -c 65001 -I res -I src -o build\cli_res.o res\cli.rc
if ($LASTEXITCODE) { throw 'windres fehlgeschlagen (cli)' }
& gcc -std=c17 -municode @opt @warn -Isrc -o dist\discmux.exe src\main.c @core build\cli_res.o @pc
if ($LASTEXITCODE) { throw 'Kompilieren fehlgeschlagen (discmux)' }
# test build with simulated read errors (tests\regress.ps1); not part of dist.
# It gets its own folder with the DLLs (copied below): libbluray looks for
# libaacs.dll next to the exe.
New-Item -ItemType Directory -Force build\fault | Out-Null
& gcc -std=c17 -municode @opt @warn -DDM_FAULT -Isrc -o build\fault\discmux_fault.exe src\main.c @core build\cli_res.o @pc
if ($LASTEXITCODE) { throw 'Kompilieren fehlgeschlagen (discmux_fault)' }

if (Test-Path gui\gui.c) {
    & windres -c 65001 -I res -I src -o build\gui_res.o res\gui.rc
    if ($LASTEXITCODE) { throw 'windres fehlgeschlagen' }
    $gui = Get-ChildItem gui\*.c | ForEach-Object { $_.FullName }
    # theme.c casts GetProcAddress results: no -Wpedantic here
    $guiwarn = $warn | Where-Object { $_ -ne '-Wpedantic' }
    & gcc -std=c17 -municode -mwindows @opt @guiwarn -Isrc -Igui -o dist\DiscMuxGUI.exe @gui @core build\gui_res.o @pc `
        -lcomctl32 -lcomdlg32 -lshell32 -lole32 -luxtheme -ldwmapi -ladvapi32 -luuid
    if ($LASTEXITCODE) { throw 'Kompilieren fehlgeschlagen (GUI)' }
}

# Copies the DLLs a program needs, following imports by name: deps\ffmpeg\bin
# wins over ucrt64\bin (ntldd -R would resolve from its own folder, i.e. the
# full MSYS2 FFmpeg); names found in neither are system DLLs.
function Copy-Deps([string]$file) {
    $todo = [System.Collections.Generic.Queue[string]]::new()
    $todo.Enqueue($file)
    while ($todo.Count) {
        $f = $todo.Dequeue()
        foreach ($line in & ntldd $f) {
            if ($line -notmatch '^\s*(\S+\.dll)\s+=>') { continue }
            $name = $matches[1]
            if (Test-Path "dist\$name") { continue }
            $src = @("$ff\bin\$name", "$ucrt\bin\$name") | Where-Object { Test-Path $_ } | Select-Object -First 1
            if (-not $src) { continue }
            Copy-Item $src dist\ -Force
            $todo.Enqueue($src)
        }
    }
}

Copy-Deps dist\discmux.exe
if (Test-Path dist\DiscMuxGUI.exe) { Copy-Deps dist\DiscMuxGUI.exe }

# libbluray loads these at runtime under the unversioned names libaacs.dll /
# libbdplus.dll. Note: MSYS2's libdvdread links libdvdcss-2.dll directly, so
# that one always arrives through Copy-Deps; -NoDecrypt only covers Blu-ray.
if (-not $NoDecrypt) {
    foreach ($d in @{ src = 'libaacs-0.dll'; dst = 'libaacs.dll' },
                   @{ src = 'libbdplus-0.dll'; dst = 'libbdplus.dll' }) {
        $p = "$ucrt\bin\$($d.src)"
        if (Test-Path $p) { Copy-Item $p "dist\$($d.dst)" -Force; Copy-Deps $p }
        else { Write-Warning "$($d.src) nicht gefunden" }
    }
}

Remove-Item build\fault\*.dll -ErrorAction SilentlyContinue
Copy-Item dist\*.dll build\fault\

$n = (Get-ChildItem dist\*.dll).Count
Write-Host "OK: dist\discmux.exe$(if (Test-Path dist\DiscMuxGUI.exe) { ' + DiscMuxGUI.exe' }) + $n DLLs"
