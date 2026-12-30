# RAMmler

<p align="center">
  <img src="../assets/RAMmler_logo.png" alt="RAMmler Logo" width="500">
</p>

*English version: [README.md](../README.md)*

RAM-Bandbreiten- und Latenz-Benchmark für Linux und Windows, im Stil von
AIDA64: Sequential- und Random-Bandbreite (Read/Write/Copy) von 16 KiB bis
2 GiB, eine Latenz-Kurve per Pointer-Chasing und eine Zusammenfassung je
Cache-Ebene (L1/L2/L3/DRAM). Die Bandbreitentests laufen Multi-Threaded,
gepinnt auf physische Kerne. Cache-Größen und CPU-Topologie werden zur
Laufzeit erkannt, die Messpunkte passen also zu jeder CPU - 32 oder
48 KiB L1, 8 oder 24 Kerne, ein oder mehrere CCDs. Der **Benchmark**
fasst alles zu einer Zahl zusammen, dem **RAMmler Score**.

Diese README enthält, was ein Lauf braucht. Alles Weitere (Score im
Detail, CSV-Format, Messmethode, bekannte Einschränkungen, Build) steht in
**[misc/Details_de.md](Details_de.md)**.

> **Status: vor 1.0.** Ein Minor-Versionssprung kann weiterhin die
> Mess-Semantik ändern (der Changelog nennt, was sich geändert hat und
> warum). Werte sind über eine Minor-Versionsgrenze hinweg **nicht**
> vergleichbar, sofern der Changelog-Eintrag nichts anderes sagt.

## Unterstützen

RAMmler ist kostenlos und quelloffen. Wenn dir das Programm nützt, kannst du
die Entwicklung unterstützen: <a href="https://ko-fi.com/jaffech"><img src="https://storage.ko-fi.com/cdn/kofi2.png?v=6" alt="RAMmler auf Ko-fi unterstützen" height="36" align="absmiddle"></a><br>
Das ist völlig freiwillig; alle Funktionen stehen so oder so zur Verfügung.

## Verwendung

