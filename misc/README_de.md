# RAMmler

![RAMmler Logo](RAMmler_logo.png)

RAM-Bandbreiten- und Latenz-Benchmark für Linux und Windows, im Stil von
AIDA64: Sequential- und Random-Bandbreite (Read/Write/Copy) über einen
Größenbereich von 16 KiB bis 4 GiB, eine Latenz-Kurve per Pointer-Chasing,
sowie eine nach Cache-Ebene (L1/L2/L3/DRAM) aufgeschlüsselte Zusammenfassung.
Alle Bandbreitentests laufen standardmäßig Multi-Threaded über alle
logischen Kerne.

Cache-Größen werden zur Laufzeit automatisch erkannt (nicht hartkodiert) -
das Tool liefert also auf unterschiedlicher Hardware sinnvolle Messpunkte,
egal ob z.B. 32 KiB oder 48 KiB L1-Cache, 8 oder 24 Kerne.

## Build

### Linux
```bash
make                  # entspricht: gcc -O3 -march=native -Wall -Wextra -o RAMmler RAMmler.c -lm -lpthread
```

### Windows (Cross-Compile via MinGW)
```bash
make windows          # entspricht: windres assets/RAMmler.rc -O coff -o RAMmler_res.o
                       #             x86_64-w64-mingw32-gcc -O3 -Wall -Wextra -static \
                       #               -o RAMmler.exe RAMmler.c RAMmler_res.o -lm -lpthread -ladvapi32
```
`-march=native` wird beim Windows-Build bewusst **nicht** gesetzt: Da hier
für eine andere Maschine cross-kompiliert wird, würde `-march=native` die
Fähigkeiten der Build-Maschine einbacken statt die des Ziel-Rechners - bei
abweichender CPU (z.B. ein Kollege mit anderem Prozessor) droht sonst ein
Illegal-Instruction-Crash. Wer nativ unter Windows selbst kompiliert (z.B.
über MSYS2/MinGW-w64 direkt auf der Zielmaschine), kann `-march=native`
gefahrlos ergänzen.

Die `.exe` bekommt dabei automatisch das RAMmler-Logo als Programm-Icon
(Taskleiste, Explorer, Alt-Tab) - dafür sorgen zwei zusätzliche Dateien im
`assets`-Unterordner: `RAMmler.ico` (Multi-Resolution-Icon, 16/32/48/256 px)
und `RAMmler.rc` (Windows-Ressourcendatei, verweist nur auf die `.ico`;
`windres` löst diesen Verweis relativ zur `.rc`-Datei auf, der Ordnername
selbst ist also frei wählbar). `windres` (Teil jeder MinGW-Installation,
kein Extra-Paket nötig) kompiliert die `.rc` zu einer `.o`, die mit ins
Executable gelinkt wird - der Linux-Build bleibt davon komplett unberührt,
da `windres`/`RAMmler.rc` nur im `windows`-Target auftauchen. Wer die
`.exe` ohne die Makefile-Automatik von Hand baut:
```bash
x86_64-w64-mingw32-windres assets/RAMmler.rc -O coff -o RAMmler_res.o
x86_64-w64-mingw32-gcc -O3 -Wall -Wextra -static \
    -o RAMmler.exe RAMmler.c RAMmler_res.o -lm -lpthread -ladvapi32
```

Weitere Targets:
```bash
make debug            # -O0 -g Debug-Build
make clean             # Aufräumen (RAMmler, RAMmler.exe, RAMmler_res.o)
```

## Verwendung

```bash
./RAMmler                  # interaktives Menue, max. 4096 MiB Puffer, alle Kerne
./RAMmler 2048              # max. 2 GiB Puffer (z.B. bei wenig freiem RAM)
./RAMmler -fast             # schneller Durchlauf, 0.5s statt 1.5s pro Test
./RAMmler -fast 1024        # beides kombiniert
./RAMmler -y                # Menue ueberspringen, direkt starten (fuer Skripte)
./RAMmler -s rnd            # Test-Set vorwaehlen (all/seq/rnd/lat), Menue erscheint trotzdem
./RAMmler -y -s rnd         # vollautomatischer Random-Only-Lauf ohne Interaktion
./RAMmler -t 1              # single-threaded (Vergleich/Referenz)
./RAMmler -t 8              # feste Thread-Anzahl statt Auto-Erkennung
```

