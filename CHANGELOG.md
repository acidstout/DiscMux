# Änderungen

## 1.0.0 – 2026-12-10

### Neu
- Das Fenster öffnet beim ersten Start zentriert und merkt sich danach Position, Größe
  und den maximierten Zustand (`HKCU\Software\DiscMux\Window`). Liegt die gespeicherte
  Position auf keinem Bildschirm mehr, erscheint es wieder zentriert.
- Regressionstest `tests\regress.ps1`: sichert einen Titel einer eigenen Disc/ISO und
  prüft Paketzahl, Abbruch bei Lesefehlern und das Überspringen defekter Sektoren.
  `.\build.ps1` baut dafür zusätzlich den Testbuild `build\fault\discmux_fault.exe`
  mit simulierten Lesefehlern (nicht Teil des Setups).

### Geändert
- Eigenes, schlankes FFmpeg 9.1 (`deps\build_ffmpeg.sh`) statt des kompletten MSYS2-FFmpeg:
  nur Datei-Eingabe, DVD-/Blu-ray-Datenströme, Spurerkennung, Matroska und LPCM→PCM;
  kein Netzwerk, keine Encoder, keine Fremdbibliotheken. Statt 112 DLLs (143 MB) werden
  26 DLLs (21 MB) ausgeliefert. Ergebnis auf DVD und Blu-ray geprüft: dieselben Spuren
  und Paketzahlen wie mit dem vollen FFmpeg.
- CSS-Erkennung neu: DiscMux fragt das Laufwerk nach dem Schutztyp und vergleicht rohe
  Sektoren der Film-Dateien mit den über libdvdcss gelesenen. Anzeige jetzt
  „CSS: ja – entschlüsselt (libdvdcss)“, „CSS: ja – NICHT entschlüsselt“ oder
  „CSS: keins“. Bei geschützten DVDs steht die Zeile auch im Sicherungsprotokoll.
- Defekte Sektoren (DVD): nach 10 000 unlesbaren Sektoren am Stück (≈ 20 MB) bricht
  die Sicherung ab, statt den Rest des Titels mit Nullen zu füllen.
- Setup: Bei einem Update startet das Setup den alten Deinstaller nur noch, wenn
  DiscMux unter `C:\Program Files` lag. In anderen Ordnern, in die auch normale
  Benutzer schreiben dürfen, löscht es die bekannten Dateien selbst, damit dort kein
  Programm mit Administratorrechten läuft.

### Behoben
- CSS-geschützte DVDs wurden als „CSS: keins“ angezeigt, obwohl libdvdcss sie
  entschlüsselte (libdvdread 7.1 gibt die Meldung nicht mehr aus, auf die DiscMux
  geachtet hatte).
- „Abbrechen“ und das Schließen des Fensters reagierten in einer defekten Stelle
  (mit „Defekte Sektoren überspringen“) erst nach Minuten bis Stunden; jetzt sofort.
  Danach steht „Abgebrochen“ im Protokoll statt „Lesefehler“.
- Blu-ray: Reichte ein Schaden bis zum Titelende, fehlte das Ende der Datei, und die
  Warnung „… MB übersprungen“ verschwieg es. Der fehlende Rest wird jetzt mitgezählt.
- DVD: Titel aus mehr als 32 Programmketten (z. B. eine Kette pro Kapitel) wurden ohne
  Warnung gekürzt gesichert.
- DVD: Angezeigte Dauer und Größe zählen eine mehrfach verwendete Programmkette nur
  noch einmal, wie die Sicherung.
- Schließen während des Einlesens fror das Fenster bis zu 30 Sekunden ein. Jetzt
  verschwindet es sofort, und DiscMux endet, sobald das Einlesen fertig ist.
- Ein sehr langer Zielordner konnte zu abgeschnittenen Dateinamen führen und so eine
  vorhandene Datei überschreiben. Jetzt erscheint eine Meldung.
- Blu-ray mit vielen defekten Stellen: Die Umrechnung der Paketpositionen wurde mit
  jeder übersprungenen Stelle langsamer.
- `discmux.exe` stürzt nicht mehr ab, wenn ein Kommandozeilen-Argument nicht
  umgewandelt werden kann.

## 0.1.0 – 2026-12-05

Erste Version.

- Kommandozeile `discmux.exe`: `info` (Titel, Spuren, Schutz) und `save` (Titel als MKV,
  ohne Neukodierung) für DVD und Blu-ray, aus Laufwerk, Ordner oder ISO.
- DVD: Zellen, Kapitel, Ton- und Untertitelspuren (VobSub mit Palette), LPCM → PCM,
  Entschlüsselung über libdvdcss.
- Blu-ray: doppelte Playlists zusammengefasst, Titel aus mehreren Clips, Kapitel,
  LPCM → PCM, Entschlüsselung über libaacs/libbdplus mit eigener `KEYDB.cfg`.
- Spurauswahl (`--tracks`), Mindestlänge (`--min`), defekte Sektoren überspringen
  (`--skip-errors`).
- Oberfläche `DiscMuxGUI.exe`: Disc einlesen, Titel und Spuren wählen, mehrere Titel
  nacheinander sichern, Fortschritt, Abbrechen; Deutsch/Englisch und hell/dunkel
  wählbar; Über-Dialog, Icon und Versionsinfo.
- NSIS-Setup mit Verknüpfungen auf dem Desktop und im Startmenü sowie Deinstaller.
