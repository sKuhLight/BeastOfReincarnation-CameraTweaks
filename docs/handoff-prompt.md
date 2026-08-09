# Übergabe-Prompt für eine neue Session

Alles ab hier ist der Prompt. Kopieren und einfügen.

---

Du übernimmst einen laufenden Reverse-Engineering-Port. Repo:
`C:\Users\pasca\Documents\repositorys\BoR\BeastOfReincarnationFix`, Branch
`feature/native-dlssg-port`. Lies zuerst `docs/dlssg-status.md` (Kurzfassung) und danach
`docs/windgk_dlssg_investigation.md` ab Addendum 6 (Beweisführung, Addenda 7–19 sind die
gestrige Sitzung).

## Ziel

Herausfinden, **warum NVIDIA DLSS Frame Generation in diesem Port keine Frames generiert**,
und welche Möglichkeiten mit dem **aktuellen Aufbau** bleiben, es zum Laufen zu bringen.

## Harte Randbedingungen

- **Kein Umbau auf den NGX-Weg** (`nvngx_dlssg` direkt bedienen, `dlss-enabler-headless`
  o. ä.). Wir bleiben bei der Streamline-API.
- **Kein Ausweichen auf OptiScaler** als Lösung. OptiScaler ist ausschließlich Referenz.
- Der bestehende Aufbau bleibt: ASI über Ultimate ASI Loader, eigener Streamline-Bootstrap,
  Factory- und Swapchain-VMT-Hooks, Datenversorgung aus dem NGX-`EvaluateFeature`-Detour.

## Das Symptom, präzise

Alles wird akzeptiert — `slSetD3DDevice` = `eOk`, alle vier Pflicht-Tags inklusive
HUDLessColor `eOk`, `slSetConstants` `eOk`, `slDLSSGSetOptions(eOn)` `eOk`, `DLSSGStatus`
= `0x00000000` (kein Fehlerbit). Streamline alloziert die Frame-Generation-Puffer (fünf
Blöcke, 28/56/84/112/140 MB) und **gibt sie unmittelbar wieder frei**.
`numFramesActuallyPresented` bleibt 1, `estimatedVRAMUsageInBytes` 0.

Der einzige messbare Unterschied zu einem nachweislich funktionierenden Lauf auf derselben
Maschine:

```
funktionierend:  Created swap-chain … - buffers 6 (requested 3)
unser Port:      Created swap-chain … - buffers 2 (requested 3)
```

Dieser Wert ist **von außen nicht setzbar** — mit `requested 6` legt Streamline weiterhin 2
an (und ein erzwungener app-sichtbarer Wert von 6 lässt das Spiel abstürzen, siehe
Addendum 19).

## Was du NICHT erneut testen sollst

Zwölf Hypothesen sind einzeln widerlegt, Tabelle in `docs/dlssg-status.md`. Kurz:
Backbuffer-Anzahl, `GetCurrentBackBufferIndex`, Independent Flip, VSync-Zustand,
Legacy-`CreateSwapChain`, Aufrufort der Submission, falsche Optionsfelder, fehlendes
Device, Factory-Route, Early-Enable, Agility-SDK/`ID3D12DeviceFactory`, erzwungene
Puffer-Anzahl. Jede kostete einen Spielstart. Wenn du eine davon erneut anfassen willst,
begründe vorher, welche neue Evidenz das rechtfertigt.

## Offene Fragen, die es wert sind

1. **Wo erzeugt dieser Build sein `ID3D12Device`?** Aus `d3d12.dll` löst das Spiel nur
   `D3D12GetInterface` (und das nur für DRED) und `D3D12SerializeVersionedRootSignature`
   auf — per Name, kein Ordinal-Aufruf im Log. Keine davon erzeugt ein Device. In früheren
   Läufen ging `D3D12CreateDevice` nachweislich durch unseren Wrapper, seit dem Merge mit
   der Camera-Branch nicht mehr. Diese Inkonsistenz ist ungeklärt.
2. **Was entscheidet in Streamline über die native Puffer-Anzahl?** Sie ist der einzige
   messbare Unterschied und liegt in SLs Zustand zum Erstellungszeitpunkt.
3. **Unreal-Engine-Seite.** Das Spiel ist UE 5.4.4, WinGDK/Game-Pass-Build. Gibt es CVars
   oder Engine-Zustände, die Frame Generation blockieren oder voraussetzen
   (`r.FidelityFX.FI.*`, `r.Streamline.*`, `r.Reflex.*`, `r.GTSyncType`,
   `r.OneFrameThreadLag`, Waitable-Swapchain, `FSceneViewFamily`-Flags)? Das SDK enthält
   `FFXFSR3Settings` inklusive `EFFXFSR3FrameGenUIMode`. `src/diagnostics.cpp` hat bereits
   eine CVar-String-Scan- und eine Set/Readback-Sonde — benutze sie, statt zu raten.
