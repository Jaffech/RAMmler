# RAMmler

<p align="center">
  <img src="assets/RAMmler_logo.png" alt="RAMmler Logo" width="500">
</p>

RAM-Bandbreiten- und Latenz-Benchmark für Linux und Windows, im Stil von
AIDA64: Sequential- und Random-Bandbreite (Read/Write/Copy) über einen
Größenbereich von 16 KiB bis 2 GiB, eine Latenz-Kurve per Pointer-Chasing,
sowie eine nach Cache-Ebene (L1/L2/L3/DRAM) aufgeschlüsselte Zusammenfassung.
Alle Bandbreitentests laufen standardmäßig Multi-Threaded, gepinnt auf
physische Kerne.

Cache-Größen und CPU-Topologie werden zur Laufzeit automatisch erkannt
(nicht hartkodiert) - das Tool liefert also auf unterschiedlicher
Hardware sinnvolle Messpunkte, egal ob z.B. 32 KiB oder 48 KiB
L1-Cache, 8 oder 24 Kerne, oder ein heterogenes Mehr-CCD-Design.

> **Status: 0.8.1, vor 1.0.** Das Projekt folgt Semantic Versioning mit
> führender Null - es ist funktional noch nicht abgeschlossen, und ein
> Minor-Versionssprung kann weiterhin die Mess-Semantik ändern (siehe
> Changelog für was sich geändert hat und warum). Werte sind über eine
> Minor-Versionsgrenze hinweg **nicht** vergleichbar, sofern der
> Changelog-Eintrag nichts anderes sagt.

## Build

### Linux
```bash
make                  # gcc -O3 -march=x86-64-v3 -fno-tree-loop-distribute-patterns \
                       #     -Wall -Wextra -o RAMmler RAMmler.c -lm -lpthread
make static           # ein voll statisches Binary RAMmler_<version>_linux-x86_64,
                       #   ohne Laufzeitabhängigkeit - das Gegenstück zur mitgelieferten .exe
make install          # user-lokal (kein sudo): statisches Binary -> ~/.local/bin/RAMmler,
                       #   .desktop-Starter + Icon -> ~/.local/share; RAMmler erscheint
                       #   im Anwendungsmenü, Doppelklick öffnet es in einem Terminal
make uninstall        # diese drei Dateien wieder entfernen
make native           # optional: -march=native, siehe Hinweis unten
make verify            # objdump-Prüfung: keine memset/memcpy-Rückfaltung, NT-Stores vorhanden
```

`PREFIX` überschreibt das Installationsziel (`make install PREFIX=/usr/local`
mit `sudo` für eine systemweite Installation).

### Windows (Cross-Compile via MinGW)
```bash
make windows          # windres assets/RAMmler.rc -O coff -o RAMmler_res.o
                       # x86_64-w64-mingw32-gcc -O3 -march=x86-64-v3 \
                       #     -fno-tree-loop-distribute-patterns -Wall -Wextra -static \
                       #     -o RAMmler.exe RAMmler.c RAMmler_res.o -lm -lpthread -ladvapi32
```

Zwei Flags sind verhaltensrelevant und müssen in **jedem** Build-Ziel
gesetzt sein - fehlt eines, misst dieses Ziel etwas anderes, ohne dass
man es der Ausgabe ansieht:

- **`-march=x86-64-v3`** - seit v6.0 fest für beide Plattformen. Die
  Sequential-Kernel werden vom Compiler vektorisiert, der Level bestimmt
  damit direkt die Zugriffsbreite (SSE2 128 Bit, AVX2 256 Bit, AVX-512
  512 Bit) und die gemessenen Cache-Bandbreiten. Bis v5.3 baute Linux mit
  `-march=native` und Windows mangels `-march` mit der x86-64-Baseline -
  ein Faktor 4 allein durch Compilerflags. `x86-64-v3` (AVX2/FMA/BMI)
  läuft ab Haswell und Excavator. Bewusst **nicht** `v4`/AVX-512: Intels
  12. bis 14. Generation hat es deaktiviert, ein Vergleich zwischen
  Zen 5 und Raptor Lake würde damit Befehlsbreite statt Speicher messen.
