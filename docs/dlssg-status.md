# DLSS-G-Port — Stand 2026-08-09

Kurzfassung der Sitzung vom 09.08.2026 auf `feature/native-dlssg-port`. Die ausführliche
Beweisführung steht in `windgk_dlssg_investigation.md`, Addenda 7–19; dieses Dokument ist
der Einstieg.

## Ausgangslage

Der Port war am 07.08. eingestellt worden (Addendum 6). Der Nutzer hat das zurückgenommen:
natives DLSS Frame Generation ist OptiFG vorzuziehen. Der Blocker war damals benannt, aber
ungebaut — „die Swapchain hat 2 Backbuffer, DLSS-G will 3, und wir kommen an SLs
Proxy-Swapchain nicht heran".

## Was gebaut wurde

**`src/swapchain.cpp` (neu).** Klont per `safetyhook::VmtHook` die vtable der Factory, die
`sl.interposer.dll` zurückgibt, und ersetzt `CreateSwapChain` (10) und
`CreateSwapChainForHwnd` (15) — statt einer vollständigen COM-Hülle mit vierzig
Weiterleitungen. Die zurückgegebene Swapchain wird ebenso geklont: `Present` (8),
`Present1` (22), `ResizeBuffers` (13), `ResizeBuffers1` (39). Damit besitzen wir zum ersten
Mal einen Present auf der Proxy-Swapchain.

**Submission aus dem Present-Pfad.** Frame-Token, Tags, Konstanten und
`slDLSSGSetOptions` gehen jetzt aus dem Present-Detour raus, unmittelbar vor dem Frame —
die Reihenfolge des Referenzlaufs. Der NGX-Detour liest die Ressourcen weiterhin (nur dort
existieren sie) und legt sie pro Frame zwischen. Alle Tags in **einem** Aufruf mit
Null-Command-List, was `sl_core_api.h` für reine `eValidUntilPresent`-Tags erlaubt.
Schalter: `[DLSSG] SubmitFromPresent`.

**Device-Übergabe aus der Swapchain-Erstellung.** Eine D3D12-Swapchain wird aus der
Command-Queue erzeugt, und eine Queue kennt ihr Device — der einzige Weg, der unabhängig
davon funktioniert, wie das Device entstanden ist. Ohne das initialisiert Streamline
**keines** seiner Plugins, und zwar lautlos: unsere Aufrufe liefern weiter `eOk`.

**Factory-Route `upgrade`.** Das Spiel bekommt die echte DXGI-Factory, die per
`slUpgradeInterface` hochgerüstet wird — der Weg des Referenzlaufs. Schalter:
`[DLSSG] FactoryMode`.

**Merge mit `feature/native-camera-adjustments`.** F12-Overlay, Focus-/Upscaler-Fixes.
Dabei ein Defekt, den Git nicht sehen konnte: `focus.cpp` rief `Hook::HookIAT`, das dieser
Branch durch `HookIATByName` ersetzt hatte — die alte Variante konnte per Konstruktion nie
treffen.

**DLSS-G im Overlay.** Bewusst überwiegend Anzeige: die Kette wird beim Start einmal
gelesen, Checkboxen dafür wären wirkungslos. Live schaltbar ist Frame Generation selbst;
dafür musste der Aus-Pfad repariert werden, der nie `eOff` sendete. Angezeigt werden
Frames presented, VRAM-Schätzung, dekodierte Statusbits, Backbuffer-Stand und ob
Streamline überhaupt ein Device hat.

## Was funktioniert

- Streamline initialisiert, Device gesetzt (`slSetD3DDevice` = `eOk`)
- Alle vier Pflicht-Tags akzeptiert, inklusive HUDLessColor aus der NGX-`Output`-Ressource
- Konstanten akzeptiert, ~135 Tags und Konstanten pro Zwei-Sekunden-Fenster, nichts
  übersprungen
- `slDLSSGSetOptions(eOn)` = `eOk`, `slDLSSGGetState` liefert plausible Werte
- FG-Puffer werden alloziert (dieselben fünf Blöcke wie im Referenzlauf)
- **Reflex läuft** — `eLowLatency` plus `slReflexSleep` pro Frame, und SLs Swapchain setzt
  `SetMaximumFrameLatency` auf 1. Das Spiel läuft dadurch spürbar flüssiger als ohne Mod,
  auch ohne Frame Generation. Das ist der greifbare Gewinn dieses Ports.

## Was nicht funktioniert

`numFramesActuallyPresented` bleibt 1, `estimatedVRAMUsageInBytes` 0, `DLSSGStatus` 0 —
kein Fehlerbit. Streamline alloziert den Arbeitssatz und gibt ihn sofort wieder frei.

## Widerlegte Hypothesen

Jede einzeln getestet, jede mit einem Lauf bezahlt. Nicht erneut verfolgen:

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

## Der Referenzlauf

OptiScaler mit `FGInput=Upscaler` und `FGOutput=DLSSGWithNvngx` generiert auf derselben
Maschine, demselben Spiel, demselben Streamline 2.12. Sein Log trägt die Zeile, die uns
fehlt: `DLSS-G interpolation state changed from disabled to enabled`.

Der einzige messbare Unterschied:

```
OptiScaler:  Created swap-chain … - buffers 6 (requested 3)
unser Port:  Created swap-chain … - buffers 2 (requested 3)
```

Und er ist **nicht von außen setzbar**: mit `requested 6` legt Streamline weiterhin 2 an.
Die Entscheidung fällt in Streamlines eigenem Zustand beim Erstellen.

## Offene Frage

Wo dieser Build sein `ID3D12Device` erzeugt, ist unbekannt. Aus `d3d12.dll` löst das Spiel
ausschließlich `D3D12GetInterface` (nur für DRED) und
`D3D12SerializeVersionedRootSignature` auf — per Name, kein einziger Ordinal-Aufruf im
Log. Keine davon erzeugt ein Device. In früheren Läufen ging `D3D12CreateDevice`
nachweislich durch unseren Wrapper; seit dem Merge nicht mehr. Diese Inkonsistenz ist
ungeklärt und könnte relevant sein.

## Konfiguration des aktuellen Stands

Deployt unter `C:\Users\pasca\Documents\BoRMods\DLSSFGFix`, per `BoRMods.ps1 Sync`
in den Spielordner gehardlinkt. Aktive Schalter:

```
[Diagnostics] Enabled, CollectViewState, StreamlineProbe,
              ObserveGraphicsInit, RedirectGraphicsInit = true
[DLSSG]       Enable = true, SubmitFromPresent = true, FactoryMode = upgrade,
              EarlyEnable = false, ForceBackBufferCount = 3, CallBackBufferIndex = true
```

`ForceBackBufferCount` darf **nie** über den Wert gesetzt werden, den das Spiel anfordert —
der Wert ist für die Anwendung sichtbar und führt zu einem Out-of-Bounds im Spiel.
