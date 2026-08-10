# FG-Skalierung: Mess-Playbook (zu Addendum 22)

Ziel: Die Frage „Wo verliert die Kette die Zeit?" mit Zahlen pro Pipeline-Stufe
beantworten. Grundlage ist die `[FG-time]`-Zeile des Builds vom 2026-08-10
(Addendum 22.4) plus PresentMon als externe Ground Truth.

**Eiserne Regeln:** Eine Variable pro Lauf. Identische Szene (gleicher Standort,
gleiche Kameraausrichtung, nicht bewegen), je 60 s Messfenster nach dem Einrasten
der Interpolation (`interpolation state changed … to enabled` bzw. presented/sample = 2
im Heartbeat). Alle Kommandos sind **PowerShell** (aus dem Repo-Verzeichnis heraus).
Nach jedem Lauf das Diag-Log wegkopieren, bevor der nächste Start es überschreibt —
`M0` durch die jeweilige Lauf-Nummer ersetzen:

```powershell
Copy-Item "C:\XboxGames\Beast of Reincarnation\Content\BeastOfReincarnation\Binaries\WinGDK\BeastOfReincarnationFix.diag.log" "docs\logs\M0.diag.log"
```

## 0. Einmalige Vorbereitung

1. **PresentMon (Intel, CLI)** liegt unter `C:\Tools\PresentMon-2.3.1-x64.exe`
   (von <https://github.com/GameTechDev/PresentMon/releases>).
2. Capture-Kommando, 60 s (Prozessfilter reicht, kein Hotkey nötig). ETW-Capture
   braucht erhöhte Rechte — `--restart_as_admin` holt den UAC-Prompt selbst ein.
   Vor jedem Lauf `M0` im Dateinamen anpassen; das Kommando erst absetzen, wenn
   die Szene steht, dann laufen die 60 s synchron zum Messfenster:

```powershell
& "C:\Tools\PresentMon-2.3.1-x64.exe" --process_name BeastOfReincarnation-WinGDK-Shipping.exe --output_file C:\Tools\fg_M0.csv --timed 60 --terminate_after_timed --v1_metrics --restart_as_admin
```

   `--v1_metrics` liefert die klassischen Spalten `MsBetweenPresents`,
   `MsInPresentAPI`, `MsUntilRenderComplete`, `MsUntilDisplayed`,
   `MsBetweenDisplayChange`. Achtung bei der Interpretation mit FG: PresentMon sieht
   die **echten** Presents von sl.dlss_g (2 pro gerendertem Frame), nicht den
   Proxy-Present des Spiels — die Client-Sicht liefert unsere `[FG-time]`-Zeile.
3. INI-Basiszustand für alle Läufe (Abweichungen stehen beim jeweiligen Lauf):
   `[DLSSG] ReflexFpsLimit = 0`, `ReflexBoost = false` — der Feldlauf vom 13:49 fuhr
   115+Boost, das ist eine eigene Variable (M8). Alles andere bleibt wie deployt.
4. Task-Manager → Leistung → CPU → Rechtsklick „Diagramm ändern in → Logische
   Prozessoren" offen lassen (Zweitmonitor): grobe Sichtkontrolle, ob EIN Kern klebt.
   Die präzise Zahl steht ohnehin in `[FG-time]` (`core max`).

## 1. Die Läufe (in dieser Reihenfolge)

| Nr. | Variable | Erwartete Antwort |
|---|---|---|
| **M0** | Baseline: FG an, Limit 0, Boost aus | Die Zerlegung: dominiert `present` oder `gap`? Summe konsistent mit Base-Rate? |
| **M1** | Wie M0, FG per Overlay AUS (gleiche Szene) | `present`-Bucket ohne FG = Referenzkosten; Differenz zu M0 = FG-Preis pro Frame |
| **M3** | `[DLSSG] SlApplicationId = 0x0F71CA1E` | Kippen „buffers 2 (requested 3)"→6 und „NGX feature supports 1"→5? Wenn ja: Base-Rate-Delta zu M0 |
| **M4** | nur falls M3 die Puffer-Zeile NICHT kippt: zusätzlich `SlSetFeatureLoaded = true` | dito |
| **M2** | `[DLSSG] TagHudLess = false` | Sinkt `present` p95? (Referenz lief mit nur 2 Tags) |
| **M6** | `[DLSSG] NullTags = false` | dito, kleinerer Effekt erwartet |
| **M7** | `[DLSSG] EnableReflex = false` | Richtungstest: steckt Zeit in der Reflex-Kette? (FG kann dabei eFailReflexNotDetected melden — nur Richtung, kein Endurteil) |
| **M8** | `ReflexFpsLimit = 115`, `ReflexBoost = true` (= Feldkonfig 13:49) | Reproduziert das 62-fps-Plateau? Sitzt es im `sleep`- oder im `present`-Bucket? |
| **M5** | `[DLSSG] RenderSubmitMarkers = false` | Ändert die Marker-Geometrie Pacing/Rate? |
| **M9** | `[Compat] LoadReShade = false` | ReShade-Anteil im `present`-Bucket |
| **M10** | HAGS umschalten (Windows-Einstellung → Grafik → Standardgrafikeinstellungen, Neustart!) | GPU-Scheduling-Anteil |
| **M11** | Kontroll-Experiment OptiScaler in derselben Szene | Liefert OptiFG/DLSSG-Backend dieselben ~118 presented → Verlust inhärent; deutlich mehr → unsere Integration |

Jeder Lauf: 60 s stehen, parallel PresentMon-Capture, danach Log sichern und INI-Änderung
zurücknehmen (eine Variable!).

## 2. Ablesen: die drei Kernfragen

Aus jedem Log die stabilen `[FG-time]`-Zeilen des Messfensters (nicht die
Einschwing-Sekunden) und die `real rendered frames/s`-Zeilen ziehen.

1. **Wo ist die Zeit?** `gap + submit + present + post ≈ 1000/BaseRate` ms.
   - `present` dominiert (≥ 30 % der Frametime) → sl.dlss_g/Pacing. Weiter mit M2/M3/M9;
     bleibt es → inhärent, Quantifizierung für die Release-Notes.
   - `gap` dominiert und `present` klein → das Spiel produziert nicht schneller
     (CPU-Renderpfad). Weiter mit `core max` und ggf. WPR.
   - `sleep` im ms-Bereich → Limiter/Reflex-Pacing (M7/M8 vergleichen).
   - `submit` > 200 µs → unser eigener Anteil ist real; Subserien sagen, welcher Call.
2. **Spin oder Block?** `thread busy` hoch bei großem `present` → sl.dlss_g spinnt auf
   dem Thread (HAGS-Test M10 relevant). Niedrig → er wartet (Flip-Slots/Fences —
   Puffer-Ring-Test M3 relevant).
3. **Versteckter Kern?** `core max ≥ 95 %` über mehrere Sekunden → Kernsättigung
   bestätigt; welcher Thread, klärt dann ein 30-s-WPR-Trace
   (`wpr -start CPU -filemode`, Szene, `wpr -stop fg.etl`).

PresentMon-Gegenprobe: `MsBetweenPresents`-Histogramm (Pacing-Qualität: eng = gepaced),
`MsInPresentAPI` (Zeit in den echten Presents), `MsUntilRenderComplete` (GPU-Nachlauf).
Bimodales `MsBetweenPresents` (kurz/lang alternierend) = ungleichmäßiges 2x-Pacing.

## 3. Buchführung

Ergebnisse als Tabelle in Addendum 23 eintragen: pro Lauf Base-Rate, presented,
`gap/submit/present/post` p50/p95, `sleep`, `thread busy`, `core max`, plus die eine
Struktur-Zeile (buffers N, supports N). Erst wenn M0–M3 gelaufen sind, über Fixes
entscheiden — nicht vorher patchen.