- **`-fno-tree-loop-distribute-patterns`** - seit 0.7.0. Ohne dieses
  Flag darf `-O3` die Write-/Copy-Kernel wieder zu
  `memset()`/`memcpy()`-Aufrufen zurückfalten und damit stillschweigend
  genau das Problem reproduzieren, das v6.0 behoben hat (Messung der
  libc statt des Speichers). `make verify` prüft per `objdump`, dass in
  den Kernelfunktionen kein solcher Aufruf mehr steht und dass die
  DRAM-NT-Zeile tatsächlich `vmovntdq` erzeugt.

`make native` baut mit `-march=native` für alle, die auf der eigenen
Maschine das Maximum sehen wollen - die Werte sind dann aber nur mit
ebenso gebauten Binaries vergleichbar. Der tatsächlich verwendete Level
steht im System-Block der Ausgabe (`Build x86-64-v3 (AVX2)`). Für den
Cross-Compile gilt weiterhin: `-march=native` würde die Fähigkeiten der
Build-Maschine einbacken statt die des Zielrechners und bei abweichender
CPU einen Illegal-Instruction-Crash riskieren.

Die `.exe` bekommt dabei automatisch das RAMmler-Logo als Programm-Icon
(Taskleiste, Explorer, Alt-Tab) - dafür sorgen zwei zusätzliche Dateien im
`assets`-Unterordner: `RAMmler.ico` (Multi-Resolution-Icon, 16/32/48/256 px)
und `RAMmler.rc` (Windows-Ressourcendatei, verweist nur auf die `.ico`;
`windres` löst diesen Verweis relativ zur `.rc`-Datei auf, der Ordnername
selbst ist also frei wählbar). Wer die `.exe` ohne die Makefile-Automatik
von Hand baut:
```bash
x86_64-w64-mingw32-windres assets/RAMmler.rc -O coff -o RAMmler_res.o
x86_64-w64-mingw32-gcc -O3 -march=x86-64-v3 -fno-tree-loop-distribute-patterns \
    -Wall -Wextra -static -o RAMmler.exe RAMmler.c RAMmler_res.o -lm -lpthread -ladvapi32
```

Unter Linux gibt es keinen Einzeldatei-Konsolenstarter wie unter
Windows, wo der Explorer für eine `.exe` ein Fenster öffnet:
Dateimanager starten ein Executable ohne angehängtes Terminal, ein
doppelgeklicktes Binary (oder eine AppImage) einer CLI-Anwendung zeigt
also einfach nichts. Am nächsten kommen dem zwei Bausteine:

- **`make static`** erzeugt `RAMmler_<version>_linux-x86_64`, eine voll
  statische Einzeldatei ohne Bibliotheksabhängigkeit - herunterladen,
  `chmod +x`, aus einem Terminal starten. Das ist das direkte
  Gegenstück zur mitgelieferten `.exe` und die an jedes Release
  angehängte Datei. `assets/RAMmler_logo.png` (512 px) dient zugleich
  als Linux-Icon.
- **`make install`** füllt `assets/RAMmler.desktop` (`Terminal=true`)
  mit einem absoluten Pfad und legt es zusammen mit Binary und Icon
  unter `~/.local` ab - danach steht RAMmler im Anwendungsmenü, ein
  Doppelklick bzw. Menüstart öffnet es in einem Terminal.
  `make uninstall` macht das rückgängig. Die `.desktop`-Datei erwartet
  das Binary als `RAMmler` im `PATH`; von Hand heißt das: Binary nach
  `~/.local/bin` und die `.desktop` nach
  `~/.local/share/applications/` kopieren.

Weitere Targets:
```bash
make debug            # -O0 -g Debug-Build
make clean             # Aufräumen (RAMmler, RAMmler_<version>_linux-x86_64,
                        #           RAMmler_<version>.exe, RAMmler_res.o)
```

## Verwendung

