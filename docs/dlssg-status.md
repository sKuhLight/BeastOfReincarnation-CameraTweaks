# DLSS-G-Port — Stand 2026-08-09 (nach Addendum 20)

Kurzfassung. Die ausführliche Beweisführung steht in `windgk_dlssg_investigation.md`;
der aktuelle Stand ist **Addendum 20** (Mechanismus per Disassembly aufgeklärt, Fix
gebaut und deployt, **Testlauf steht aus**). Addenda 7–19 sind die Sitzung davor.

## Das Ergebnis von Addendum 20 in drei Sätzen

1. **Warum nichts generiert wurde:** `sl.dlss_g`'s `presentCommon` null-initialisiert
   seine Per-Present-Options auf `mode = eOff` und füllt sie per frame-genauem Lookup;
   wir sendeten `slDLSSGSetOptions` nur **einmal** (bei Änderung), beide funktionierenden
   Referenzen senden es **jeden Frame**. Ein Lookup-Miss heißt still „aus" — ohne
   Fehlerbit, denn ein „interpoliert nicht"-Bit existiert nicht und der Status wird erst
   ab Frame 100 gefüllt.
2. **Die 2-vs-6-Puffer-Frage ist gelöst und war nie das Gate:**
   `buffers = min(maxNumFramesToGenerate + 1, 6)`; der Wert hängt allein an der
   NGX-Capability `DLSSG.MultiFrameCountMax`, die bei uns vom fälschlich geladenen
   **OTA-2.11-sl.common** beantwortet wurde (Header-Default `eLoadDownloadedPlugins`).
   Die Puffer-Anzahl wird nirgends als Freigabebedingung geprüft.
3. **Zweite Pflichtlücke:** die vom Guide geforderten `ePresentStart`/`ePresentEnd`-Marker
   (plus `slReflexSleep` nach dem Present) fehlten komplett; beide Referenzen senden sie.

## Was dafür geändert wurde (gebaut 12:06, deployt nach BoRMods + Sync)

Alle Schalter in `[DLSSG]`, Defaults = Referenzverhalten:

| Schalter | Default | Wirkung |
|---|---|---|
| `OptionsEveryFrame` | true | `slDLSSGSetOptions` pro Frame; gezählt als `options` in der [BoR][NGX]-Zeile |
| `PresentMarkers` | true | `ePresentStart` vor, `ePresentEnd` + `slReflexSleep` nach dem Original-Present, gleicher Token wie Tags/Constants |
| `RequestVramEstimate` | false | kein `eRequestVRAMEstimate` mehr; VRAM-Anzeige 0 ist **kein** Fehlersignal |
| `SlNoOta` | true | `eAllowOTA \| eLoadDownloadedPlugins` aus den slInit-Flags — kein OTA-2.11-Mischbetrieb mehr |
| `SlManualHookingFlag` | true | `eUseManualHooking` (beide Referenzen setzen es) |
| `SlLoadDlssFeature` | false | `kFeatureDLSS` nicht mehr laden (Upscaler läuft über Spiel-NGX) |

Ohne Schalter: `slReflexSetOptions(eOff)` einmal direkt nach `slSetD3DDevice`
(OptiScaler-Muster).

## Der nächste Lauf — Checkliste (Details: Addendum 20.7)

Testbedingung: DLSS im Menü wählen, Spielfenster im **Vordergrund** lassen (verstecktes
Gate: `shouldInterpolate` prüft das Vordergrundfenster — still!), ~60 s weiterspielen.

1. OTA aus? → `eLoadDownloadedPlugins flag not passed`, kein `Searching for OTA'd plugins`.
2. Capability? → `Multi-frame supported, max generated frames N` (dann `buffers 6`) oder
   die Warnzeile (dann `buffers 2`). **Beides unkritisch für die Generierung.**
3. **Die Antwort:** `interpolation state changed from disabled to enabled` +
   `FRAMES PRESENTED` ≥ 2 pro Sample. `options` muss in der [BoR][NGX]-Zeile mit `tagged`
   mitlaufen.
4. `Repeated slDLSSGSetOptions() call for the frame` → Doppelsendung, Implementierung prüfen.
5. Generiert, aber ruckelig → Simulation-Marker nachrüsten (bewusst noch nicht drin).

## Widerlegte Hypothesen

Nicht erneut verfolgen. 1–12 kosteten je einen Spielstart, 13–16 stammen aus der
statischen Analyse (Addendum 20):

