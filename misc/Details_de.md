# RAMmler - Details

Ergänzung zur [README](README_de.md): Hintergründe und Nachschlagewerk, die
ein Lauf nicht braucht.

- [Benchmark und RAMmler Score](#benchmark-und-rammler-score)
- [Weitere Test-Sets](#weitere-test-sets)
- [CSV-Protokollierung](#csv-protokollierung)
- [Multi-Threading und Kern-Pinning](#multi-threading-und-kern-pinning)
- [Was gemessen wird](#was-gemessen-wird)
- [Messstabilität](#messstabilität)
- [Systemanforderungen](#systemanforderungen)
- [Ausgabe-Beispiel (Kurzform)](#ausgabe-beispiel-kurzform)
- [Bekannte Einschränkungen](#bekannte-einschränkungen)
- [Kommandozeilen-Optionen](#kommandozeilen-optionen)
- [Build](#build)

## Benchmark und RAMmler Score

**Benchmark** liefert eine Zahl zum Vergleichen von Systemen, den
**RAMmler Score**, in rund zwei Minuten. Er misst die Zusammenfassung
dreimal und nimmt je Messwert den Median, danach die DRAM-Bandbreite mit
je Cacheline gemischtem Lesen und Schreiben (R/W Mix 75/25, 50/50 und
25/75; 100/0 und 0/100 sind Seq Read und Write der Zusammenfassung) und
die DRAM-Latenz, während die übrigen Kerne sequentiell schreiben, dann
lesen (ungedrosselt und auf 25/50/75 % dieser Bandbreite getaktet, jede
Stufe der Median aus drei Starts).

Der Score ist ein gewichtetes geometrisches Mittel gegen ein
Referenzsystem (1000 Punkte): 75 % DRAM (sequentielle und
Random-Bandbreite, R/W Mix, Latenz, Loaded Latency), 25 % Caches
(L1/L2/L3, Bandbreite und Latenz je zur Hälfte); ausgewiesen als Gesamt-,
DRAM- und Cache-Score, mit der Spanne der Einzelläufe. Die Latenz bei
100 % Last wird gezeigt, zählt aber nicht: Ungedrosselt füllt sich die
Warteschlange vor dem Speicher je nach Zahl der Hintergrundkerne, sie
folgt also der Kernzahl statt dem Speicher. Sequential Read und Write
zählen weniger als Copy: auf Single-CCD-Ryzen enden sie an der
Infinity-Fabric-Verbindung statt am Speicher und folgen damit eher dem
FCLK als den DRAM-Timings.

Offiziell nur mit den Standardeinstellungen - manuelle Threadzahl,
`--nopin`, `--avx2`/Kernel Width, `-fast`, eine kleinere Größengrenze oder
ein Lauf ohne große Seiten (4-KiB-Seiten, siehe `Pages`-Zeile) markieren
ihn als `unofficial`. Scores sind nur innerhalb derselben Score-Version
vergleichbar (steht in der Anmerkung unter dem Score).

Unter dem Score steht das eigene System in einem eigenen Block, zusammen
mit den letzten drei Benchmarks derselben CPU (neueste `_bench.csv` der
aktuellen Score-Version in `summary_logs/` des Arbeitsverzeichnisses) und
der Abweichung zum neuesten. Die Liste bekannter Systeme mit Score, DRAM-
und Cache-Score (Standard-Setup mit RAM-Profil, sofern nicht als `hard
tuned` oder `slightly tuned` markiert) gehört nicht zum Ergebnis, damit
ein Screenshot kompakt bleibt: `S` + Enter an der Abfrage nach dem Lauf
hängt sie darunter an, der Menüpunkt `[12] Score List` zeigt sie
jederzeit, zusammen mit den letzten Benchmarks dieser CPU.

Die Konsole zeigt nur die Median-Zusammenfassung; eine CSV-Datei
(`summary_logs/RAMmler_TTMMJJ_HHMM_bench.csv`) enthält alle Läufe, den
Median, den R/W Mix, die Loaded Latency und jede Score-Komponente mit
Gewicht und Referenzwert.

## Weitere Test-Sets

- **Summary x5** wiederholt die Zusammenfassungsmessung 5x im selben
  Prozess und zeigt die fünf Zusammenfassungen am Ende untereinander,
  gemeinsam protokolliert in einer CSV-Datei
  (`summary_logs/RAMmler_TTMMJJ_HHMM_x5.csv`, Laufnummer in der Spalte
  ganz rechts). Als sechster Block folgt der Mittelwert über alle fünf
  Läufe (in der CSV als Zeilen mit `Mean` in der Spalte `Run`) - nützlich, um zu sehen, wie stark ein einzelner Lauf auf
  einer vermeintlich ruhigen Maschine noch schwankt.
- **DRAM Test** beschränkt Sweep-Tabelle und Latenzkurve auf den letzten
  L1/L2/L3-Punkt (als Referenz) plus alle größeren Größen; die
  Zusammenfassung zeigt nur DRAM und DRAM NT. **Summary Test**
  überspringt Sweep-Tabelle und Latenzkurve ganz.
- **Latency Test** alloziert keinen Bandbreitenpuffer und ist damit auch
  auf Systemen mit wenig freiem RAM nutzbar, wo der reguläre Doppelpuffer
  (Default: 2x 2 GiB) fehlschlagen würde.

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
(CPU, Cache-Größen, Anzahl physischer Kerne, Seitenmodus, Latenz-CPU und
Seitenmodus des Latenzpuffers, die L3-Seitenfarben, wo der L3 welche hat,
Pinning-Status, ISA-Level, Test-Set, Zeit je Test), damit die Zusammenfassung auch allein interpretierbar bleibt.
Nicht gemessene Werte stehen als leere Zelle, nicht als `n/a` oder `0`,
damit die Spaltenstruktur über alle Test-Sets identisch bleibt. Die
Random-Spalten stehen doppelt: in GB/s wie auf dem Bildschirm und als
Millionen Zugriffe je Sekunde (`Macc/s`). `--nolog` schaltet das Schreiben
komplett ab.

Loaded Latency, R/W Ratio Sweep und Chain Sweep (`[8]`-`[10]`) schreiben
kein CSV - eigenständige Modi, nur Konsolenausgabe.

## Multi-Threading und Kern-Pinning

Bandbreitentests (Sequential + Random) laufen standardmäßig Multi-Threaded -
der Puffer wird in disjunkte Chunks aufgeteilt, jeder Thread misst sein
eigenes Stück, die Ergebnisse werden aufsummiert. **Jeder Worker-Thread
wird für die Dauer seiner Messung auf einen bestimmten logischen Kern
gepinnt.** Zwei Gründe:

- Die privaten L1/L2-Messungen der Zusammenfassung brauchen einen Thread
  je *physischem* Kern - ohne Pinning könnte der Scheduler zwei Threads
  auf SMT-Geschwister desselben Kerns legen und andere Kerne leer lassen,
  was die Ebene, die diese Threads messen sollen, stillschweigend
  überbucht.
- Feste Platzierung entfernt scheduler-abhängiges Jitter zwischen Läufen
  und macht Linux- und Windows-Ergebnisse direkt vergleichbar.

`-t 1` erzwingt Single-Core-Verhalten zum Vergleich. `--nopin` schaltet
das Pinning ab, für Umgebungen, in denen das Setzen von Thread-Affinität
nicht erlaubt ist (z.B. bestimmte Container). Die Latenz-Kurve bleibt
immer single-threaded, da sie bewusst unbelastete Zugriffslatenz misst -
Latenz unter gleichzeitiger Hintergrundlast liefert Loaded Latency.

Für weniger Jitter bei einem Single-Thread-Lauf lässt sich zusätzlich der
Kern festlegen (normalerweise unnötig, da jeder Worker ohnehin gepinnt
wird):
```bash
sudo taskset -c 0 ./RAMmler -t 1
```

## Was gemessen wird

- **Sequentielle Bandbreite** (eigene Read/Write/Copy-Kernel, nicht
  `memset`/`memcpy`): Read, Write, Copy über 20 Testgrößen von 16 KiB bis
  2 GiB (inkl. 48 KiB als häufige L1-Obergrenze und 96 MiB als typische
  große-L3-Größe). Copy zählt `2 x Größe` (gelesene plus geschriebene
  Byte), analog zu STREAM und AIDA64. Jeder Punkt ist der Median mehrerer
  Fenster, um Cache-Aufwärmeffekte und Turbo-Boost-Ramp-Ausreißer
  herauszufiltern. Auf CPUs mit AVX-512 laufen die Kernel mit
  512-Bit-Vektoren, sonst mit AVX2 (beim Start gewählt, steht in der
  `Build`-Zeile) - mit 256-Bit-Loads liefert der L1 eines Zen 5 nicht
  mehr als sein L2, die L1-Zeile zeigte dann die Befehlsbreite statt des
  Caches. `--avx2` startet mit den AVX2-Kerneln, der Menüpunkt `[13]`
  schaltet zwischen beiden um - etwa für den Vergleich mit CPUs ohne
  AVX-512.
- **Random-Bandbreite** (Zeigerjagd, mehrere unabhängige Ketten je
  Thread): die nächste Adresse jeder Kette *ist* der gerade geladene Wert,
  im gemessenen Pfad steckt also weder Adressrechnung noch PRNG - begrenzt
  wird der Durchsatz vom Speichersystem selbst. Ketten werden per
  Sattolo-Algorithmus konstruiert (ein einziger Zyklus über alle
  berührten 64-Byte-Blöcke) und liegen inline in den ersten 8 Byte jedes
  Blocks - kein Zusatzspeicher nötig. Prefetching ist konstruktionsbedingt
  unmöglich, und genau das ist der Punkt: gemessen wird echte,
  unverdeckte Memory-Level-Parallelität statt Adressgenerator-Durchsatz.
  - **Ein Kernel je Ebene**: es müssen genug Ketten gleichzeitig unterwegs
    sein, um eine Ebene zu sättigen, und der Kernel selbst darf nicht zur
    Grenze werden. L2 läuft mit allen Ketten-Cursorn in Registern (14
    Ketten bei Read, 13 bei Write, 12 bei Copy), L3 und DRAM mit 32 Ketten
    bei Read und Write und 12 Ketten in Registern bei Copy. `make verify`
    prüft am erzeugten Code, dass die Registerkernel in ihrer heißen
    Schleife keinen Stack-Speicher anfassen.
  - **Zählung**: 64 Byte je Zugriff - die Cache-Zeile, die tatsächlich
    bewegt wird - und 128 bei Copy (eine Zeile gelesen, eine geschrieben).
    Random-Werte sind damit direkt mit den Sequential-Spalten
    vergleichbar.
  - **Keine L1-Werte**: bei vorab bekannten Adressen liefert der L1
    zufällige und fortlaufende Zugriffe gleich schnell, eine eigene
    Random-Bandbreite hat er nicht. Die L1-Zeile und die Sweep-Größen, bei
    denen der Anteil eines Kerns noch in dessen L1 passt, zeigen in den
    Random-Spalten `-`.
- **Latenz-Kurve** (Pointer-Chasing): eine zufällig verkettete Liste wird
  Schritt für Schritt durchlaufen, über 27 Größen von 16 KiB bis 2 GiB -
  macht sichtbar, wo L1 endet, wo L2/L3 beginnen und wo der Sprung in den
  DRAM-Bereich passiert. Immer single-threaded, gepinnt auf den
  bestausgestatteten Kern der größten L3-Domain (größter L2, dann L1, dann
  niedrigste CPU-Nummer) - auf Hybrid-CPUs ein P-Kern, unter Linux und
  Windows derselbe. Die CPU-Nummer steht im Titel der Kurve und im
  CSV-Kopf.
- **Zusammenfassung**: wird eigenständig je Cache-Ebene gemessen statt
  aus der Sweep-Tabelle übernommen, weil deren Aufteilung (Gesamtgröße
  auf alle Threads verteilt) für die privaten L1 und L2 nicht stimmen
  kann. Jede Ebene nutzt die Strategie, die zu ihrem Teilungsverhalten
  passt:
  - **L1, L2**: privater Puffer je *physischem* Kern (zwei SMT-Geschwister
    mit gemeinsamem L1/L2 würden die Ebene überbuchen), Aggregat ist die
    Summe - das Modell von AIDA64 und Intel MLC.
  - **L3**: bei Mehr-CCD-CPUs proportional auf die L3-Domains verteilt,
    jede Domain bei einem Anteil, der zu ihrer eigenen Cache-Größe passt,
    dann auf deren Kerne aufgeteilt.
  - **DRAM**: geteilter Puffer bei der 16-fachen aggregierten L3-Größe,
    damit CPUs mit unterschiedlich großem L3 einen vergleichbaren
    Messpunkt bekommen. Ein kleineres Vielfaches reicht für die
    sequentielle Bandbreite nicht: der Puffer wird zyklisch durchlaufen,
    und ein Teil jeder Runde käme noch aus dem L3.
  - **DRAM NT**: derselbe DRAM-Punkt mit non-temporalen Stores
    (`vmovntdq`), nur Write und Copy. Die übrige Tabelle nutzt bewusst
    durchgehend temporale Stores - non-temporale Stores umgehen den
    Cache, eine mit "L1" beschriftete Zeile würde damit tatsächlich DRAM
    messen. Temporale Stores kosten im DRAM aber etwa doppelt so viel
    Bustraffic je Byte (Read-for-Ownership plus Rückschreiben), DRAM
    Write steht deshalb strukturell bei etwa der Hälfte dessen, was ein
    Werkzeug mit non-temporalen Stores (wie AIDA64) meldet - diese Zeile
    liefert auch diese Zahl, für den direkten Vergleich.
  - **Latenz-Spalte**: unabhängig von den Bandbreitenpuffern, gemessen von
    einem Thread auf dem Latenz-Kern - L1 und L2 bei 75 % der Caches
    *dieses Kerns*, L3 beim Füllgrad des größten L3, DRAM bei der 8-fachen
    aggregierten L3-Größe (die Latenz steigt mit der Puffergröße weiter,
    der Punkt bleibt deshalb dort, wo andere Werkzeuge messen). Der
    Latenzpuffer wird einmal beim Start vor den Bandbreitenpuffern geholt
    und sein Anteil großer Seiten eigens bestimmt; die Zeile unter der
    Tabelle nennt CPU, die vier Größen und diesen Seitenmodus.

  Jede Ebene wird bei 75 % ihrer Größe gemessen statt genau an der
  Grenze, wo ein erheblicher Teil der Zugriffe bereits in die
  darunterliegende Ebene fiele. Der L3 sinkt auf 50 %, wenn einer seiner
  Wege größer ist als eine 2-MiB-Seite (X3D: 6 MiB je Weg): Dann
  entscheidet die physische Lage der Seiten, wie gleichmäßig sich die
  Sets füllen, und bei 75 % laufen bei jedem Start andere Sets über. Die
  L3-Bandbreite ist der Mittelwert über acht Pufferplatzierungen auf
  jeweils eigenen Seiten, weil eine einzelne zwischen den Starts weiter
  streut. Auf einem solchen L3 erreicht jede 2-MiB-Seite nur eine von
  Weg / Seite Gruppen von Sets, ihre Farbe (X3D: drei); Seiten einer
  einzigen Farbe nutzen ein Drittel des Caches. RAMmler sortiert seine
  Seiten deshalb einmal je Lauf nach Farben (per Zeitmessung, unter einer
  Sekunde) und misst jeden L3-Punkt - Latenz, Bandbreite, die L3-Größen
  von Tabellen und Kurve - auf Seiten, die gleichmäßig über die Farben
  verteilt sind. Sonst hinge das Ergebnis davon ab, wohin das
  Betriebssystem die Seiten gelegt hat: Nach einem Stresstest, der den
  Speicher umgewälzt hat, vergibt Windows lange Läufe einer Farbe, und die
  L3-Latenz lag bis zum nächsten Neustart bei 30 statt 10 ns. Ein Hinweis
  unter der Zusammenfassung und `L3 page colours` im CSV-Kopf nennen die
  Sortierung; scheitert sie, versucht RAMmler es nach 2 s einmal neu, und
  scheitert auch das, erscheint eine gelbe Warnung. Die Farbgebung folgt überall der
  Cache-Ebene der Testgröße (L1 grün, L2 cyan, L3 gelb, DRAM orange). Der
  System-Info-Block wird direkt vor der Zusammenfassung wiederholt, damit
  ein Screenshot von nur dem unteren Teil trotzdem den vollständigen
  Hardware-Kontext zeigt.
- **Loaded Latency** (Menü `[8]`, `-s loadlat`): der Pointer-Chasing-
  Latenzkernel von oben, gemessen während Hintergrund-Threads (alle
  physischen Kerne außer dem der Latenzmessung) sequentiell schreiben,
  dann sequentiell lesen - ohne Last, ungedrosselt (100 %) und getaktet
  auf 25/50/75 % der ungedrosselten Bandbreite, je einmal für DRAM und
  für die L3-Domain der Latenzmessung. Jede Stufe ist der Median aus drei
  Starts der Last. Im L3 teilen sich Kette und Hintergrundpuffer das
  L3-Budget je zur Hälfte, damit die Last die Kette nicht verdrängt. Jede
  Stufe zeigt ihr Ziel und die Bandbreite, die die Hintergrund-Threads im
  Messfenster tatsächlich erreichen. Gestaffelt nach Bandbreite statt
  nach Kernzahl, weil schon wenige Kerne den Weg zum Speicher sättigen.
  Methodik angelehnt an Intel MLC. Eigenständiger Modus, nur
  Konsolenausgabe.
- **R/W Ratio Sweep** (Menü `[9]`, `-s rwmix`): sequentielle
  DRAM-Bandbreite bei fünf festen Lese/Schreib-Verhältnissen (100/0,
  75/25, 50/50, 25/75, 0/100), Cacheline-weise (64 Byte) interleaved,
  damit die Messung tatsächlich die Busrichtung wechselt - macht den
  Lese/Schreib-Turnaround-Overhead sichtbar, den isoliertes Read oder
  Write nicht zeigt. Byte-Zählung: einmal pro berührtem Byte, nicht
  `2 x Größe` wie bei Copy. Eigenständiger Modus, nur Konsolenausgabe.
- **Chain Sweep** (Menü `[10]`, `-s chains`): Random Read über die Zahl
  der Ketten je Thread (1, 2, 4, 8, 12, 16, 24, 32, 48, 64) an den L2-,
  L3- und DRAM-Punkten der Zusammenfassung. Eine Kette ist der
  latenzgebundene Fall - jeder Zugriff wartet auf den vorigen; gesättigt
  ist eine Ebene dort, wo ihre Spalte nicht mehr steigt. Aus dieser Reihe
  stammen die festen Kettenzahlen der Random-Kernel, und mit ihr zeigt
  jede Maschine, wo ihr eigenes Plateau liegt. Eigenständiger Modus, nur
  Konsolenausgabe.

## Messstabilität

Bandbreitenwerte sind nur zwischen Läufen unter vergleichbaren
Bedingungen vergleichbar - deshalb misst und meldet das Tool diese
Bedingungen selbst:

- Vor jedem Messpunkt läuft ein ungemessener Vorlauf, der so lange dauert,
  bis sich der Durchsatz nicht mehr verbessert (5-100 ms) und die Kerne
  damit auf stabilem Takt sind, gefolgt von einer Synchronisation aller
  Worker-Threads. Jedes der anschließenden Fenster läuft feste 10 ms
  Wanduhrzeit; ausgegeben wird der Median über 7-11 Fenster. Kurze Fenster
  waren die größte Streuungsquelle - eine Messung von wenigen hundert
  Mikrosekunden liegt vollständig im Boost-Ramp der Kerne.
- Ein Thread, der seine Fenster durch hat, läuft ungemessen weiter, bis
  alle Threads desselben Messpunktes fertig sind. Sonst würde der zuletzt
  fertige Thread bei fallender statt konstanter Konkurrenz messen - im
  Extremfall allein, was auf privaten Ebenen sogar die Cache-Stufe
  wechseln konnte.
- Die Zeile **Governor** (Linux) weist den Frequenzgouverneur aus. Unter
  `powersave`/`schedutil` bestimmt die Hochtaktlatenz das Ergebnis mit,
  `performance` nimmt diese Variable heraus. Mit power-profiles-daemon
  (etwa KDE, GNOME) das Energieprofil auf Höchstleistung stellen
  (Taskleiste oder `powerprofilesctl set performance`) - es überschreibt
  einen von Hand gesetzten Governor. Ohne ihn:
  `sudo cpupower frequency-set -g performance`
- Unter Windows hebt sich der Prozess beim Start selbst auf
  `ABOVE_NORMAL`-Priorität - senkt das Risiko, dass der Scheduler ein
  Messfenster unterbricht. Keine Admin-Rechte nötig, endet automatisch mit
  dem Programm.
- Die **Fensterstreuung** ist der Quartilsabstand (IQR) des Aggregats über
  alle Threads. Der ausgegebene Wert ist ein Median über Fenster und eine
  Summe über Threads, also muss das Maß, das ihn bewertet, gegen einzelne
  Fenster robust sein und auf die Summe schauen. Ein einzelner Thread
  schwankt nahe der Cache-Kapazität um Faktor 5, weil die Threads dort die
  Cache-Residenz tauschen, während das Aggregat konstant bleibt.
- Der CSV-Kopf führt zwei Zeilen: **Typical spread** (Median über alle
  Messpunkte) entscheidet über die Belastbarkeit des Laufs, **Worst
  spread** nennt den unruhigsten Einzelpunkt mit Fundstelle (Testart,
  Operation, Größe). Ab 5 % typischer Streuung erscheint eine Warnung:
  in diesem Lauf hat sich etwas über die Zeit verändert - kommende und
  gehende Fremdlast, ein Taktwechsel, thermische Drosselung. *Gleichmäßige*
  Fremdlast kann dagegen kein Streuungsmaß sehen: sie senkt das Niveau,
  ohne die Fenster ungleicher zu machen. Dafür sind die Governor-Zeile
  und der Vergleich der Werte selbst zuständig.

## Systemanforderungen

- Linux: sysfs lesbar (`/sys/devices/system/cpu/...`, für Cache- und
  Topologie-Erkennung genutzt, mit `sysconf()`-Fallback). Große Seiten
  brauchen keine besondere Einrichtung - `madvise(MADV_HUGEPAGE)` wird
  automatisch angefordert; ob der Kernel sie gewährt, hängt von der
  Transparent-Hugepage-Richtlinie der Distribution ab (siehe Bekannte
  Einschränkungen).
- Windows: Windows 10 oder neuer empfohlen (ANSI-Farbausgabe in der
  Konsole) - läuft auch auf älteren Versionen, dann ggf. mit rohen
  Escape-Codes statt Farben. Große Seiten brauchen Administratorrechte
  plus das Benutzerrecht "Sperren von Seiten im Speicher" ("Lock pages in
  memory"). Die Executable trägt ein Manifest, das die Rechteerhöhung
  automatisch anfordert (UAC-Dialog bei jedem Start). Fehlt dem Konto
  das Recht, bietet RAMmler beim Start an, es einzutragen - ohne lokale
  Sicherheitsrichtlinie, also auch unter Windows Home. Wirksam ist es
  nach einmaligem Ab- und Anmelden; Läufe mit `-y` fragen nie und ändern
  nichts. Ohne das Recht fällt das Tool automatisch auf gewöhnliche
  4-KiB-Seiten zurück (siehe Bekannte Einschränkungen).
- Ausreichend freier RAM für zwei Bandbreitenpuffer von je der
  Größengrenze (Default 2048 MiB, über das Größenargument reduzierbar).
  Benchmark, Summary Test und Summary x5 holen nur, was ihre Messpunkte
  belegen, meist das 16-Fache des gesamten L3 je Puffer; CPUs mit
  L3-Seitenfarben (X3D) behalten die volle Größe.

## Ausgabe-Beispiel (Kurzform)

```
RAMmler <version>  -  RAM Bandwidth & Latency Benchmark

  System
  ├─ CPU         AMD Ryzen 7 9800X3D
  ├─ RAM         96 GiB
  ├─ Kernel      Linux 6.9.1-arch1-1
  ├─ Cache       L1  48 KiB  |  L2   1 MiB  |  L3  96 MiB
  ├─ Threads     16 (auto-detected)
  ├─ Build       x86-64-v3 (AVX2), sequential kernels AVX-512
  ├─ Governor    performance
  ├─ Pages       2 MiB large pages (100% THP)
  └─ Max Alloc   2048 MiB

  ... (Actual Testsettings und Menü wie in der README gezeigt)

  Selection: 0

  Sequential Bandwidth  (full-stream, copy = read+write)
  ...

  System
  ... (identisch zum obigen Block, direkt vor der Zusammenfassung)

  Summary                                      bandwidth in GB/s, latency in ns
────────────────────────────────────────────────────────────────────────────────
                    ───── Sequential ─────    ─────── Random ───────
  Level       Size    Read   Write    Copy      Read   Write    Copy    Latency
────────────────────────────────────────────────────────────────────────────────
  L1        36 KiB  ...
  L2       768 KiB  ...
  L3        48 MiB  ...
  DRAM     1.5 GiB  ...
  DRAM NT  1.5 GiB  ...
────────────────────────────────────────────────────────────────────────────────
  · Bandwidth: copy = read+write; L1/L2 summed over 8 cores; caches filled
    to 75%, L3 to 50% (mean of 8 placements); DRAM = 16x total L3
  · Random: pointer chase, 64 B per access; DRAM NT: non-temporal stores
  · Latency on CPU 0, DRAM at 768 MiB, 2 MiB large pages (100% THP)
  · L3 has 3 page colours: L3 points use pages spread evenly over them
    (1122 pages sorted in 0.8 s)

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
  sequenziellen Werte bei L2/L3-Größen spürbar drückt. Alles unter 90 %
  gilt als `4 KiB pages` mit Hinweis auf Mischbetrieb; Läufe nur mit
  Läufen vergleichbaren Prozentwerts vergleichen.
- **Die Latenz hängt am Seitenmodus ihres eigenen Puffers**, der getrennt
  von der `Pages`-Zeile ausgewiesen wird (in der Latenzzeile unter der
  Zusammenfassung und als `Latency buffer pages` im CSV-Kopf). Ohne große
  Seiten enthalten die Werte oberhalb der TLB-Reichweite Page-Walks; dann
  erscheint eine Warnung, und der Lauf ist nur mit Läufen desselben
  Seitenmodus vergleichbar.
- **Windows-Latenzwerte hängen davon ab, ob große Seiten gewährt wurden**
  (siehe die `Pages`-Zeile). Ohne `SeLockMemoryPrivilege` fällt das Tool
  auf 4-KiB-Seiten zurück, und der L2-TLB aktueller CPUs - typischerweise
  4096 Einträge - deckt dann nur etwa 16 MiB ab; jeder Zugriff darüber
  hinaus kostet zusätzlich einen Page-Walk. Mit großen Seiten sollten
  Windows- und Linux-Latenzkurven eng beieinander liegen; ohne sie nur
  Kurven vergleichen, die unter demselben Seitenmodus aufgenommen wurden
  (sichtbar im CSV-Kopf).
- `MEM_LARGE_PAGES` kann auch bei gewährtem Privileg fehlschlagen, wenn
  der physische Speicher zu fragmentiert ist - wahrscheinlicher, je länger
  das System läuft; dann hilft nur ein Neustart. Die `Pages`-Zeile und
  das CSV-Feld `Pages` melden immer den tatsächlich erreichten Modus,
  nicht den angeforderten, und nennen den Grund für einen Rückfall.
- Die CPU-Topologie-Erkennung (physische Kerne, SMT-Geschwister,
  L3-Domains) kann bei ungewöhnlichen Konfigurationen unvollständig sein
  (z.B. mehr als 64 logische CPUs unter Windows, wo
  `GetLogicalProcessorInformation()` nur die erste Prozessorgruppe
  sieht). Das Tool behandelt dann jede logische CPU als eigenen
  physischen Kern mit einer einzigen L3-Domain; die `Topology`-Zeile im
  System-Block weist das aus, damit es nicht für ein Messergebnis
  gehalten wird.
- Die Kettenzahlen der Random-Kernel sind feste Werte, gewählt aus
  Kettenzahl-Reihen auf drei Kerntypen (Zen 5, Raptor Cove, Gracemont).
  Zu wenige Ketten messen Latenz statt Bandbreite. Auf einer anderen
  Mikroarchitektur kann das Plateau woanders liegen - Chain Sweep (`[10]`)
  zeigt, wo eine bestimmte Maschine sättigt, und ist der erste Lauf,
  falls Random-Werte niedriger ausfallen als erwartet.

## Kommandozeilen-Optionen

Optional - Test-Set (`-s`), Threadzahl (`-t`) und Kernel-Breite
(`--avx2`) lassen sich auch im Menü einstellen; Puffergröße, `-fast`,
`-y`, `--nolog` und `--nopin` gibt es nur als Option. Sie sind vor allem
für Skriptläufe gedacht (unter Windows `RAMmler_v<version>.exe` statt
`./RAMmler`) und lassen sich frei kombinieren, z.B. `-fast 1024`.

```bash
./RAMmler                   # interaktives Menü
./RAMmler 1024              # max. 1 GiB Puffer (z.B. bei wenig freiem RAM)
./RAMmler -fast             # schneller Durchlauf, 0.5s statt 1.5s pro Test
./RAMmler -y                # Menü überspringen, direkt starten (für Skripte)
./RAMmler -s rnd            # Test-Set vorwählen (bench/seq/rnd/lat/dram/sum/sum5/loadlat/rwmix/chains), Menü erscheint trotzdem
./RAMmler -y -s rnd         # vollautomatischer Random-Test-Lauf ohne Interaktion
./RAMmler -s dram           # nur DRAM-Bereich: letzter L3-Punkt + alle DRAM-Größen
./RAMmler -s bench          # Benchmark: RAMmler Score aus Zusammenfassung x3 + Loaded Latency
./RAMmler -s sum            # nur Zusammenfassung, keine Sweep-Tabelle/Latenzkurve
./RAMmler -s sum5           # Zusammenfassung, 5x hintereinander
./RAMmler -s loadlat        # Pointer-Chasing-Latenz unter Hintergrundlast (DRAM + L3)
./RAMmler -s rwmix          # sequentielle DRAM-Bandbreite bei festen Lese/Schreib-Verhältnissen
./RAMmler -s chains         # Random Read über die Kettenzahl (L2, L3, DRAM)
./RAMmler -t 1              # single-threaded (Vergleich/Referenz)
./RAMmler -t 8              # feste Thread-Anzahl statt Auto-Erkennung
./RAMmler --nolog           # keine CSV-Logdateien schreiben
./RAMmler --nopin           # Worker-Threads nicht auf Kerne pinnen
./RAMmler --avx2            # mit AVX2-Sequential-Kernel starten, auch auf CPUs mit AVX-512
./RAMmler --help            # Optionen auflisten und beenden (falsche Optionen enden mit Hinweis)
```

`-y`/`--yes` überspringt das Menü komplett und startet direkt mit dem per
`-s`/`--set` vorgewählten Test-Set (Default `bench`); nach diesem einen Lauf
endet das Programm, statt ins Menü zurückzukehren.

## Build

Nur nötig, wenn man aus dem Quellcode baut - für die normale Nutzung die
Binaries von den [Releases](https://github.com/Jaffech/RAMmler/releases)
nehmen.

```bash
make                  # Linux-Release-Build "RAMmler" (dynamisch)
make static           # voll statisches RAMmler_v<version>_linux - die Datei aus den Releases
                       #   (siehe unten für Systeme mit AVX-512-Systembibliotheken)
make windows          # Cross-Compile via MinGW -> RAMmler_v<version>.exe
make install          # user-lokal (kein sudo): statisches Binary -> ~/.local/bin/RAMmler,
                       #   .desktop-Starter + Icon -> ~/.local/share (Anwendungsmenü)
make uninstall        # diese drei Dateien wieder entfernen
make native           # -march=native, nur für das Maximum auf der eigenen Maschine (siehe unten)
make verify           # objdump-Prüfung: keine memset/memcpy-Rückfaltung, NT-Stores vorhanden,
                       #   Random-Registerkernel ohne Stack-Zugriff
make debug            # -O0 -g
```

`PREFIX` überschreibt das Installationsziel (`make install PREFIX=/usr/local`
mit `sudo` für eine systemweite Installation). Manuell heißt das: Binary
nach `~/.local/bin/RAMmler` und `assets/RAMmler.desktop` nach
`~/.local/share/applications/` kopieren - Dateimanager hängen an ein
doppelgeklicktes Binary kein Terminal an, deshalb steht in der
`.desktop`-Datei `Terminal=true`.

Zwei Flags sind verhaltensrelevant und müssen in **jedem** Build-Ziel
gesetzt sein - fehlt eines, misst dieses Ziel etwas anderes, ohne dass
man es der Ausgabe ansieht:

- **`-march=x86-64-v3`** - Basis des ganzen Binaries; die
  Sequential-Kernel werden vom Compiler vektorisiert, der Level bestimmt
  damit ihre Zugriffsbreite (AVX2: 256 Bit). Bewusst **nicht**
  `v4`/AVX-512: Intels 12. bis 14. Generation hat es deaktiviert, ein
  v4-Binary startet dort nicht. Die 512-Bit-Varianten der
  Sequential-Kernel werden je Funktion übersetzt und nur auf CPUs mit
  AVX-512 zur Laufzeit gewählt.
- **`-fno-tree-loop-distribute-patterns`** - ohne dieses Flag darf `-O3`
  die Write-/Copy-Kernel zu `memset()`/`memcpy()`-Aufrufen zurückfalten,
  gemessen würde dann die libc statt des Speichers. `make verify` prüft
  das.

Werte von `make native` sind nur mit ebenso gebauten Binaries
vergleichbar; der tatsächlich verwendete Level steht im System-Block
(`Build x86-64-v3 (AVX2)`). Für den Cross-Compile nicht `-march=native`
verwenden - das würde die Fähigkeiten der Build-Maschine einbacken und bei
abweichender CPU einen Illegal-Instruction-Crash riskieren.

Ein statisches Binary enthält die C-Bibliothek des Baurechners. Ist die
selbst für einen höheren ISA-Level übersetzt als RAMmler - CachyOS mit den
`v4`/`znver4`-Repos liefert sie mit AVX-512 aus -, startet das Ergebnis
auf einer CPU ohne AVX-512 nicht, gleich mit welchen Flags RAMmler selbst
gebaut wird. Auf einem solchen System einmal `bash misc/static_libs.sh`
ausführen (und nach jedem glibc- oder gcc-Update erneut): das Skript holt
die x86-64-v3-Fassung der installierten glibc- und gcc-Version, prüft
Prüfsumme und Signatur und entpackt die statischen Bibliotheken nach
`toolchain/x86-64-v3/`. Am System wird nichts installiert. `make static`
linkt gegen diesen Ordner, sobald er existiert, und bricht in jedem Fall
ab, wenn das fertige Binary AVX-512 außerhalb zur Laufzeit gewählter
Varianten enthält. Auf Distributionen mit generischen Paketen ist das
Skript nicht nötig.
