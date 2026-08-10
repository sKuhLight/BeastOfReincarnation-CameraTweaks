# Auftrag: Warum skaliert DLSS Frame Generation nicht? (Performance-Tiefenanalyse)

Du arbeitest im Repo `C:\Users\pasca\Documents\repositorys\BoR\BeastOfReincarnationFix` (Branch `main`). Der Mod ist ein funktionierender, selbst gebauter DLSS-Frame-Generation-Port für **Beast of Reincarnation** (UE5, WinGDK/Game-Pass-Build 1.0.7). FG läuft stabil, glitchfrei, attacht automatisch. **Das eine ungelöste Problem: Die Framerate mit FG ist deutlich niedriger, als GPU- und CPU-Auslastung erklären.**

## Das Symptom (Feldmessung, reproduzierbar)

- Setup: RTX 4070 Ti (12 GB), 5120x1440 @ 240 Hz G-Sync, Treiber 610.74.
- Beispiel-Messpunkt: **~80 FPS presented mit FG aktiv, GPU 75–85 %, CPU-Gesamt ~30 %.** Weder GPU noch CPU sind gesättigt — trotzdem skaliert es nicht höher.
- Weitere Messpunkte: Quality-Mode ohne FG 80–84 → mit FG 115–118 (nur +43 %). UltraPerformance ohne FG 100–110 → mit FG ~112–117. Base-Rate fällt mit FG immer um ~25–40 %.
- FG ist 2x (Treiber meldet numFramesToGenerateMax = 1 auf dieser NGX-Identität).

## Was bereits ausgeschlossen wurde (nicht erneut untersuchen)

1. **Reflex-FPS-Limiter**: paced Presents statt Renders — gefixt (Intervall wird durch Multiplier+1 geteilt), mit Limit 0 gegengetestet.
2. **VRAM-Druck**: Sampler-Messung max. 10,97/12 GB, nie >11,5.
3. **Overlay-Fence-Waits im Present-Pfad**: entfernt (Skip statt Wait).
4. **Reflex-Marker-Abrisse**: Marker-only-Pfad hält die Kette durch Evaluate-Dürren; keine `ReflexNotDetected`-Fehler mehr.
5. **ReShade-Stalls**: Mod läuft als `dxgi.dll`-Proxy und chainloadet ReShade selbst (`ReShade64.dll`); die früheren periodischen 50–450-ms-Stalls sind weg.
6. **Engine-Parallel-CVars**: Survey zeigt, alle UE5-RHI-/Parallel-Schalter sind ab Werk optimal (nur `r.ParallelShadowsNonWholeScene=0` und `r.GTSyncType=0` waren Deltas).
7. **Preset-Kosten**: K ist auf der 310.7 empirisch der schnellste UND schönste Preset (L und E sind langsamer).

## Architektur-Kurzfassung (Details in docs/windgk_dlssg_investigation.md)

- Kette: Spiel → Mod (`dxgi.dll`, Streamline 2.12 via `slUpgradeInterface`) → ReShade64 → System-DXGI.
- Fütterung: NGX-`EvaluateFeature`-Detour liest Depth/MVecs/Jitter des Spiel-DLSS; Submission (Token, 5 Tags, Constants, `slDLSSGSetOptions` jede Frame, PCL-Present-Marker, `slReflexSleep`) aus dem Present-Detour der Proxy-Swapchain (`SubmitFromPresent`).
- `queueParallelismMode = eBlockPresentingClientQueue` (hart verdrahtet — einzige D3D12-Option laut sl_dlss_g.h; OptiScaler macht es identisch).
- sl.dlss_g paced die Presents selbst (dlfgPresent) und nutzt Hardware Flip Metering (WARN-Zeilen `flipMetering setFlipConfig FC feedback` im Log).
- Instrumente im Mod: `[FG-hb]`-Heartbeat (pro auffälliger Sekunde: Presents, Frame-Daten, Gaps, Token-Indizes, DLSSG presented/sample), periodische `[BoR][NGX]`-Zeile (Evaluates/Tokens/Tags/Optionen + `real rendered frames/s`), Status-Poller (slDLSSGGetState alle 500 ms), Diag-Log mit komplettem Streamline-Log (`[BoR][SL-log]`).

## Der Verdacht

Eine **Pipeline-Serialisierung** zwischen Game-Thread → Render-Thread → SL-Composition → paced Present, in der jeder Schritt auf den nächsten wartet, statt zu überlappen — dann limitiert die Summe der Latenzen die Rate, obwohl keine Ressource ausgelastet ist. Kandidaten: das dlfg-Present-Pacing (blockiert die Client-Queue), `slReflexSleep`-Platzierung (mit Limit am Frame-Anfang, ohne am Present-Ende), Flip-Metering-Renegotiation, ein einzelner gesättigter CPU-Kern (Gesamt-30 % können einen 100 %-Kern verstecken!), oder GPU-Scheduling (HAGS).

## Methodische Vorgaben

1. **Erst messen, dann ändern.** Ground Truth für Frame-Pacing ist **PresentMon** (Intel, CLI) — Capture je 60 s ohne FG / mit FG in identischer Szene: MsBetweenPresents-Histogramm, MsUntilRenderComplete, MsInPresentAPI. Dazu **per-Kern-CPU** (nicht Gesamt-%): Windows Performance Recorder oder zumindest Task-Manager-Kernansicht — ist EIN Kern bei ~100 %?
2. **Kontroll-Experiment OptiScaler**: Das Referenz-Repo liegt lokal (`C:\Users\pasca\Documents\repositorys\OptiScaler`) und OptiScalers FG lief auf diesem Spiel nachweislich (Log-Archiv `docs/logs/OptiScaler-reference-*.log.gz`). Wenn OptiFG in derselben Szene dieselben ~118 presented liefert, ist der Verlust inhärent (sl.dlss_g/Spiel); liefert es deutlich mehr, lässt UNSERE Integration Leistung liegen → dann Differenzanalyse der Optionen/Pfade.
3. **Eine Variable pro Test.** Vorhandene A/B-Schalter nutzen: `[DLSSG]` PresentMarkers, SubmitFromPresent, OptionsEveryFrame, FrameTokenMode, ReflexFpsLimit (0 vs. gesetzt — Sleep-Platzierung wechselt!), `[Compat] LoadReShade=false`, HAGS an/aus (Windows-Einstellung).
4. **Mikro-Messung des Mod-Anteils**: p95-µs des eigenen Present-Pfads in den Heartbeat einbauen, um den Mod als Kostenfaktor zu beziffern (erwartet: <100 µs, dann abhaken).
5. Für Implementierungsarbeiten: Opus-Subagents nutzen, Review durch den Hauptchat; nichts committen ohne sauberen Build (Build: `build\dlssg\build_mod.bat`, cl-Kommando im Skript; Deploy: `build\dlssg\BeastOfReincarnationFix.asi` als `dxgi.dll` nach `C:\Users\pasca\Documents\BoRMods\DLSSFGFix\` kopieren — Hardlink zum Spielordner, nur bei geschlossenem Spiel).

## Ziel

Eine belegte Antwort auf: **Wo verliert die Kette die Zeit?** (Blasen-Diagramm/Zahlen pro Pipeline-Stufe), und falls behebbar: der Fix. Falls inhärent (sl.dlss_g-Pacing): eine ehrliche Quantifizierung als Doku für die Release-Notes.