Unter Windows entsprechend `RAMmler.exe` statt `./RAMmler` - auch per
Doppelklick startbar.

Nach der System-Info-Ausgabe erscheint ein zahlengesteuertes Menue (Vorbild:
das eigene Schwesterprojekt RAMpage im gleichen Stil), über das sich
der Testumfang wählen lässt:

```
  Actual Testsettings
  +- Test Set    All Tests
  +- Time/Test   1.5s
  `- Sections    Sequential + Random + Latency

  Test Sets
  --------------------------------------------------------------------------
  [1] All Tests         Sequential + Random bandwidth + latency curve
  [2] Sequential Only   Sequential read/write/copy bandwidth
  [3] Random Only       Random read/write/copy bandwidth
  [4] Latency Only      Pointer-chasing latency curve

  Tools
  --------------------------------------------------------------------------
  [8] Advanced Settings    Command-line flags & performance tips

  Control
  --------------------------------------------------------------------------
  [0] Start Test
  [9] Exit

  Selection:
```

`[1]`-`[4]` wechseln das Test-Set (aktuelle Auswahl wird grün hervorgehoben
und im `Actual Testsettings`-Block oben gespiegelt), `[8]` zeigt eine eigene
Ansicht mit allen Kommandozeilen-Flags und dem Performance-Tipp (Enter
kehrt zurück ins Menü), `[0]` startet den gewählten Testlauf, `[9]` beendet
das Programm ohne zu testen. Für automatisierte/skriptgesteuerte Läufe
überspringt `-y`/`--yes` das Menü komplett und startet direkt mit dem per
`-s`/`--set` vorgewählten (oder per Default: `all`) Test-Set. Unter Windows
bleibt das Konsolenfenster nach Programmende zusätzlich offen ("Press any
key to exit...") - sonst würde es bei Doppelklick-Start sofort wieder
verschwinden, bevor das Ergebnis lesbar wäre.

`[6]` (verfügbare Tests auflisten) und `[7]` (Einstellungen editieren) sind
aktuell nicht belegt - die Nummern sind für künftige Erweiterungen
reserviert.

Im **Latency Only**-Modus wird kein Bandbreitenpuffer alloziert (der
Modus braucht ihn nicht) - das macht ihn auch auf Systemen mit wenig
freiem RAM nutzbar, wo der reguläre Doppelpuffer (Default: 2x 4 GiB)
sonst fehlschlagen würde.

Für aussagekräftigere Werte (weniger Jitter durch Scheduler/Turbo-Boost):
```bash
sudo taskset -c 0 ./RAMmler -t 1  # an einen festen Kern binden (Linux, root)
```

## Multi-Threading

Bandbreitentests (Sequential + Random) laufen standardmäßig über alle
automatisch erkannten logischen Kerne - der Puffer wird pro Test in N
disjunkte Chunks aufgeteilt, jeder Thread misst sein eigenes Stück, die
Ergebnisse werden aufsummiert (gleiche Methode wie Intel MLC/AIDA64 für
Multi-Thread-Bandbreite). Das gilt für alle Cache-Ebenen inkl. L1/L2 -
auch wenn L1/L2 pro-Kern-private Ressourcen sind, ist "N Kerne liefern
gleichzeitig L1/L2-residenten Durchsatz" ein eigenständiges, valides
Maß (nur ein anderes als "Durchsatz eines einzelnen Kerns").

Mit `-t 1` lässt sich das alte Single-Core-Verhalten erzwingen, z.B. zum
Vergleich. Die Latenz-Kurve bleibt immer single-threaded, da sie bewusst
unbelastete Zugriffslatenz misst ("Loaded Latency" wäre eine andere,
hier nicht abgebildete Metrik).

## Was gemessen wird

- **Sequentielle Bandbreite** (`memcpy`/`memset`-artige Zugriffsmuster):
  Read, Write, Copy über 21 Testgrößen von 16 KiB bis 4 GiB (inkl. 48 KiB
  als häufige L1-Obergrenze und 96 MiB als typische große-L3-Größe).
  Ergebnis ist jeweils der Median mehrerer Einzelläufe (9 bei ≤4 MiB,
  5 bei ≤256 MiB, 3 darüber), um Cache-Aufwärmeffekte und
  Turbo-Boost-Ramp-Ausreißer herauszufiltern.
- **Random-Bandbreite** (64-Byte-granulare Zugriffe, Cache-Line-Größe):
  32 unabhängige xorshift64-Streams mit getrennten Akkumulatoren laufen
  parallel, um echte Speicher-Bandbreite statt reiner Zugriffslatenz zu
  messen (eine einzelne serielle Zugriffskette würde nur Latenz zeigen).
- **Latenz-Kurve** (Pointer-Chasing): eine zufällig verkettete Liste wird
  Schritt für Schritt durchlaufen, über 28 Größen von 16 KiB bis 4 GiB -
  macht sichtbar, wo L1 endet, wo L2/L3 beginnen und wo der Sprung in den
  DRAM-Bereich passiert. Immer single-threaded.
- **Zusammenfassung**: pro Cache-Ebene (L1/L2/L3/DRAM) wird die *größte*
  gemessene Testgröße dieser Ebene gezeigt, nicht der Peak-Wert - die
  kleinste Größe einer Ebene ist am stärksten vom Cache-Spillover der
  darunterliegenden Ebene verfälscht. Der DRAM-Wert ist ein dedizierter
  Messpunkt bei der 8-fachen L3-Größe, damit CPUs mit unterschiedlich
  großem L3 (z.B. 96 MiB vs. 16 MiB) einen fair vergleichbaren
  DRAM-Messpunkt bekommen statt einfach die größte verfügbare Testgröße.
  Farbgebung überall (Bandbreitentabellen, Latenz-Kurve, Zusammenfassung)
  konsistent nach tatsächlicher Cache-Ebene der Testgröße (L1 grün,
  L2 cyan, L3 gelb, DRAM orange). Der System-Info-Block wird zusätzlich
  direkt vor der Zusammenfassung wiederholt, damit ein Screenshot von nur
  dem unteren Teil trotzdem vollständigen Hardware-Kontext zeigt.

## Systemanforderungen

- Linux: glibc mit `sysconf(_SC_LEVELx_CACHE_SIZE)`-Unterstützung (Standard
  auf allen gängigen Distributionen), `/proc/cpuinfo` lesbar, pthread
  (`-lpthread`, auf jeder gängigen Distribution vorhanden).
- Windows: Windows 10 oder neuer empfohlen (für ANSI-Farbausgabe in der
  Konsole via `ENABLE_VIRTUAL_TERMINAL_PROCESSING`) - läuft auch auf
  älteren Versionen, dann ggf. ohne Farben/mit rohen Escape-Codes.
- Ausreichend freier RAM für den gewünschten Puffer (Default 4096 MiB,
  über das Größenargument reduzierbar).

## Ausgabe-Beispiel (Kurzform)

```
RAMmler v5.1  -  RAM Bandwidth & Latency Benchmark

  System
  +- CPU         AMD Ryzen 9 9800X3D
  +- RAM         96 GiB
  +- Kernel      Linux 6.9.1-arch1-1
  +- Cache       L1  48 KiB  |  L2   1 MiB  |  L3  96 MiB
  +- Threads     16 (auto-detected)
  `- Max Alloc   4096 MiB

  Actual Testsettings
  +- Test Set    All Tests
  +- Time/Test   1.5s
  `- Sections    Sequential + Random + Latency

  Test Sets
  --------------------------------------------------------------------------
  [1] All Tests         Sequential + Random bandwidth + latency curve
  [2] Sequential Only   Sequential read/write/copy bandwidth
  [3] Random Only       Random read/write/copy bandwidth
  [4] Latency Only      Pointer-chasing latency curve

  Tools
  --------------------------------------------------------------------------
  [8] Advanced Settings    Command-line flags & performance tips

  Control
  --------------------------------------------------------------------------
  [0] Start Test
  [9] Exit

  Selection: 0

  Sequential Bandwidth  (full-stream)
  ...

  System
  ... (identisch zum obigen Block, direkt vor der Zusammenfassung)

  Summary  (L1-L3: largest tested size per level, DRAM: 8x L3 size)
  L1    48 KiB    ...
  L2     1 MiB    ...
  L3    96 MiB    ...
  DRAM  768 MiB   ...
```

## Bekannte Einschränkungen

- Random-Bandbreitenwerte in virtualisierten Umgebungen (VMs ohne echten
  DRAM-Controller-Durchgriff) sind nicht repräsentativ für reale Hardware.
- Der Windows-Build wurde per Cross-Compile + Wine-Spotcheck verifiziert,
  bisher nicht auf realer Windows-Hardware gegengeprüft.