```bash
./RAMmler                   # interaktives Menü
./RAMmler 1024              # max. 1 GiB Puffer (z.B. bei wenig freiem RAM)
./RAMmler -fast             # schneller Durchlauf, 0.5s statt 1.5s pro Test
./RAMmler -fast 1024        # beides kombiniert
./RAMmler -y                # Menü überspringen, direkt starten (für Skripte)
./RAMmler -s rnd            # Test-Set vorwählen (all/seq/rnd/lat/dram/sum/sum5/loadlat/rwmix), Menü erscheint trotzdem
./RAMmler -y -s rnd         # vollautomatischer Random-Only-Lauf ohne Interaktion
./RAMmler -s dram           # nur DRAM-Bereich: letzter L3-Punkt + alle DRAM-Größen
./RAMmler -s sum            # nur Zusammenfassung, keine Sweep-Tabelle/Latenzkurve
./RAMmler -s sum5           # Zusammenfassung, 5x hintereinander
./RAMmler -s loadlat        # Pointer-Chasing-Latenz unter Hintergrundlast (DRAM + L3)
./RAMmler -s rwmix          # sequentielle DRAM-Bandbreite bei festen Lese/Schreib-Verhältnissen
./RAMmler -t 1              # single-threaded (Vergleich/Referenz)
./RAMmler -t 8              # feste Thread-Anzahl statt Auto-Erkennung
./RAMmler --nolog           # keine CSV-Logdateien schreiben
./RAMmler --nopin           # Worker-Threads nicht auf Kerne pinnen
```

Unter Windows entsprechend `RAMmler.exe` statt `./RAMmler` - auch per
Doppelklick startbar. Unter Linux legt `make install` RAMmler ins
Anwendungsmenü; ein Start von dort öffnet es in einem Terminal (siehe
Build).

