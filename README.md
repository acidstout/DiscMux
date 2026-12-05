# DiscMux

Freies Programm für Windows, das DVDs und Blu-rays als MKV sichert – mit Oberfläche
(`DiscMuxGUI.exe`) und als Kommandozeilenprogramm (`discmux.exe`).
Copyright © 2026 Rekow IT. Lizenz: GPL-3.0-or-later.

## Aufbau

| Schicht | Bibliothek | Lizenz |
|---|---|---|
| Blu-ray lesen (Playlists, Clips, Streams) | libbluray | LGPL-2.1+ |
| DVD lesen (IFO, VOB) | libdvdread / libdvdnav | GPL-2+ |
| Zerlegen und MKV schreiben | ffmpeg (libavformat/libavcodec) | LGPL-2.1+ |
| Entschlüsseln (optional, zur Laufzeit) | libaacs, libbdplus, libdvdcss | LGPL-2.1+ / GPL-2+ |

DiscMux selbst enthält **keinen** Entschlüsselungscode und **keine** Schlüssel.
libbluray und libdvdread laden `libaacs.dll`, `libbdplus.dll` und `libdvdcss-2.dll`
beim Start nach, wenn sie neben der exe liegen. Fehlen sie, lassen sich nur
unverschlüsselte Discs lesen.

Für AACS braucht libaacs eine Schlüsseldatei `KEYDB.cfg`, die der Benutzer selbst
beschafft. Gesucht wird sie unter `%APPDATA%\aacs\KEYDB.cfg`.

## Rechtliches

Das Umgehen von Kopierschutz ist je nach Land erlaubt oder verboten
(z. B. CH: erlaubt für rechtmäßige Privatkopie, URG Art. 39a Abs. 4;
DE: verboten, § 95a UrhG; US: verboten, DMCA § 1201).
Jeder Benutzer ist selbst dafür verantwortlich, sein lokales Recht einzuhalten.

## Bauen

Voraussetzung: MSYS2 unter `C:\msys64` mit den UCRT64-Paketen
`gcc pkgconf libbluray libdvdread libdvdnav ntldd nasm` und `make` (MSYS)
(optional zur Laufzeit: `libaacs libbdplus libdvdcss`).

FFmpeg kommt nicht von MSYS2 (dort mit allen Bibliotheken, ~110 DLLs), sondern wird
schlank selbst gebaut: nur Datei-Eingabe, MPEG-PS/TS lesen, Spuren erkennen, Matroska
schreiben, LPCM→PCM; kein Netzwerk, keine externen Bibliotheken (LGPL-Build).
Dazu gehört `deps\ffmpeg-9.1.tar.xz` (von https://ffmpeg.org/releases/, Signatur mit
dem FFmpeg-Release-Schlüssel `FCF9 86EA 15E6 E293 A564 4F10 B432 2F04 D676 58D8` prüfen).
`.\build.ps1` baut es beim ersten Mal nach `deps\ffmpeg` (`deps\build_ffmpeg.sh`,
Protokoll `deps\build.log`, ein paar Minuten); `.\build.ps1 -FFmpeg` baut es neu.

```powershell
.\build.ps1
```

Ergebnis: `dist\discmux.exe` und `dist\DiscMuxGUI.exe` mit den benötigten DLLs daneben
(26 DLLs, ~21 MB). Wer das Setup weitergibt, muss die FFmpeg-Quellen samt
`deps\build_ffmpeg.sh` mit anbieten (LGPL/GPL).