4. **Verstößt unser eigener Aufbau gegen eine Streamline-Annahme?** Wir klonen die vtable
   von SL-Proxy-Objekten (Factory und Swapchain). Das ist invasiver als ein Wrapper und
   nirgends verifiziert. Prüfen, ob SL sich intern auf seine eigene vtable verlässt.

## Referenzen — mit Subagents durchgehen

Vergib **Opus-5-Subagents**, um die folgenden Repos parallel zu durchsuchen. Frage jeweils
konkret: *Was tut dieser Code, das unser Port nicht tut, und ist es ohne Wechsel auf den
NGX-Weg übertragbar?* Lass dir Datei- und Zeilenbelege geben, keine Zusammenfassungen aus
dem Gedächtnis.

- `C:\Users\pasca\Documents\repositorys\OptiScaler` — Quelltext. Relevant:
  `OptiScaler/framegen/dlssg/DLSSG_Dx12.cpp`, `OptiScaler/framegen/IFGFeature*.cpp`,
  `OptiScaler/hooks/Streamline_Hooks.cpp`, `OptiScaler/proxies/Streamline_Proxy.h`,
  `OptiScaler/wrapped/wrapped_swapchain.cpp`, `OptiScaler/hudfix/`.
  Gestern verglichen wurde nur `DLSSG_Dx12.cpp` (Addendum 10) — der Rest ist ungelesen.
- `C:\Users\pasca\Documents\repositorys\DLSS-Enabler` — noch gar nicht angesehen.
- `C:\Users\pasca\Documents\repositorys\BoRDLSSFG` — Binärverteilung des Nexus-Mods
  „NativeDLSSG" v1.1.0 für den **Steam**-Build desselben Spiels, kein Git-Repo. Die
  Proxy-DLL ist in Addendum 2/3 bereits disassembliert; `Docs/TECHNICAL.md` beschreibt den
  Aufbau. Dieser Mod bringt DLSS-G auf demselben Spiel zum Laufen, allerdings über die
  FidelityFX-Swapchain, die der GDK-Build nicht hat.

## Arbeitsweise

- **Ein Lauf kostet einen Spielstart durch den Nutzer.** Ändere pro Test eine Variable und
  sage vorher, welche Logzeile die Frage beantwortet. Wenn du die Antwort raten musst,
  baue stattdessen erst das Logging ein — das hat gestern zweimal einen Lauf gespart und
  zweimal einen gekostet, weil es fehlte.
- **Bauen:** `build\dlssg\build_mod.bat mod` dann `link` (MSVC, kein xmake auf dem System).
  `changed` kompiliert nur `swapchain.cpp`, `dlssg.cpp`, `overlay.cpp`.
- **Deployen:** `.asi` und INI nach `C:\Users\pasca\Documents\BoRMods\DLSSFGFix`, danach
  `& 'C:\Users\pasca\Downloads\BoRMods.ps1' Sync DLSSFGFix`. Nie direkt in den Spielordner
  kopieren.
- **Log:** `C:\XboxGames\Beast of Reincarnation\Content\BeastOfReincarnation\Binaries\WinGDK\BeastOfReincarnationFix.diag.log`
- **Testbedingung:** DLSS muss im Spielmenü ausgewählt sein, sonst läuft der NGX-Pfad nicht
  und es gibt keine Depth/MVec/Jitter-Daten.
- `ForceBackBufferCount` **nie** über den Wert setzen, den das Spiel anfordert — das ist ein
  app-sichtbarer Wert und führt zu einem Out-of-Bounds im Spiel.
- Dokumentiere Befunde als weiteres Addendum in `docs/windgk_dlssg_investigation.md`,
  besonders **widerlegte** Hypothesen.

## Was bereits funktioniert und nicht kaputtgehen darf

Reflex läuft (`eLowLatency` plus `slReflexSleep` pro Frame, `SetMaximumFrameLatency` = 1).
Das Spiel ist damit spürbar flüssiger als ohne Mod, auch ohne Frame Generation. Ebenso
laufen Kamera-Profile, HUD-/Ultrawide-Fixes und das F12-Overlay. Der DLSS-G-Teil ist
komplett hinter `[Diagnostics]`- und `[DLSSG]`-Schaltern fail-closed.