Nach der System-Info-Ausgabe erscheint ein zahlengesteuertes Menü (Vorbild:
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
  [5] DRAM Only         Sequential + Random + latency, DRAM range only
  [6] Summary Only      Summary block only (no sweep table, no latency curve)
  [7] Summary x5        Summary block, repeated 5x back-to-back
  [8] Loaded Latency    Latency under background memory load (DRAM + L3)
  [9] R/W Ratio Sweep   Sequential bandwidth at fixed read/write ratios (DRAM)

  Tools
  --------------------------------------------------------------------------
  [10] Thread Count        Change worker thread count for this run

  Control
  --------------------------------------------------------------------------
  [0] Start Test

  Selection:
```

`[1]`-`[9]` wechseln das Test-Set (aktuelle Auswahl wird grün hervorgehoben
und im `Actual Testsettings`-Block oben gespiegelt), `[10]` ändert die
Threadzahl interaktiv, `[0]` startet den gewählten Testlauf. Eine eigene
Exit-Option gibt es nicht - das Fenster oder Terminal zu schließen
erledigt dasselbe. Alle Kommandozeilen-Flags stehen bereits oben unter
Verwendung - das Programm selbst hat keine eigene Flags-Ansicht mehr,
das sparte eine zweite, im Code gepflegte Kopie desselben Texts. Für
automatisierte/skriptgesteuerte Läufe überspringt `-y`/`--yes` das Menü
komplett und startet direkt mit dem per `-s`/`--set` vorgewählten (oder
per Default: `all`) Test-Set. Unter Windows bleibt das Konsolenfenster
nach Programmende zusätzlich offen ("Press any key to exit...") - sonst
würde es bei Doppelklick-Start sofort wieder verschwinden, bevor das
Ergebnis lesbar wäre.

**Summary x5** wiederholt die Zusammenfassungsmessung 5x hintereinander
im selben Prozess, jeweils mit eigenem Fortschrittszähler, eigenem
Summary-Block und eigener CSV-Datei (Kollisionen innerhalb derselben
Minute bekommen automatisch ein `_2`, `_3`, ...-Suffix) - nützlich, um
auf einen Blick zu sehen, wie stark ein einzelner Lauf auf einer
vermeintlich ruhigen Maschine noch schwankt.

**DRAM Only** beschränkt Sweep-Tabelle UND Latenzkurve auf den letzten
noch als L1/L2/L3 klassifizierten Punkt (als Referenz) plus alle
folgenden Größen, und die Zusammenfassung zeigt nur die DRAM- und
DRAM-NT-Zeile - L1/L2/L3 werden dort komplett übersprungen. **Summary
Only** überspringt Sweep-Tabelle und Latenzkurve ganz; gemessen wird
ausschließlich die Zusammenfassung, mit allen Ebenen, die Puffer und
Test-Set zulassen.

Im **Latency Only**-Modus wird kein Bandbreitenpuffer alloziert (der
Modus braucht ihn nicht) - das macht ihn auch auf Systemen mit wenig
freiem RAM nutzbar, wo der reguläre Doppelpuffer (Default: 2x 2 GiB)
sonst fehlschlagen würde.

Für aussagekräftigere Werte (weniger Jitter durch Scheduler/Turbo-Boost):
```bash
sudo taskset -c 0 ./RAMmler -t 1  # an einen festen Kern binden (Linux, root)
```
Normalerweise unnötig - jeder Worker wird seit 0.7.0 standardmäßig auf
einen festen Kern gepinnt (siehe unten); das Flag oben ist nur relevant
bei `-t 1` auf einem System, wo zusätzlich festgelegt werden soll,
*welcher* Kern verwendet wird, oder in Kombination mit `--nopin`.

## CSV-Protokollierung

Nach jedem abgeschlossenen Lauf werden die Ergebnisse als CSV
geschrieben: die Zusammenfassung nach `summary_logs/`, die komplette
Messreihe (Sweep-Tabelle, Latenzkurve, Zusammenfassung) nach
`complete_logs/`. Dateiname `RAMmler_TTMMJJ_HHMM.csv`; zwei Läufe
innerhalb derselben Minute bekommen `_2`, `_3`, ... angehängt statt die
ältere Datei zu überschreiben.

Trennzeichen `;` mit Dezimalkomma - die Kombination, die Excel und
LibreOffice bei deutscher Gebietsschema-Einstellung ohne Import-Dialog
direkt als Zahlen einlesen. Beide Dateien tragen denselben Kopfblock
(CPU, Cache-Größen, Anzahl physischer Kerne, Seitenmodus, Pinning-Status,
ISA-Level, Test-Set, Zeit je Test), damit die Zusammenfassung auch allein
interpretierbar bleibt. Nicht gemessene Werte stehen als leere Zelle,
nicht als `n/a` oder `0`, damit die Spaltenstruktur über alle Test-Sets
identisch bleibt. `--nolog` schaltet das Schreiben der Dateien komplett ab.

Loaded Latency und R/W Ratio Sweep (`[8]`/`[9]`) schreiben noch kein CSV -
beides neue, noch unkalibrierte Modi, vorerst nur Konsolenausgabe.

## Multi-Threading und Kern-Pinning

Bandbreitentests (Sequential + Random) laufen standardmäßig Multi-Threaded -
der Puffer wird in disjunkte Chunks aufgeteilt, jeder Thread misst sein
eigenes Stück, die Ergebnisse werden aufsummiert. Seit 0.7.0 wird **jeder
Worker-Thread für die Dauer seiner Messung auf einen bestimmten logischen
Kern gepinnt** (vorher war nur der Latenz-Thread gepinnt). Zwei Gründe:

- Die privaten L1/L2-Messungen der Zusammenfassung (siehe unten)
  brauchen einen Thread je *physischem* Kern - ohne Pinning könnte der
  Scheduler zwei Threads auf dieselben SMT-Geschwister eines Kernpaars
  legen und andere Kerne leer lassen, was die Ebene, die diese Threads
  eigentlich messen sollen, stillschweigend überbucht.
- Feste Platzierung entfernt scheduler-abhängiges Jitter zwischen
  Läufen und macht Linux- und Windows-Ergebnisse direkt vergleichbar,
  da beide Plattformen Threads jetzt gleich platzieren statt es dem
  jeweiligen Scheduler zu überlassen.

`-t 1` erzwingt Single-Core-Verhalten zum Vergleich. `--nopin` schaltet
das Pinning komplett ab, für Umgebungen, in denen das Setzen von
Thread-Affinität nicht erlaubt ist (z.B. bestimmte
Container-Konfigurationen) oder nicht gewünscht wird. Die Latenz-Kurve
bleibt immer single-threaded, da sie bewusst unbelastete Zugriffslatenz
misst - Latenz unter gleichzeitiger Hintergrundlast liefert der
Loaded-Latency-Modus oben.

## Was gemessen wird

- **Sequentielle Bandbreite** (eigene Read/Write/Copy-Kernel, nicht
  `memset`/`memcpy` - siehe Build-Abschnitt oben): Read, Write, Copy über
  20 Testgrößen von 16 KiB bis 2 GiB (inkl. 48 KiB als häufige
  L1-Obergrenze und 96 MiB als typische große-L3-Größe). Copy zählt
  `2 x Größe` (gelesene plus geschriebene Byte), analog zu STREAM und
  AIDA64 - nicht die rohe Transfergröße. Ergebnis ist jeweils der Median
  mehrerer Einzelläufe (9 bei ≤4 MiB, 5 bei ≤256 MiB, 3 darüber), um
  Cache-Aufwärmeffekte und Turbo-Boost-Ramp-Ausreißer herauszufiltern.
- **Random-Bandbreite** (Zeigerjagd, 16 unabhängige Ketten je Thread):
  die nächste Adresse jeder Kette *ist* der gerade geladene Wert, im
  gemessenen Pfad steckt also weder Adressrechnung noch PRNG - begrenzt
  wird der Durchsatz vom Speichersystem selbst, nicht von der Arithmetik,
  die die Adressen bildet. Ketten werden per Sattolo-Algorithmus
  konstruiert (garantiert ein einziger Zyklus über alle berührten
  64-Byte-Blöcke, jeder Block wird also pro Umlauf genau einmal besucht)
  und liegen inline in den ersten 8 Byte jedes Blocks - kein
  Zusatzspeicher nötig. Prefetching der nächsten Adresse ist
  konstruktionsbedingt unmöglich, und genau das ist der Punkt: gemessen
  wird echte, unverdeckte Memory-Level-Parallelität statt
  Adressgenerator-Durchsatz.
- **Latenz-Kurve** (Pointer-Chasing): eine zufällig verkettete Liste wird
  Schritt für Schritt durchlaufen, über 27 Größen von 16 KiB bis 2 GiB -
  macht sichtbar, wo L1 endet, wo L2/L3 beginnen und wo der Sprung in den
  DRAM-Bereich passiert. Immer single-threaded, gepinnt auf einen Kern
  der größten L3-Domain.
- **Zusammenfassung**: wird eigenständig je Cache-Ebene gemessen statt
  aus der Sweep-Tabelle übernommen, weil deren Aufteilungsmodell
  (Gesamtgröße auf alle Threads verteilt) für L1 und L2 nicht stimmen
  kann - beide Caches sind privat pro Kern, gemessen wird dort also
  Größe/Threads, nicht Größe. Jede Ebene nutzt die Strategie, die zu
  ihrem tatsächlichen Teilungsverhalten passt:
  - **L1, L2**: privater Puffer je *physischem* Kern (nicht je logischem
    Thread - zwei SMT-Geschwister mit gemeinsamem L1/L2 würden die
    Ebene stillschweigend überbuchen), Aggregat ist die Summe. Das ist
    das Modell von AIDA64 und Intel MLC.
  - **L3**: bei Mehr-CCD-CPUs proportional auf die L3-Domains verteilt,
    jede Domain bei einem Anteil, der zu ihrer eigenen Cache-Größe passt,
    dann auf deren Kerne aufgeteilt.
  - **DRAM**: geteilter Puffer bei der 8-fachen aggregierten L3-Größe
    (Summe aller Domains), damit CPUs mit unterschiedlich großem L3
    einen fair vergleichbaren Messpunkt bekommen.
  - **DRAM NT**: derselbe DRAM-Punkt mit non-temporalen Stores
    (`vmovntdq`), nur Write und Copy. Die übrige Tabelle nutzt bewusst
    durchgehend temporale Stores - non-temporale Stores umgehen den
    Cache, eine mit "L1" beschriftete Zeile würde damit tatsächlich DRAM
    messen. Temporale Stores kosten im DRAM aber etwa doppelt so viel
    Bustraffic je Byte (Read-for-Ownership plus Rückschreiben), DRAM
    Write steht deshalb strukturell bei etwa der Hälfte dessen, was ein
    Werkzeug mit non-temporalen Stores (wie AIDA64) meldet - diese Zeile
    liefert auch diese Zahl, für den direkten Vergleich.

  Alle Messpunkte liegen unterhalb der 100-%-Kapazitätsgrenze: jede
  Ebene wird bei 75 % ihrer Größe gemessen statt genau an der Grenze,
  wo ein erheblicher Teil der Zugriffe bereits in die darunterliegende
  Ebene fallen und sowohl Bandbreite als auch Latenz verzerren würde.

  Farbgebung überall (Bandbreitentabellen, Latenz-Kurve, Zusammenfassung)
  konsistent nach tatsächlicher Cache-Ebene der Testgröße (L1 grün,
  L2 cyan, L3 gelb, DRAM orange). Der System-Info-Block wird zusätzlich
  direkt vor der Zusammenfassung wiederholt, damit ein Screenshot von nur
  dem unteren Teil trotzdem vollständigen Hardware-Kontext zeigt.
- **Loaded Latency** (Menü `[8]`, `-s loadlat`): derselbe
  Pointer-Chasing-Latenzkernel wie die Kurve oben, aber gemessen während
  Hintergrund-Threads (alle physischen Kerne außer dem der
  Latenzmessung) sequentielle Writes erzeugen, gestaffelt über
  0/25/50/75/100 % der verfügbaren Kerne - je einmal für DRAM und für
  die L3-Domain der Latenzmessung. Methodik angelehnt an Intel MLCs
  Loaded Latency. Eigenständiger Modus, keine Sweep-Tabelle/Summary,
  nur Konsolenausgabe (noch kein CSV).
- **R/W Ratio Sweep** (Menü `[9]`, `-s rwmix`): sequentielle
  DRAM-Bandbreite bei fünf festen Lese/Schreib-Verhältnissen (100/0,
  75/25, 50/50, 25/75, 0/100), Cacheline-weise (64 Byte) interleaved,
  damit die Messung tatsächlich die Busrichtung wechselt statt über
  Store-to-Load-Forwarding bedient zu werden - macht den
  Lese/Schreib-Turnaround-Overhead sichtbar, den isoliertes Read oder
  Write nicht zeigt. Byte-Zählung: einmal pro berührtem Byte, nicht
  `2 x Größe` wie bei Copy, da jedes Byte entweder gelesen oder
  geschrieben wird, nie beides. Eigenständiger Modus, nur
  Konsolenausgabe (noch kein CSV).

## Messstabilität

Bandbreitenwerte sind nur zwischen Läufen unter vergleichbaren
Bedingungen vergleichbar - deshalb misst und meldet das Tool diese
Bedingungen selbst:

- Vor jedem Messpunkt läuft ein ungemessener Vorlauf, der so lange dauert,
  bis sich der Durchsatz nicht mehr verbessert (5-100 ms) und die Kerne
  damit auf stabilem Takt sind, gefolgt von einer Synchronisation aller
  Worker-Threads. Jedes der anschließenden Fenster läuft dann feste 10 ms
  Wanduhrzeit; ausgegeben wird der Median über 7-11 Fenster. Kurze Fenster
  waren bis 0.7.1 die mit Abstand größte Streuungsquelle - eine Messung
  von wenigen hundert Mikrosekunden liegt nach jeder Leerlaufphase
  vollständig im Boost-Ramp der Kerne.
- Ein Thread, der seine Fenster durch hat, läuft seit 0.7.3 ungemessen
  weiter, bis alle Threads desselben Messpunktes fertig sind. Ohne das
  hörten Threads bis 0.7.2 einzeln auf, und wer zuletzt fertig wurde,
  maß seine letzten Fenster bei fallender statt konstanter Konkurrenz -
  im Extremfall allein, was auf privaten Ebenen sogar die Cache-Stufe
  wechseln konnte.
- Die Zeile **Governor** (Linux) weist den Frequenzgouverneur aus. Unter
  `powersave`/`schedutil` bestimmt die Hochtaktlatenz das Ergebnis mit,
  `performance` nimmt diese Variable heraus:
  `sudo cpupower frequency-set -g performance`
- Unter Windows (seit 0.7.6) hebt sich der Prozess beim Start selbst auf
  `ABOVE_NORMAL`-Priorität - senkt das Risiko, dass der Scheduler ein
  Messfenster unterbricht. Keine Admin-Rechte nötig, keine dauerhafte
  Systemänderung, endet automatisch mit dem Programm.
- Die **Fensterstreuung** wird als Quartilsabstand (IQR) des Aggregats
  über alle Threads mitgeführt (seit 0.7.5; seit 0.7.3 als IQR statt
  Spannweite). Beides mit Absicht: der ausgegebene Wert ist ein Median
  über Fenster und eine Summe über Threads, also muss das Maß, das ihn
  bewertet, gegen einzelne Fenster robust sein und auf die Summe schauen.
  Ein einzelner Thread schwankt an Punkten nahe der Cache-Kapazität um
  Faktor 5, weil die Threads dort die Cache-Residenz tauschen, während
  das Aggregat konstant bleibt - die Bewertung einzelner Threads meldete
  deshalb auf einer völlig ruhigen Maschine dreistellige Prozentwerte.
- Der CSV-Kopf führt zwei Zeilen: **Typical spread** (Median über alle
  Messpunkte) entscheidet über die Belastbarkeit des Laufs, **Worst
  spread** nennt den unruhigsten Einzelpunkt mit Fundstelle (Testart,
  Operation, Größe). Ab 5 % typischer Streuung erscheint eine Warnung:
  in diesem Lauf hat sich etwas über die Zeit verändert - kommende und
  gehende Fremdlast, ein Taktwechsel, thermische Drosselung. Was kein
  Streuungsmaß sehen kann: *gleichmäßige* Fremdlast senkt das Niveau,
  ohne die Fenster ungleicher zu machen. Dafür sind die Governor-Zeile
  und der Vergleich der Werte selbst zuständig.

## Systemanforderungen

- Linux: sysfs lesbar (`/sys/devices/system/cpu/...`, für Cache- und
  Topologie-Erkennung genutzt, mit `sysconf()`-Fallback), pthread
  (`-lpthread`, auf jeder gängigen Distribution vorhanden). Große Seiten
  brauchen keine besondere Einrichtung - `madvise(MADV_HUGEPAGE)` wird
  automatisch angefordert; ob der Kernel sie gewährt, hängt von der
  Transparent-Hugepage-Richtlinie der Distribution ab (siehe Bekannte
  Einschränkungen).
- Windows: Windows 10 oder neuer empfohlen (für ANSI-Farbausgabe in der
  Konsole via `ENABLE_VIRTUAL_TERMINAL_PROCESSING`) - läuft auch auf
  älteren Versionen, dann ggf. ohne Farben/mit rohen Escape-Codes. Große
  Seiten brauchen Administratorrechte plus die dem Nutzer zugewiesene
  Richtlinie "Sperren von Seiten im Speicher"; seit 0.8.1 trägt die
  Executable ein Manifest, das die Rechteerhöhung automatisch anfordert
  (Windows zeigt bei jedem Start den UAC-Dialog, kein manuelles "Als
  Administrator ausführen" mehr nötig) - die Richtlinie "Sperren von
  Seiten im Speicher" muss aber weiterhin einmalig über die lokale
  Sicherheitsrichtlinie vergeben werden. Ohne sie fällt das Tool
  automatisch auf gewöhnliche 4-KiB-Seiten zurück (siehe Bekannte
  Einschränkungen).
- Ausreichend freier RAM für den gewünschten Puffer (Default 2048 MiB,
  über das Größenargument reduzierbar).

## Ausgabe-Beispiel (Kurzform)

```
RAMmler 0.7.4  -  RAM Bandwidth & Latency Benchmark

  System
  +- CPU         AMD Ryzen 9 9800X3D
  +- RAM         96 GiB
  +- Kernel      Linux 6.9.1-arch1-1
  +- Cache       L1  48 KiB  |  L2   1 MiB  |  L3  96 MiB
  +- Threads     16 (auto-detected)
  +- Build       x86-64-v3 (AVX2)
  +- Governor    performance
  +- Pages       2 MiB large pages (100% THP)
  `- Max Alloc   2048 MiB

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
  [5] DRAM Only         Sequential + Random + latency, DRAM range only
  [6] Summary Only      Summary block only (no sweep table, no latency curve)
  [7] Summary x5        Summary block, repeated 5x back-to-back

  Tools
  --------------------------------------------------------------------------
  [9] Thread Count         Change worker thread count for this run

  Control
  --------------------------------------------------------------------------
  [0] Start Test

  Selection: 0

  Sequential Bandwidth  (full-stream, copy = read+write)
  ...

  System
  ... (identisch zum obigen Block, direkt vor der Zusammenfassung)

  Summary  (L1/L2: private buffer per core, L3/DRAM: shared, 75% of cache size)
  L1        48 KiB   ...
  L2         1 MiB   ...
  L3        96 MiB   ...
  DRAM     768 MiB   ...
  DRAM NT  768 MiB   ...

  Summary log   summary_logs/RAMmler_120826_1552.csv
  Complete log  complete_logs/RAMmler_120826_1552.csv
```

## Bekannte Einschränkungen

- Random-Bandbreitenwerte in virtualisierten Umgebungen (VMs ohne echten
  DRAM-Controller-Durchgriff) sind nicht repräsentativ für reale Hardware.
- Der Windows-Build wird per Cross-Compile erstellt; die Gegenprüfung auf
  realer Windows-Hardware erfolgt durch Testläufe von Nutzern auf dieser
  Hardware.
- **Die `Pages`-Zeile weist den tatsächlich gewährten Anteil großer
  Seiten aus** (z.B. `2 MiB large pages (98% THP)`). THP ist eine Quote
  und kein Schalter: deckt es nur einen Teil des Puffers ab, bricht der
  Hardware-Prefetcher an jeder verbliebenen 4-KiB-Grenze ab, was die
  sequenziellen Werte bei L2/L3-Größen spürbar drückt, während Random
  und Latenz unberührt bleiben. Alles unter 90 % gilt als `4 KiB pages`
  mit Hinweis auf Mischbetrieb; Läufe nur mit Läufen vergleichbaren
  Prozentwerts vergleichen.
- **Windows-Latenzwerte hängen davon ab, ob große Seiten gewährt wurden**
  (siehe die `Pages`-Zeile im System-Block). Ohne
  `SeLockMemoryPrivilege` (Administratorrechte - seit 0.8.1 automatisch
  per UAC angefordert - plus die lokale Richtlinie "Sperren von Seiten
  im Speicher") fällt das Tool auf gewöhnliche
  4-KiB-Seiten zurück, und der L2-TLB aktueller CPUs - typischerweise
  4096 Einträge - deckt dann nur etwa 16 MiB ab; jeder Zugriff darüber
  hinaus kostet zusätzlich einen Page-Walk. Mit gewährten großen Seiten
  sollten Windows- und Linux-Latenzkurven eng beieinander liegen; ohne
  sie nur Kurven vergleichen, die unter demselben Seitenmodus
  aufgenommen wurden (sichtbar im CSV-Kopf beider Läufe).
- `MEM_LARGE_PAGES` kann auch bei gewährtem Privileg fehlschlagen, wenn
  der physische Speicher zu fragmentiert ist - das wird wahrscheinlicher,
  je länger das System bereits läuft. Die `Pages`-Zeile und das
  CSV-Feld `Pages` melden immer den tatsächlich erreichten Modus, nicht
  den angeforderten.
- Die CPU-Topologie-Erkennung (physische Kerne, SMT-Geschwister,
  L3-Domains) kann bei ungewöhnlichen Konfigurationen unvollständig sein
  (z.B. mehr als 64 logische CPUs unter Windows, wo
  `GetLogicalProcessorInformation()` nur die erste Prozessorgruppe
  sieht). Bei unvollständiger Erkennung fällt das Tool darauf zurück,
  jede logische CPU als eigenen physischen Kern mit einer einzigen
  L3-Domain zu behandeln - die `Topology`-Zeile im System-Block weist
  das aus, damit es nicht für ein Messergebnis gehalten wird.
- 16 Ketten je Thread für die Random-Zeigerjagd sind ein fester
  Startwert, nicht plattformspezifisch kalibriert. Zu wenige Ketten
  würden Latenz statt Bandbreite messen, zu viele die Miss-Buffer-Zahl
  je Kern übersteigen, ohne den Durchsatz weiter zu verbessern. Falls
  DRAM-Random-Werte auf einer bestimmten CPU niedriger ausfallen als
  erwartet, ist das der erste Parameter, den man sich ansehen sollte.

## Lizenz

RAMmler steht unter der Apache-Lizenz 2.0. Der vollständige Text liegt im
Repository-Wurzelverzeichnis in `LICENSE`, der Copyright- und
Attributionshinweis in `NOTICE`. Der Quellbaum bindet keinen
Fremdcode ein.

---

*Entwickelt mit Unterstützung von Claude (Anthropic).*