`res\` enthält Icon, Manifest und Versionsressourcen (`version.rc`, Version und Copyright aus
`src\version.h`). Das Icon `res\discmux.ico` erzeugt `python res\make_icon.py` (Pillow) neu.

### Setup (NSIS 3)

Nach `.\build.ps1`:

```powershell
& "C:\Program Files (x86)\NSIS\makensis.exe" installer\DiscMux.nsi
```

Ergebnis: `setup\DiscMux-<Version>-Setup.exe` (Version aus `dist\DiscMuxGUI.exe`).
Das Setup installiert alles aus `dist\` plus `COPYING.txt` nach `C:\Program Files\DiscMux`
(nur 64-Bit, Adminrechte), legt wahlweise Verknüpfungen auf dem Desktop und im Startmenü an
(beide vorausgewählt) und trägt sich unter „Apps & Features“ ein. Sprache Deutsch/Englisch
nach Windows. Ein älteres DiscMux wird vorher still deinstalliert. Der Deinstaller löscht
genau die installierten Dateien (Liste erzeugt `installer\gen_uninst.ps1` beim Bauen nach
`build\uninst_files.nsh`); die Einstellungen unter `HKCU\Software\DiscMux` bleiben erhalten.

## Oberfläche

`DiscMuxGUI.exe`: Quelle wählen (optisches Laufwerk, Ordner mit `VIDEO_TS`/`BDMV` oder
ISO), „Einlesen“. Die Titelliste zeigt Dauer, Kapitel, Größe, Video und Spuren; der
Haupttitel ist vorgewählt. Ein Klick auf einen Titel zeigt seine Spuren – Ton und
Untertitel lassen sich je Titel ab- und anwählen (Video bleibt immer dabei). „Sichern“
schreibt jeden angehakten Titel als `<Discname>_titleNN.mkv` in den Zielordner; vorhandene
Dateien werden nie überschrieben (` (2)` wird angehängt). Fortschritt, Abbrechen und ein
Protokoll laufen mit. Legt man eine Disc in das gewählte Laufwerk, wird sie eingelesen.
„Defekte Sektoren überspringen“ sichert trotz Lesefehlern weiter (siehe unten).
„Einstellungen ▾“ wählt Sprache (wie Windows / Deutsch / English) und Darstellung
(wie Windows / hell / dunkel); beides wirkt sofort. „Über…“ zeigt Version und Copyright.
Zielordner, Mindestlänge, diese Einstellungen sowie Fensterposition und -größe werden unter
`HKCU\Software\DiscMux` gemerkt (beim ersten Start erscheint das Fenster zentriert).

## Benutzung (Kommandozeile)

```
discmux info [--min S] [-v] <Laufwerk|Ordner|ISO>
discmux save [--title N | --playlist N] [--tracks a,b,..] [--skip-errors] [--min S] [-v] [-y] <Laufwerk|Ordner|ISO> <Ziel.mkv>
```

`info` listet die Titel ohne Duplikate (gleiche Clips und Bereiche; behalten wird die
Playlist mit den meisten Kapiteln) und markiert den Haupttitel (längster Titel).
Bei entschlüsselbaren Discs liest es zur Kontrolle einen Block und prüft das TS-Sync-Byte.

`save` sichert ohne Neukodierung: Video, alle Tonspuren und Untertitel (PGS bzw.
VobSub) mit Sprachen, Spurnamen (z. B. „DTS-HD MA 5.1“) und Kapiteln. Ohne Angabe wird
der längste Titel gesichert; `--title` nimmt die Nummer aus `info`, `--playlist` (nur
Blu-ray) die MPLS-Nummer. Eine ISO wird zuerst als Blu-ray, dann als DVD versucht.
Blu-ray-LPCM wird verlustfrei in PCM umgewandelt. Bei TrueHD wird der eingebettete
AC3-Kern weggelassen. Abgebrochene Sicherungen werden gelöscht.

`info -v` nummeriert die Spuren jedes Titels (Video, Ton, Untertitel); `--tracks 2,4`
sichert nur diese Ton-/Untertitelspuren (Video immer).

### Defekte Sektoren

Standardmäßig bricht ein Lesefehler die Sicherung ab (die halbe Datei wird gelöscht).
Mit `--skip-errors` bzw. der Option in der Oberfläche geht es weiter; die Datei hat an
den Stellen kurze Bild-/Tonfehler, Zeitachse und Kapitel bleiben richtig. Das Protokoll
nennt jede Stelle und am Ende die Gesamtmenge.

- DVD: Ein fehlgeschlagener Block wird Sektor für Sektor neu gelesen; unlesbare Sektoren
  werden durch Nullen ersetzt (die Byte-Positionen und damit die Zellzuordnung bleiben
  erhalten, der Demuxer setzt am nächsten Pack wieder auf). Nach 32 schlechten Sektoren
  am Stück wird in 16er-Schritten weitergelesen, damit lange Kratzer nicht ewig dauern.
  Nach 10 000 schlechten Sektoren am Stück (≈ 20 MB) wird abgebrochen.
- Blu-ray: libbluray meldet eine defekte 6144-Byte-Einheit entweder mit −1 aus `bd_read`
  oder überspringt sie selbst mit `BD_EVENT_READ_ERROR`; beides wird erkannt. Nach −1
  springt DiscMux per `bd_seek` vorwärts – das landet auf dem nächsten Einstiegspunkt
  (I-Frame), es fehlt also meist etwas mehr als der defekte Bereich. Die Positionen der
  Pakete werden um die übersprungenen Bytes korrigiert (Clip-Zuordnung), Pakete mit
  rückläufiger Zeit verworfen. Nach 1000 Fehlern in Folge wird abgebrochen. Reicht der
  Schaden bis zum Titelende, zählt der fehlende Rest zur Warnung am Ende.
- „Abbrechen“ wirkt auch mitten in einer defekten Stelle (geprüft bei jedem Leseversuch).
- Getestet mit simulierten Fehlern (Testbuild `build\fault\discmux_fault.exe`, Umgebungsvariablen
  `DM_FAULT_DVD=erster-letzter` Sektor bzw. `DM_FAULT_BD=von-bis` MB); der Fall
  `BD_EVENT_READ_ERROR` ließ sich ohne beschädigte Disc nicht nachstellen.

### Regressionstest

`.\build.ps1` baut auch `build\fault\discmux_fault.exe`. `tests\regress.ps1` sichert einen Titel
einer eigenen Disc/ISO und prüft Paketzahl, Abbruch bei Lesefehlern und Überspringen:

```powershell
.\tests\regress.ps1 -Source "D:\Downloads\Pixar Short Film Collection Vol. 1.iso" -Title 35 -Packets 116024 -FaultDvd 50000-50063
.\tests\regress.ps1 -Source H:\ -Title 1 -Packets 22943 -FaultBd 100-102   # BD "HEADLESS"
```

Discs/ISOs gehören nicht ins Repo; die erwartete Paketzahl stammt aus einem früheren,
geprüften Lauf.

### Wie es funktioniert (Blu-ray)

libbluray liefert den entschlüsselten M2TS-Datenstrom der Playlist über `bd_read`;
er wird ffmpeg als eigener `AVIOContext` übergeben (Demuxer `mpegts`, Muxer
`matroska`, Stream-Copy). Titel aus mehreren Clips: Jeder Clip hat eine eigene
Zeitbasis. Über die Byte-Position eines Pakets (`pkt_count × 192` je Clip) wird der
Clip bestimmt und der Zeitstempel in Playlist-Zeit umgerechnet
(`pts − in_time + start_time`, modulo 2³³). Kapitel liegen in derselben Zeitachse.

### Wie es funktioniert (DVD)

libdvdread liest die Zellen der Programmketten (PGCs) des Titels aus den VOBs
(entschlüsselt durch libdvdcss, falls vorhanden); ffmpeg zerlegt den Datenstrom als
MPEG-PS (Demuxer `mpeg`) und schreibt Matroska mit Stream-Copy. Verzahnte Zellen
(Blickwinkel, Seamless Branching) werden über die NAV-Pakete der Reihe nach gelesen.

- Zeitachse: Jede Zelle kann eine eigene Uhr haben. Das NAV-Paket jeder VOBU nennt
  Start- und Endzeit; daraus ergibt sich die genaue Dauer jeder Zelle, und jedes Paket
  wird über seine Byte-Position seiner Zelle zugeordnet. Ton am Zellende liegt oft schon
  in den Bytes der nächsten Zelle: Passt der Zeitstempel nicht zur Zelle, entscheidet er
  zwischen den Nachbarn. Von ffmpeg zusammengesetzte Pakete haben keine Position; schließen
  sie nahtlos an das vorige Paket ihrer Spur an, bleiben sie in dessen Zelle (Nachbarzellen
  können sich überlappende Uhrbereiche haben).
- Die Bildrate kommt aus dem MPEG-2-Sequence-Header (25 bzw. 30000/1001). Bei NTSC mit
  Pulldown (Film mit Wiederholungsfeldern) bleiben die Bildabstände 33/50 ms erhalten.
  `ffmpeg … -f null -` meldet dabei „non monotonically increasing dts“, weil es auf ein
  29,97-Raster rundet; mit `-fps_mode passthrough -enc_time_base:v 1:1000` ist es still.
- Kapitel (PTTs) beginnen an der Einstiegszelle ihres Programms, mit derselben
  gemessenen Zeitachse.
- MPEG-2-Bilder ohne PTS (auf DVDs üblich): ein B-Bild wird bei seiner DTS gezeigt,
  ein Referenzbild bei der DTS des nächsten Referenzbilds.
- Tonspuren in der Reihenfolge der DVD mit Sprache und Spurnamen (z. B. „AC3 5.1“,
  Kommentar/Audiodeskription markiert); DVD-LPCM wird verlustfrei zu PCM.
- VobSub-Untertitel werden aus dem IFO angelegt (Palette, Bildgröße), auch wenn sie
  erst spät im Film auftauchen; erzwungene Untertitel sind markiert.

## Bekannte Grenzen

- Nur Winkel 1 bei Mehrwinkel-Titeln; keine Secondary-Audio-/PiP-Spuren.
- Spuren, die erst mitten im Titel auftauchen, werden ausgelassen.
- Am Titelende kann ffmpeg beim Dekodieren eine DTS-Warnung ausgeben, wenn die
  letzten Bilder auf der Disc selbst so liegen (geprüft: identisch beim direkten
  Lesen über ffmpegs `bluray:`).

## Phasen

- **Phase 0**: Build-Gerüst, `discmux info` (Bibliotheken, Disc-Status, Titelliste).
- **Phase 1**: DVD-Titel als MKV sichern (Zellen, NAV-Zeitachse, Kapitel, VobSub, LPCM).
- **Phase 2**: Blu-ray-Titel als MKV sichern (Playlists, Duplikate, Kapitel, Spurnamen).
- **Phase 3**: Win32-Oberfläche (Titel- und Spurwahl, mehrere Titel, Fortschritt, Abbrechen,
  DE/EN, Dunkelmodus); `--tracks` für die Kommandozeile.
- Danach: Einstellungen (Sprache, Darstellung), Über-Dialog, Icon, Versionsressourcen,
  defekte Sektoren überspringen (`--skip-errors`).