Das Binary für die eigene Plattform von den
[Releases](https://github.com/Jaffech/RAMmler/releases) laden - je eine
Datei, nichts zu installieren:

```
RAMmler_v<version>.exe      (Windows: doppelklicken)
RAMmler_v<version>_linux    (Linux: chmod +x, dann in einem Terminal starten,
                             z.B. Rechtsklick -> "In Konsole öffnen")
```

Einzige CPU-Voraussetzung ist **AVX2**: jedes AMD Zen (Ryzen 1000 und
neuer) und Intel Core ab Haswell (2013); vielen Pentium- und
Celeron-Modellen fehlt es.

Das Linux-Binary ist voll statisch und hat keine Abhängigkeiten. Die
Binaries sind nicht signiert: Beim ersten Start warnt Windows SmartScreen
womöglich ("Weitere Informationen" -> "Trotzdem ausführen"), und
Defenders ML-Heuristik meldet unsignierte, statisch gelinkte
MinGW-Builds vereinzelt als Trojaner (etwa `Trojan:Win32/Wacatac`). Das
hängt am Hash der Datei, nicht an ihrem Code. Im Zweifel selbst aus den
Quellen bauen ([Build](Details_de.md#build)).

Alles wird im Menü des Programms eingestellt:

```
  Actual Testsettings
  ├─ Test Set    Benchmark
  └─ Sections    Summary x3 + R/W Mix + Loaded Latency + Score

  Test Sets
  --------------------------------------------------------------------------
  [1] Benchmark         Score: summary x3 (median) + R/W mix + loaded latency
  [2] Sequential Test   Sequential read/write/copy bandwidth
  [3] Random Test       Random read/write/copy bandwidth
  [4] Latency Test      Pointer-chasing latency curve
  [5] DRAM Test         Sequential + Random + latency, DRAM range only
  [6] Summary Test      Summary block only (no sweep table, no latency curve)
  [7] Summary x5        Summary block, repeated 5x back-to-back
  [8] Loaded Latency    Latency under background memory load (DRAM + L3)
  [9] R/W Ratio Sweep   Sequential bandwidth at fixed read/write ratios (DRAM)
  [10] Chain Sweep      Random read over the chain count (L2, L3, DRAM)

  Tools
  --------------------------------------------------------------------------
  [11] Thread Count         Change worker thread count for this run
  [12] Score List           Known systems and your last Benchmarks
  [13] Kernel Width         AVX-512 (switch to AVX2)

  Control
  --------------------------------------------------------------------------
  [0] Start Test

  Selection:
```

`[1]`-`[10]` wählen das Test-Set, `[11]` ändert die Threadzahl, `[12]`
zeigt die Score-Liste, `[13]` schaltet die Sequential-Kernel zwischen
AVX-512 und AVX2 um (nur auf CPUs mit AVX-512 sichtbar), `[0]` startet
den Lauf. Das Ergebnis bleibt stehen, bis Enter gedrückt wird, danach
kommt das Menü mit denselben Einstellungen zurück (Bildschirm und
Scrollback werden dabei geleert - die CSV-Logs behalten das Ergebnis).
Beenden: Fenster schließen oder Strg+C.

## Test-Sets

- **Benchmark** `[1]`: der RAMmler Score in rund zwei Minuten (siehe
  unten).
- **Sequential, Random, Latency Test** `[2]`-`[4]`: eine Messart über
  den ganzen Größenbereich, dazu die Zusammenfassung je Cache-Ebene.
  Latency Test holt keinen Bandbreitenpuffer und läuft damit auch bei
  wenig freiem RAM.
- **DRAM Test** `[5]`: Sweep-Tabelle und Latenzkurve ab der letzten
  Cache-Größe; die Zusammenfassung zeigt nur DRAM und DRAM NT.
- **Summary Test** `[6]`: nur die Zusammenfassung, ohne Sweep-Tabelle und
  Latenzkurve. **Summary x5** `[7]` wiederholt sie fünfmal und ergänzt
  den Mittelwert - zeigt, wie stark ein einzelner Lauf noch schwankt.
- **Loaded Latency** `[8]`: DRAM- und L3-Latenz, während die übrigen
  Kerne schreiben, dann lesen, bei 25/50/75/100 % ihrer Bandbreite.
- **R/W Ratio Sweep** `[9]`: DRAM-Bandbreite mit je Cacheline gemischtem
  Lesen und Schreiben.
- **Chain Sweep** `[10]`: Random Read über die Zahl der Ketten - zeigt,
  wo eine Ebene sättigt; der erste Lauf, falls Random-Werte niedrig
  wirken.

`[8]`-`[10]` geben nur auf der Konsole aus und schreiben kein CSV. Was
jeder Wert bedeutet und wie er gemessen wird:
[Was gemessen wird](Details_de.md#was-gemessen-wird).

## Benchmark und RAMmler Score

Der Benchmark misst die Zusammenfassung dreimal und nimmt je Messwert den
Median, danach die DRAM-Bandbreite bei gemischten Lese/Schreib-
Verhältnissen und die DRAM-Latenz unter Schreib- und Leselast. Der Score
ist ein gewichtetes geometrisches Mittel gegen ein Referenzsystem
(1000 Punkte): 75 % DRAM, 25 % Caches, ausgewiesen als Gesamt-, DRAM-
und Cache-Score.

Unter dem Score steht das eigene System in einem eigenen Block, zusammen
mit den letzten drei Benchmarks derselben CPU und der Abweichung zum
neuesten. `S` + Enter nach dem Lauf oder jederzeit `[12] Score List`
zeigt die Liste bekannter Systeme. Eine CSV-Datei
(`summary_logs/RAMmler_TTMMJJ_HHMM_bench.csv`) enthält alle Läufe und
jede Score-Komponente.

**Offiziell** ist ein Score nur mit den Standardeinstellungen -
manuelle Threadzahl, `--nopin`, `--avx2`/Kernel Width, `-fast`, eine
kleinere Größengrenze oder ein Lauf ohne große Seiten markieren ihn als
`unofficial`. Scores sind nur innerhalb derselben Score-Version
vergleichbar (steht unter dem Score). Gewichte und ihre Gründe:
[Benchmark und RAMmler Score](Details_de.md#benchmark-und-rammler-score).

## Vergleichbare Ergebnisse

- **Ruhendes System**: gleichmäßige Fremdlast senkt die Werte, ohne die
  Streuungswarnung auszulösen.
- **Energieprofil Höchstleistung** (Linux): die `Governor`-Zeile sollte
  `performance` zeigen. Mit power-profiles-daemon (etwa KDE, GNOME) das
  Energieprofil auf Höchstleistung stellen (Taskleiste oder
  `powerprofilesctl set performance`) - es überschreibt einen von Hand
  gesetzten Governor. Ohne ihn:
  `sudo cpupower frequency-set -g performance`
- **Große Seiten**: die `Pages`-Zeile zeigt den tatsächlich gewährten
  Anteil. Linux fordert sie automatisch an. Unter Windows fragt die
  `.exe` bei jedem Start nach Administratorrechten; fehlt dem Konto das
  Recht "Sperren von Seiten im Speicher", bietet RAMmler an, es
  einzutragen (auch unter Windows Home), wirksam nach einmaligem Ab- und
  Anmelden. Ohne große Seiten nur Läufe desselben Seitenmodus
  vergleichen.
- **Streuungswarnung** (ab 5 % typischer Streuung): während des Laufs
  hat sich etwas verändert - Fremdlast, ein Taktwechsel, Drosselung. Lauf
  wiederholen.

## Ergebnisse und Logs

Nach jedem Lauf wird die Zusammenfassung als CSV nach `summary_logs/`
geschrieben, die komplette Messreihe (Sweep-Tabelle, Latenzkurve,
Zusammenfassung) nach `complete_logs/` - `;` mit Dezimalkomma, das Excel
und LibreOffice bei deutscher Gebietsschema-Einstellung direkt als
Zahlen einlesen. Beide tragen einen Kopf mit CPU, Caches, Seitenmodus und
Testeinstellungen. `--nolog` schaltet sie ab. Format:
[CSV-Protokollierung](Details_de.md#csv-protokollierung).

## Kommandozeilen-Optionen

Ein normaler Lauf wird ganz im Menü eingestellt. Für Skriptläufe (`-y`,
`-s <Set>`, `-t <Threads>`, Puffergröße, `--nolog`, ...) siehe
[Kommandozeilen-Optionen](Details_de.md#kommandozeilen-optionen).

## Lizenz

RAMmler steht unter der Apache-Lizenz 2.0. Der vollständige Text liegt im
Repository-Wurzelverzeichnis in `LICENSE`, der Copyright- und
Attributionshinweis in `NOTICE`. Der Quellbaum bindet keinen
Fremdcode ein; die Release-Binaries enthalten Laufzeitbibliotheken, deren
Lizenzhinweise in `misc/` liegen:
- Windows: [MinGW-w64-Runtime](COPYING.MinGW-w64-runtime.txt) und
  [winpthreads](COPYING.winpthreads.txt)
- Linux: glibc ([LGPL 2.1](COPYING.glibc-LGPL-2.1.txt) und
  [weitere Hinweise](COPYING.glibc-LICENSES.txt))

---

*Entwickelt mit Unterstützung von Claude (Anthropic).*