| # | Hypothese | Widerlegt durch |
|---|---|---|
| 1 | Spiel fordert zu wenige Backbuffer an | Es fordert selbst 3 an; unsere Korrektur war ein No-Op |
| 2 | `eFailGetCurrentBackBufferIndexNotCalled` | Wird pro Frame gerufen; das Bit war nie gesetzt |
| 3 | DWM-Komposition statt Independent Flip | `iFlip 1` und `iFlip 0` beide ohne Unterschied |
| 4 | VSync-Inkonsistenz (`RSYNC: Inconsistency`) | Profil gesetzt, Fehler weg, Ergebnis gleich |
| 5 | Legacy-`CreateSwapChain` statt `CreateSwapChainForHwnd` | Referenz benutzt ebenfalls den Legacy-Pfad |
| 6 | Submission zu früh (NGX statt Present) | Umgestellt, Reihenfolge belegt, Ergebnis gleich |
| 7 | Falsch behauptete Optionsfelder | Korrigiert (waren wirklich falsch), Ergebnis gleich |
| 8 | Fehlendes Device | Gefunden und behoben, Ergebnis gleich |
| 9 | Factory-Route (interpose statt upgrade) | Umgestellt, SL loggt das Upgrade, Ergebnis gleich |
| 10 | Early-Enable vor der Swapchain | Abgeschaltet, Ergebnis gleich |
| 11 | Device über Agility-SDK / `ID3D12DeviceFactory` | Die IIDs sind DRED, nicht Device-Erzeugung |
| 12 | Backbuffer-Anzahl erzwingen (6) | **Stürzt ab** (OOB im Spiel) und SL legt trotzdem 2 an |
| 13 | 2 statt 6 native Puffer blockieren FG | Disassembly: Puffer-Anzahl wird nirgends als Gate gelesen |
| 14 | „FG-Puffer alloziert und sofort frei" = Fehlersignal | Referenzlauf zeigt exakt dasselbe Muster |
| 15 | Device-Übergabe bei Swapchain-Erstellung ist zu spät (Add. 16) | NativeDLSSG macht es genauso und generiert |
| 16 | `DLSSGStatus == 0` / VRAM 0 heißt „alles ok" bzw. „kaputt" | Kein Not-Interpolating-Bit; Status erst ab Frame 100; VRAM nur mit Flag |

## Was funktioniert und nicht kaputtgehen darf

- **Reflex** (`eLowLatency` + `slReflexSleep` pro Frame, `SetMaximumFrameLatency` = 1) —
  spürbarer Gewinn auch ohne FG. Der Sleep sitzt mit `PresentMarkers = true` jetzt NACH
  dem Present (Referenz-Platzierung); bei Problemen `PresentMarkers = false` stellt die
  alte Platzierung wieder her.
- Kamera-Profile, HUD-/Ultrawide-Fixes, F12-Overlay.
- Die DLSS-G-Kette bleibt komplett hinter `[Diagnostics]`- und `[DLSSG]`-Schaltern
  fail-closed.

## Offene Fragen (nicht blockierend)

- Wo dieser Build sein `ID3D12Device` erzeugt, ist weiter unbekannt (nur DRED und
  RootSignature-Auflösungen aus d3d12.dll sichtbar). Seit Addendum 20 belegt: für DLSS-G
  ist die Übergabe aus der Swapchain-Erstellung ausreichend.
- `Host SDK version` 2.11.1 (Referenz) vs 2.12.0 (wir) — Restunterschied, nicht als
  Ursache belegt.
- vtable-Klon vs. Detours auf Funktionskörper: SL identifiziert seine Proxys per privater
  IID, kein Beleg für Schaden; OptiScaler benutzt trotzdem Detours. Nur relevant, falls
  nach den Addendum-20-Fixes weiter nichts generiert.

## Konfiguration des aktuellen Stands

Deployt unter `C:\Users\pasca\Documents\BoRMods\DLSSFGFix`, per `BoRMods.ps1 Sync`
in den Spielordner gehardlinkt. Aktive Schalter:

```
[Diagnostics] Enabled, CollectViewState, StreamlineProbe,
              ObserveGraphicsInit, RedirectGraphicsInit = true
[DLSSG]       Enable = true, SubmitFromPresent = true, FactoryMode = upgrade,
              EarlyEnable = false, ForceBackBufferCount = 3, CallBackBufferIndex = true,
              OptionsEveryFrame = true, PresentMarkers = true,
              RequestVramEstimate = false, SlNoOta = true,
              SlManualHookingFlag = true, SlLoadDlssFeature = false
```

`ForceBackBufferCount` darf **nie** über den Wert gesetzt werden, den das Spiel anfordert —
der Wert ist für die Anwendung sichtbar und führt zu einem Out-of-Bounds im Spiel.

## Referenzmaterial

- `docs/logs/OptiScaler-reference-2026-08-09-0937.log.gz` — der generierende
  OptiScaler-Referenzlauf (SL-verbose), Grundlage des Log-Diffs in Addendum 20.
- Repos für Vergleiche: `C:\Users\pasca\Documents\repositorys\OptiScaler` (Quelltext),
  `...\BoRDLSSFG` (NativeDLSSG-Binärverteilung + TECHNICAL.md), `...\DLSS-Enabler`
  (nur Binaries, ohne Erkenntniswert für dlfg).
