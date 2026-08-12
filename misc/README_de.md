# RAMmler

<p align="center">
  <img src="assets/RAMmler_logo.png" alt="RAMmler Logo" width="500">
</p>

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
make                  # entspricht: gcc -O3 -march=x86-64-v3 -Wall -Wextra -o RAMmler RAMmler.c -lm -lpthread
make native           # optional: -march=native, siehe Hinweis unten
```

### Windows (Cross-Compile via MinGW)
```bash
make windows          # entspricht: windres assets/RAMmler.rc -O coff -o RAMmler_res.o
                       #             x86_64-w64-mingw32-gcc -O3 -march=x86-64-v3 -Wall -Wextra -static \
                       #               -o RAMmler.exe RAMmler.c RAMmler_res.o -lm -lpthread -ladvapi32
```
Der ISA-Level ist seit v6.0 für **beide** Ziele fest auf `-march=x86-64-v3`
gesetzt. Das ist keine Kosmetik: die Sequential-Kernel werden vom Compiler
vektorisiert, der Level bestimmt damit direkt die Zugriffsbreite (SSE2
128 Bit, AVX2 256 Bit, AVX-512 512 Bit) und die gemessenen
Cache-Bandbreiten. Bis v5.3 baute Linux mit `-march=native` und Windows
mangels `-march` mit der x86-64-Baseline - ein Faktor 4 allein durch
Compilerflags, der jeden Plattformvergleich wertlos machte.

`x86-64-v3` (AVX2/FMA/BMI) läuft ab Haswell und Excavator, also auf
praktisch jeder Desktop-CPU im Umlauf. Bewusst **nicht** `v4`/AVX-512:
Intels 12. bis 14. Generation hat AVX-512 deaktiviert, ein Vergleich
zwischen Zen 5 und Raptor Lake würde damit Befehlsbreite statt Speicher
messen.

`make native` baut mit `-march=native` für alle, die auf der eigenen
Maschine das Maximum sehen wollen - die Werte sind dann aber nur mit
ebenso gebauten Binaries vergleichbar. Der tatsächlich verwendete Level
steht deshalb im System-Block der Ausgabe (`Build x86-64-v3 (AVX2)`).
Für den Cross-Compile gilt weiterhin: `-march=native` würde die
Fähigkeiten der Build-Maschine einbacken statt die des Zielrechners und
bei abweichender CPU einen Illegal-Instruction-Crash riskieren.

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

- **Sequentielle Bandbreite** (eigene Read/Write/Copy-Kernel, seit v6.0
  nicht mehr `memset`/`memcpy` - diese maßen die libc-Implementierung
  statt den Speicher und unterschieden sich zwischen glibc und mingw um
  Faktor 8):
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
- **Zusammenfassung**: wird seit v6.0 **eigenständig gemessen**, nicht mehr
  aus der Sweep-Tabelle übernommen. Deren Aufteilungsmodell (Gesamtgröße auf
  alle Threads verteilt) kann für L1 und L2 grundsätzlich nicht stimmen, weil
  beide Caches privat pro Kern sind - gemessen wird dort Größe/Threads, nicht
  Größe. Stattdessen je Ebene die passende Strategie:
  - **L1, L2**: privater Puffer je Thread in Cache-Größe, Aggregat ist die
    Summe. Das ist das Modell von AIDA64 und Intel MLC, die Werte sind damit
    erstmals mit deren Zahlen vergleichbar.
  - **L3**: geteilter Puffer in L3-Größe, auf die Threads aufgeteilt - L3 ist
    real pro CCD geteilt.
  - **DRAM**: geteilter Puffer bei der 8-fachen **aggregierten** L3-Größe
    (Summe aller CCDs), damit CPUs mit unterschiedlich großem L3 einen fair
    vergleichbaren Messpunkt bekommen.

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
  +- Build       x86-64-v3 (AVX2)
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

  Summary  (L1/L2: per-thread private buffer, L3/DRAM: shared)
  L1    48 KiB    ...
  L2     1 MiB    ...
  L3    96 MiB    ...
  DRAM  768 MiB   ...
```

## Bekannte Einschränkungen

- Random-Bandbreitenwerte in virtualisierten Umgebungen (VMs ohne echten
  DRAM-Controller-Durchgriff) sind nicht repräsentativ für reale Hardware.
- Der Windows-Build wird per Cross-Compile erstellt und per Wine-Spotcheck
  verifiziert; die Gegenprüfung auf realer Windows-Hardware erfolgt durch
  Testläufe.
- **Latenzwerte großer Puffer liegen unter Windows systematisch höher als
  unter Linux** - das ist kein Messfehler, sondern die Seitengröße. Linux
  nutzt Transparent Huge Pages (2 MiB), Windows läuft ohne das Privileg
  `SeLockMemoryPrivilege` mit 4-KiB-Seiten. Der L2-TLB moderner CPUs fasst
  typischerweise 4096 Einträge, deckt mit 4-KiB-Seiten also nur 16 MiB ab -
  darüber kostet jeder Zugriff zusätzlich einen Page-Walk. Auf einem
  9950X3D gemessen: bei 96 MiB 27,2 ns unter Windows gegen 14,9 ns unter
  Linux, bei DRAM 80,9 gegen 62,6 ns. Latenzkurven sind deshalb nur
  innerhalb desselben Betriebssystems direkt vergleichbar.
- Die Random-Bandbreite ist bei cache-residenten Größen **ALU- und nicht
  cache-limitiert**: gemessen wird dort im Wesentlichen die
  Adressberechnung, nicht der Cache. Erkennbar daran, dass Linux und
  Windows dort praktisch identische Werte liefern und dass unterschiedliche
  Threadzahlen auf gleich vielen Kernen dasselbe Aggregat ergeben. Die
  DRAM-Werte sind davon nicht betroffen.
