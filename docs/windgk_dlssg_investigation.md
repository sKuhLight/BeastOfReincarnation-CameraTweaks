# WinGDK DLSS-G Investigation — Beast of Reincarnation (Game Pass, v1.0.6.0)

Stand: 2026-08-07. Untersucht wurden: das bestehende ASI-Projekt (`BeastOfReincarnationFix`),
der Nexus-Mod „NativeDLSSG" (`C:\Users\pasca\Documents\repositorys\BoR\DLSSMOD`) und die
Game-Pass-Installation (`C:\XboxGames\Beast of Reincarnation\Content\` ≡
`C:\Program Files\WindowsApps\Fictions.ProjectAibou_1.0.6.0_x64__qj8vnfjar8dk2`).

Konfidenz-Kennzeichnung: **BESTÄTIGT** (durch Datei/Code/Disassembly belegt),
**WAHRSCHEINLICH** (starke Indizien), **UNVERIFIED** (nur zur Laufzeit entscheidbar).

---

## 1. Executive Summary

```
Native DLSS-G already present:            NO   (bestätigt)
Native Reflex already present:            NO   (bestätigt)
FidelityFX Frame Interpolation present:   UNKNOWN — nativer DX12-Swapchain-Pfad: NO (bestätigt),
                                          statisch gelinktes FI-Modul: UNVERIFIED (Runtime-Check nötig)
Steam NativeDLSSG portable:               PARTIALLY
Runtime-only WinGDK port feasible:        YES für den Ersatz des Offline-Scans (bereits im Proxy
                                          implementiert), LIKELY für den Gesamt-Port — offene
                                          Punkte: Camera-Signatur des WinGDK-Builds und
                                          Swapchain-Übernahme ohne FFX-Host-DLL
```

Kernaussagen:

- **Der Offline-Scan der Steam-EXE ist reine Installer-Bequemlichkeit.** Er schreibt keine
  Patch-Bytes und exportiert keine Offsets. Die Proxy-DLL des Nexus-Mods führt zur Laufzeit
  denselben Scan über `GetModuleHandleW(nullptr)` + gemappte PE-Sections erneut aus
  (per Disassembly nachgewiesen, §3/§5). Er kann für WinGDK **ersatzlos entfallen**.
- **Der eigentliche WinGDK-Blocker ist ein anderer:** Der Game-Pass-Build liefert **keine
  `amd_fidelityfx_dx12.dll`** — der Proxy hat keinen Host und der im Nexus-README beschriebene
  Andockpunkt „durch die bestehende FidelityFX-Swapchain" existiert so nicht. Ersatz:
  unser ASI als Injektionsvektor + eigene Swapchain-Übernahme (§8).
- **Die Datenversorgung für DLSS-G ist überraschend portabel:** Die Bridge liest Depth,
  Motion Vectors, Jitter, MV-Scale und Subrect **aus den NGX-DLSS-Parametern** des Spiels
  (API-Ebene, build-unabhängig) — und DLSS Super Resolution ist im WinGDK-Build nativ
  vorhanden (`nvngx_dlss.dll` im `package.manifest`). Versionsabhängig ist **nur der
  Camera-Matrix-Hook** (32-Byte-Signatur + Layout-Validierung, Steam-Build-spezifisch).
- Zielsetzung des Nutzers: **echtes DLSS-G** (nicht FSR3-FG via OptiScaler). OptiScaler bleibt
  als Fallback dokumentiert (§8.4), ist aber nicht der primäre Pfad.

---

## 2. Existing ASI Architecture

Quelle: `src/` des Repos (alle Angaben BESTÄTIGT, Datei:Zeile geprüft).

- **Loading:** Ultimate ASI Loader v9.7.0 (als `dsound.dll` deployt). `DllMain`
  (`src/dllmain.cpp:265`) startet einen Worker-Thread `Main` (`:243`):
  Logger → Config → Camera → `GetSDKOffsets()` → Feature-Init. Sehr früher Ladezeitpunkt
  (vor D3D-Device-Erstellung) — **geeignet für DXGI/D3D12-Bootstrap**.
- **Hooking:** safetyhook v0.7.0 + Zydis (`external/`). Wrapper/Makros in `src/memory.h:40-85`
  (Mid- und Inline-Hooks, auch für Fremdmodule). `Hook::HookIAT` (`src/memory.cpp:239`)
  ist vollständig implementiert, aber **ungenutzt** — fertiges Werkzeug für
  `CreateDXGIFactory*`/`D3D12CreateDevice`-Umleitung. `safetyhook::vmt_hook` verfügbar,
  ungenutzt — Standardweg für `IDXGISwapChain::Present`.
- **Pattern Scanner** (`src/memory.cpp`): eigene AVX2/SSE2-Implementierung,
  PE-section-aware (`GetModuleSections`, `:125`), Wildcards (`?`/`??`), max. 128 Byte
  Patternlänge, Anchor-Byte-Heuristik, RIP-relative Auflösung (`GetRelativeAddr`, `:228`).
  Default scannt nur Executable-Sections; `scanAll=true` für Daten-Sections vorhanden.
- **Unreal-Integration:** Dumper-7-SDK (`src/SDK/`, 3497 Dateien). Drei Patterns lösen
  `GObjects`, `AppendString`, `ProcessEvent` auf (`src/dllmain.cpp:49-70`); `GWorld`/`GNames`
  bleiben 0 (Fallback über `UEngine::GetEngine()`). Ein Inline-Hook auf `ProcessEvent`
  (`src/camera.cpp:2169`) dient als globaler Event-Bus; ein eigener `UCameraModifier`
  liefert einen garantierten **1×-pro-Frame-Callback auf dem Game-Thread inkl. DeltaTime**
  (`src/camera.cpp:255-268`, `:2157`) — der stabilste vorhandene Frame-Tick.
- **CVar-Zugriff:** Es gibt **keinen** `IConsoleManager`-Zugriff. Vorhanden:
  `SDK::UKismetSystemLibrary::ExecuteConsoleCommand` (im Dump, ungenutzt) sowie
  `GetConsoleVariable{Int,Float,Bool}Value` — Setzen und Rücklesen ist damit möglich,
  echtes Enumerieren nicht (§6).
- **DX12/DXGI:** Nichts gehookt, keine Includes. Grüne Wiese, aber Werkzeugkiste komplett.
- **Config/Logging:** mINI-basierte Registry (`src/config.h`), neue Optionen = eine Zeile.
  Logger mit **1-MB-Hard-Cap** (`src/logger.cpp:11`) — für Diagnose-Dumps zu klein,
  Diagnose schreibt daher in eine eigene Datei.
- **Relevanter Nebenbefund:** Der SDK-Dump enthält die Plugin-Pakete `DLSS`/`DLSSBlueprint`
  (`UDLSSLibrary::SetDLSSMode`, `EnableDLSSRR`), `FFXFSR3Settings` (inkl.
  `EFFXFSR3FrameGenUIMode`, `EFFXFSR3PaceRHIFrameMode`), `NISBlueprint`,
  `XeSSBlueprint`/`XeSSCore` — **keine** Streamline-/Reflex-/DLSSG-Klassen.

## 3. NativeDLSSG Architecture

Quelle: Klartext-Installer (`Installer/NativeDLSSG-Manager.ps1`,
`Installer/NativeDLSSG.AdaptiveScanner.cs`) + Disassembly der Proxy-DLL. Alles BESTÄTIGT.

**Komponenten:**

| Datei | Rolle |
|---|---|
| `Payload/amd_fidelityfx_dx12.dll` (415 KB, unsigniert, MinGW/clang) | **Die eigentliche Mod**: Proxy, ersetzt die Stock-FFX-DLL des Steam-Builds |
| `Payload/NativeDLSSG_Streamline/sl.{interposer,common,dlss_g,reflex,pcl}.dll` | **Unveränderte** NVIDIA-Originale, Streamline 2.12.0 (Signatur valide) |
| `Payload/NativeDLSSG_Streamline/nvngx_dlss.dll`, `nvngx_dlssg.dll` | NVIDIA-Originale 310.7.0 (DLSS SR, DLSS-G MFGLW) |
| `enable_native_dlssg.txt` | reiner Existenz-Marker (Opt-in); Inhalt wird nicht geparst |
| `Installer/*.ps1/.cs` | Pre-Flight-Gate + Dateikopien; **keine** Patches, **keine** Offset-Exporte |

**Datenfluss zur Laufzeit (aus Disassembly + Strings):**

```
Steam-Spiel lädt amd_fidelityfx_dx12.dll (= Proxy)
  ├─ lädt amd_fidelityfx_dx12.original.dll, forwardet ffxConfigure/CreateContext/
  │  DestroyContext/Dispatch/Query manuell (5 Exports, keine Forwarder-Strings)
  ├─ prüft Marker enable_native_dlssg.txt (GetFileAttributesW, nur Existenz)
  ├─ Runtime-Selbstcheck == Offline-Scan: GetModuleHandleW(nullptr), PE-Walk,
  │  32-Byte-Camera-Signatur (genau 1 Treffer), 4 Layout-Blöcke via memcmp
  │  (+0x20..0xB3, +0xB8..0xC2, +0xC7..0xF6, +0xFB..0x196; Lücken = E8-rel32-Calls),
  │  genau 1 GetProcAddress-Import  →  sonst fail-closed (reines Stock-Forwarding)
  ├─ Inline-Hook auf die Camera-Funktion (16-Byte-Patch: 14-Byte-abs-jmp + 2 NOP,
  │  30-Byte-Trampolin, VirtualProtect + FlushInstructionCache)  → View-/Kameramatrizen
  ├─ Hook auf NGX (_nvngx.dll / nvngx_dlss.dll): NVSDK_NGX_D3D12_CreateFeature /
  │  EvaluateFeature → liest Color/Output/Depth/MotionVectors/Jitter.Offset.X/Y/
  │  MV.Scale.X/Y/Subrect/Reset aus den NGX-Parametern  → DLSS SR muss aktiv sein
  ├─ lädt NativeDLSSG_Streamline\sl.interposer.dll; slInit mit sl::EngineType=eUnreal,
  │  engineVersion "5.4", projectId "E34EDBED4AF93B07F858A6A6C3B4B509"
  └─ slSetD3DDevice / slUpgradeInterface / slGetNewFrameToken / slSetConstants /
     slSetTagForFrame / slDLSSGSetOptions / slReflexSetOptions / slReflexSleep /
     slPCLSetMarker   →  DLSS-G + Reflex + PCL-Marker
```

Der `ffx*`-Einstieg dient zwei Zwecken: in den Prozess kommen und den
Swapchain-Erstellungszeitpunkt (FSR3-FI-Kontext) mitbekommen. Die gesamte restliche
Logik ist vom FFX-Forwarding unabhängig.

## 4. Steam-specific Assumptions

| # | Assumption | Location | Why required | WinGDK impact | Possible replacement |
|---|---|---|---|---|---|
| 1 | EXE-Name `BeastOfReincarnation-Win64-Shipping.exe` | `NativeDLSSG-Manager.ps1:13,73,81,87,104` | Verzeichnis-/Scan-Ziel des Installers | Installer findet nichts | Installer entfällt komplett |
| 2 | Prozessname (Game-closed-Check) | `NativeDLSSG-Manager.ps1:96` | Datei-Locks vermeiden | greift nicht | entfällt |
| 3 | Pfadfragment `Binaries\Win64` | `:65,67,90` | Auto-Discovery | WinGDK nutzt `Binaries\WinGDK` | entfällt |
| 4 | Steam-EXE-Hash-Allowlist | `:20-22` | nur Anzeige „known build" | nie Treffer (Builds differieren: 182 713 424 vs. 177 962 496 B) | unkritisch |
| 5 | **EXE auf Disk lesbar** | `AdaptiveScanner.cs:51` | Offline-Gate | Access denied (bestätigt) | **entfällt ersatzlos** — Runtime-Scan existiert bereits in der DLL |
| 6 | Camera-Signatur + Layout-Blöcke des Steam-Builds | `AdaptiveScanner.cs:39-45,244-256`; Proxy-`.rdata` RVA `0x4B090/0x4B150/0x4B180/0x4B220/0x4B250` | Hook-Ziel | WinGDK ist anderer Build → Bytes sehr wahrscheinlich abweichend (UNVERIFIED) | Signatur zur Laufzeit im WinGDK-Prozess neu ableiten (§6) |
| 7 | Genau 1 `GetProcAddress`-Import | `AdaptiveScanner.cs:79-84`; Proxy RVA `0x3BC0` | Anker für NGX-Hook | plausibel auch unter GDK (UNVERIFIED) | Runtime-Check prüft es selbst |
| 8 | Stock-FFX-DLL-Hash (6 635 008 B) | `:23-25,189-191` | ABI-Garantie fürs Forwarding | **Datei existiert im GDK-Build nicht** | Forwarding entfällt, siehe #9 |
| 9 | **Host-DLL `amd_fidelityfx_dx12.dll` existiert** | gesamter Proxy-Mechanismus | Injektionsvektor + Swapchain-Trigger | **BLOCKER** — im Game-Pass-Build nicht vorhanden (bestätigt via `package.manifest` + Dateisystem) | unser ASI als Injektionsvektor; Swapchain-Übernahme via IAT/Streamline-Interposition (§8) |
| 10 | Marker/Streamline-Pfade relativ zu EXE-Verzeichnis | Proxy RVA `0x73B7/0x31EE` | Pfadauflösung | funktioniert unverändert (kein EXE-Name involviert) | keine Änderung |

Die Proxy-DLL selbst enthält **keinerlei** Steam-Bezug: keine Strings `Beast`, `Shipping`,
`Win64`, `WinGDK`, `.exe`, `.json`, `Steam` (ASCII + UTF-16 geprüft, BESTÄTIGT).

## 5. Offline Scan Dependencies

Was der Installer aus der Steam-EXE liest — und was davon tatsächlich gebraucht wird:

| Wert | Methode | Gespeichert | Verwender | Runtime ermittelbar |
|---|---|---|---|---|
| SHA256 der EXE | `Get-FileHash` | `NativeDLSSG.Compatibility.json` / `Install.json` | nur Installer-Anzeige | nein — aber **nicht benötigt** |
| PE64-Gate (Machine 0x8664, Magic 0x20B) | PE-Header | Report | Gate | ja |
| PE-Timestamp, SizeOfImage | PE-Header | Report | nur Diagnose | ja |
| `CameraSignatureMatches == 1` | 32-Byte-Signatur, nur `MEM_EXECUTE`-Sections | Report | Gate | **ja** (identischer Scan im Proxy, RVA 0x38E0) |
| `CameraLayoutMatches == 1` | FNV-1a-64 über 4 Blöcke (Runtime: memcmp gegen 362-Byte-Referenz) | Report | Gate | **ja** |
| `GetProcAddressImports == 1` | Import-Directory-Walk | Report | Gate | **ja** (Proxy RVA 0x3BC0) |

**Ergebnis: Kein einziger Offline-Wert fließt in die Laufzeit ein.** Die JSONs werden von der
Proxy-DLL nie gelesen (kein `.json`-String im Binary). Der Offline-Scan ist ein
Pre-Flight-Gate, damit der Installer den Nutzer vor dem Kopieren warnen kann. Fail-Verhalten
zur Laufzeit: kein Match → Stock-Forwarding, keine Aktivierung (fail-closed).

## 6. Runtime Replacement Strategy

1. **Offline-Scan ersetzen: bereits gelöst.** Die Scan-Logik existiert 1:1 im Proxy und
   arbeitet auf dem gemappten Image (`GetModuleHandleW(nullptr)`; RVA == VA-Offset, kein
   File-Offset-Mapping nötig). Unser eigener Scanner (`src/memory.cpp`) kann dasselbe:
   section-aware, wildcardfähig, loggt `modul+rva` (ASLR-safe).
2. **Camera-Signatur für WinGDK neu ableiten (der offene Kern):**
   - Diagnose-Scan im laufenden WinGDK-Prozess mit der Steam-Signatur (Volltreffer =
     Glücksfall) **und** mit wildcarded Varianten: Prolog
     `48 89 5C 24 08 48 89 7C 24 18 55 48 8D 6C 24 A9 48 81 EC 90 00 00 00 80 BA ?? ?? ?? ?? 00 48 8B`
     (der Struct-Offset `[rdx+0x1AF9]` ist buildabhängig → 4 Wildcard-Bytes).
   - Zusätzlich Fuzzy-Match gegen den 362-Byte-Referenz-Body (liegt im Klartext in der
     Proxy-`.rdata`), mit ausmaskierten `E8 rel32`-Slots und toleranten Displacement-Feldern.
   - Treffer + RVAs + Umgebungs-Hexdump loggen → daraus die WinGDK-Signatur fixieren.
   - Plausibilitätscheck: genau 1 Treffer, Funktion in `.text`, Prolog-Form konsistent.
3. **CVar-Bestand klären (FSR3-FI ja/nein):** Zwei sich ergänzende Diagnosen:
   - **String-Scan** über `.rdata` des Hauptmoduls (UTF-16 + ASCII) nach CVar-Namen
     (`r.FidelityFX.FI.*`, `r.FidelityFX.FSR3.*`, `r.NGX.*`, `r.Streamline.*`, `r.Reflex.*`,
     `r.XeSS.*`, `r.TSR.*`, …). String vorhanden ⇒ Registrierungscode einkompiliert
     (WAHRSCHEINLICH); String fehlt ⇒ Feature sicher nicht im Build.
   - **Set-und-Readback-Probe** über das SDK: `ExecuteConsoleCommand("<cvar> <sentinel>")`
     gefolgt von `GetConsoleVariable*Value` — Wert ändert sich ⇒ CVar registriert und
     beschreibbar; unterscheidet sauber „nicht registriert" von „aktuell 0".
4. **Modul-Beweis:** Loaded-Module-Dump (Name, Pfad, Basis, Größe, Version) beim Start,
   nach Savegame-Load und nach Upscaler-Wechsel im Menü — beantwortet endgültig, welche
   Runtimes der Build lädt (nvngx, ffx, sl., libxess, nvapi64).

## 7. Existing Native Features

Autoritative Quellen: `package.manifest` (Original-Dateiliste des GDK-Pakets) und das
**unverschlüsselte** `global.ucas` (ScriptObjects-Namemap); Nutzer-Configs unter
`%LOCALAPPDATA%\BeastOfReincarnation\Saved\Config\WinGDK\`.

**BESTÄTIGT vorhanden:**

| Feature | Nachweis |
|---|---|
| DLSS Super Resolution / DLAA | `Engine\Plugins\Marketplace\DLSS\Binaries\ThirdParty\Win64\nvngx_dlss.dll` im Manifest (ausgeliefert: 3.7.20; aktuell per DLSS-Swapper auf 310.7.0) + `/Script/DLSS`, `/Script/DLSSBlueprint` + Menü-Setter `SetDLSSQuality` |
| NIS | `/Script/NISBlueprint` + `SetNISQuality` (Shader-Pass, keine DLL nötig) |
| TSR / TAAU / DynRes | Engine-nativ + Setter `SetTSRQuality`/`SetTAAUQuality`/`SetDynamicResolution*` |
| D3D12 Agility SDK 1.611.2 | `Binaries\WinGDK\D3D12\D3D12Core.dll` |

**BESTÄTIGT nicht vorhanden:**

| Feature | Begründung |
|---|---|
| DLSS Frame Generation (nativ) | Keine `sl.*.dll` im Manifest/auf Platte, kein `/Script/Streamline*`, kein `nvngx_dlssg.dll` im Manifest, kein FG-Setter in der Spiel-API. Streamline ist zwingend dynamisch → kann nicht „versteckt statisch" vorhanden sein. |
| NVIDIA Reflex | kein Streamline, kein `nvapi64.dll`, 0 Reflex-Treffer in Reflection/Spiel-API |
| XeSS (lauffähig) | `/Script/XeSS*` + `SetXeSSQuality` existieren, aber `libxess.dll` fehlt → Plugin meldet „unsupported" |
| FFX-**nativer-DX12**-Pfad (FI-Swapchain) | keine `amd_fidelityfx_dx12.dll` im gesamten Baum → `r.FidelityFX.FSR3.UseNativeDX12` / `r.FidelityFX.FI.OverrideSwapChainDX12` können nicht greifen |

**UNVERIFIED (nur Runtime entscheidet):**

- Ob `FFXFrameInterpolation`/`FFXSharedBackend`/`FFXFSR3TemporalUpscaling` im
  WinGDK-Shipping-Target **statisch gelinkt** sind. Wichtig: Diese Module enthalten keine
  UObjects und können daher in `global.ucas` prinzipiell nicht auftauchen — ihr Fehlen dort
  ist **kein** Negativbeweis (nur `FFXFSR3Settings` hat eine Settings-UClass und ist da).
  Da `SetFFSR1Quality`/`SetFFSR3Quality` spielseitig existieren, ist FSR3-*Upscaling* über
  den RHI-Backend wahrscheinlich gelinkt; ob der FI-Anteil (RHI-Custom-Present-Pfad) dabei
  ist: offen → CVar-Probe `r.FidelityFX.FI.Enabled` (§6.3).
- Die spielinterne Settings-API (`AibouGameSettingsSubsystem`) hat **keinerlei**
  FG-/Reflex-Setter — selbst wenn FI-Code existiert, ist er nicht über das Menü erreichbar.
- Konkrete registrierte CVars (`r.NGX.*` etc.) — EXE-Stringpool erst zur Laufzeit lesbar.

**Hinweis zu bereits abgelegten Dateien:** Die nutzerseitig nach `Binaries\WinGDK` kopierten
`nvngx_dlssg.dll`/`nvngx_dlssd.dll` sind ohne Streamline-Schicht bzw. RR-Anbindung **inert**.
Die auskommentierten `;r.FidelityFX.FI.*`-Zeilen in der Nutzer-`Engine.ini` sind eigene
Testeinträge, kein Feature-Nachweis.

## 8. Proposed Architecture

### 8.1 Bewertung der drei Varianten

- **Variante A (native Features aktivieren): tot für FG/Reflex.** Kein Streamline, kein
  DLSS-G, kein Reflex im Build (§7). Aktivierbar sind höchstens DLSS-RR-API-Reste (ohne
  `nvngx_dlssd.dll` im Manifest und ohne Setter: praktisch nein) und ggf. FSR3-FI-Restcode
  (UNVERIFIED).
- **Variante C (Proxy-DLL unverändert + ASI liefert Adressen): nicht möglich.** Die
  Proxy-DLL braucht die FFX-Host-DLL als Ladepunkt; die existiert im GDK-Build nicht.
  Außerdem sind Signatur-Referenzbytes im Proxy einkompiliert (Steam-Build).
- **Variante B (Runtime-Port der Bridge in unser ASI): der Weg.** Alle
  Laufzeit-Mechanismen des Proxys sind dokumentiert und vom FFX-Forwarding unabhängig;
  die NVIDIA-DLLs (Streamline 2.12, nvngx_dlssg 310.7) sind unveränderte Originale und
  können unverändert mitgeliefert/geladen werden.

### 8.2 Zielarchitektur (Variante B, DLSS-G-first)

```
WinGDK Game (BeastOfReincarnation-WinGDK-Shipping.exe, on-disk unantastbar)
    |
    +-- Ultimate ASI Loader (dsound.dll)          [vorhanden, sehr früher Ladezeitpunkt]
            |
            +-- BeastOfReincarnationFix.asi       [vorhanden]
                    |
                    +-- Diagnostics (P0):  Modul-Dump, CVar-Proben, PE-Sections,
                    |                      Runtime-Signatur-Scan (Steam-Sig + Wildcards
                    |                      + Fuzzy-Body-Match)
                    |
                    +-- DX12-Bootstrap (P2):
                    |     IAT-Hook (Hook::HookIAT, vorhanden) auf CreateDXGIFactory1/2 +
                    |     D3D12CreateDevice der EXE  →  Umleitung auf sl.interposer.dll
                    |     (exportiert exakt diese Symbole)  →  Streamline interponiert
                    |     Device + Swapchain selbst, wie in einem nativ integrierten Spiel
                    |
                    +-- NGX-Hook (P2): NVSDK_NGX_D3D12_CreateFeature/EvaluateFeature
                    |     → Depth/MVec/Jitter/Subrect aus DLSS-SR-Parametern (DLSS im
                    |     Spielmenü aktiv erforderlich)
                    |
                    +-- Camera-Hook (P3): Mid-Hook auf die per Runtime-Scan gefundene
                    |     Camera-Funktion → View-/Projektionsdaten für slSetConstants
                    |
                    +-- Streamline Bootstrap (P2/P3):
                          slInit(eUnreal, "5.4") → slSetD3DDevice → slIsFeatureSupported
                          → slDLSSGSetOptions / slReflexSetOptions / slPCLSetMarker
                                |
                                +-- Reflex (sl.reflex.dll)
                                +-- DLSS-G (sl.dlss_g.dll + nvngx_dlssg.dll)
```

Entscheidender Unterschied zum Nexus-Design: Statt die Swapchain über den FFX-FI-Kontext
zu übernehmen (WinGDK: unmöglich), lassen wir **Streamline selbst interponieren**, indem
die Factory-/Device-Erstellung der EXE per IAT-Hook auf `sl.interposer.dll` zeigt — das
ist NVIDIAs regulärer Integrationspfad und deutlich robuster als eigene
Present-/ResizeBuffers-Hooks. Unser ASI lädt dafür vor der D3D-Initialisierung
(BESTÄTIGT möglich: DllMain-Zeitpunkt des ASI-Loaders). Risiko-Wechselwirkung: ReShade
liegt bereits als `dxgi.dll` im Spielordner (§11).

### 8.3 Unreal-native Alternativen (Phase 10/11)

Für die **Frame-Daten** ist der NGX-Hook der Unreal-Struktur-Variante vorzuziehen:
Die NGX-Parameter liefern exakt die Ressourcen, die die Engine selbst an DLSS SR
übergibt (Depth, Dilated MVecs, Jitter, MV-Scale) — korrekt gejittert, korrekt skaliert,
API-stabil über Builds. Die Camera-Signatur bleibt nötig, weil DLSS-G zusätzlich
Kameramatrizen/Clip-Space-Infos über `slSetConstants` verlangt, die NGX-SR-Parameter
nicht enthalten (deshalb hookt auch der Nexus-Mod die Camera-Funktion). Falls der
Runtime-Scan scheitert, ist die Fallback-Quelle `FMinimalViewInfo` aus unserem
vorhandenen `UCameraModifier`-Callback (FOV, Location, Rotation → Matrizen selbst bauen;
Jitter kommt weiterhin aus NGX) — UNVERIFIED, ob das für artefaktfreies DLSS-G reicht.

### 8.4 OptiScaler — KORREKTUR, siehe Addendum 6

Die ursprüngliche Aussage hier lautete: „OptiScaler kann die nativen DLSS-SR-Inputs
abgreifen und OptiFG (= FSR 3.1 FG) liefern — **kein DLSS-G**." **Das war falsch** und hat
die Richtung dieser Untersuchung mitbestimmt. OptiScaler 0.10 kann über „OptiFG mit
Upscaler-FG-Source" zusammen mit Streamline 2.12 **echtes DLSS Frame Generation**
ansteuern. Auf dem Zielsystem läuft genau das — siehe Addendum 6.

## 9. Required Hooks

| Target | Reason | Discovery | Calling Convention | Lifecycle | Risk |
|---|---|---|---|---|---|
| `CreateDXGIFactory1/2`, `D3D12CreateDevice` (IAT der EXE) | Streamline-Interposition (Device+Swapchain) | Import-Walk (`Hook::HookIAT`, vorhanden) | stdcall-artig (x64 default) | einmalig vor D3D-Init, nie entfernen | mittel: Koexistenz mit ReShade-`dxgi.dll`; Reihenfolge klären |
| `NVSDK_NGX_D3D12_CreateFeature` / `EvaluateFeature(_C)` (nvngx) | Depth/MVec/Jitter/Subrect abgreifen | `GetModuleHandle("nvngx_dlss.dll"/"_nvngx.dll")` + Export; Modul lädt erst bei DLSS-Aktivierung → Load-Watch nötig | x64 default | ab DLSS-Aktivierung bis Prozessende | niedrig: dokumentierte API, buildunabhängig |
| Camera-Funktion (`.text` der EXE) | View-/Kameramatrizen für `slSetConstants` | Runtime-Pattern (wildcarded Prolog) + Fuzzy-Body-Match (§6.2), genau-1-Treffer-Gate | x64 default, `rdx` = View-Struct | pro Frame | **hoch**: buildabhängig, Struct-Offset unbekannt → P0-Diagnose zuerst |
| `IDXGISwapChain::Present/ResizeBuffers` (VMT) | nur Fallback, falls Interposition via IAT nicht greift | `vmt_hook` nach Swapchain-Erwerb | stdcall-artig | Device-Recreation beachten | mittel |
| Reflex-Marker (`slPCLSetMarker`, `slReflexSleep`) | Latenz korrekt, PCL | Aufruf aus Frame-Tick (UCameraModifier-Callback = SimulationStart-Näherung) | — | pro Frame | mittel: Marker-Platzierung ohne Engine-Quellcode nur näherungsweise; keine Fake-Lösung — wenn Marker nicht sauber platzierbar, Reflex weglassen |

## 10. Implementation Plan

- **P0 — Diagnostics (risikoarm, keine Verhaltensänderung):** eigenes Diagnose-Modul im ASI,
  per INI-Schalter, Ausgabe in separate Log-Datei (umgeht 1-MB-Cap):
  `[BoR][Modules]` Loaded-Module-Dump (Start / nach Savegame / nach Upscaler-Wechsel),
  `[BoR][UE]` CVar-String-Scan + Set/Readback-Proben (`r.FidelityFX.FI.*`, `r.NGX.*`,
  `r.Streamline.*`, `r.Reflex.*`, `r.XeSS.*`, korrekte Schreibweise `AllowAsyncWorkloads`),
  `[BoR][Pattern]` Camera-Signatur-Scan (exakt + wildcarded + Fuzzy-Body, RVA + Hexdump),
  `[BoR][DX12]` PE-Sections + geladene D3D12/DXGI-Module.
  Jeder Punkt separat testbar; beantwortet alle UNVERIFIED-Punkte.
- **P1 — Auswertung:** WinGDK-Camera-Signatur fixieren; FSR3-FI-Frage schließen;
  Go/No-Go für P2.
- **P2 — Streamline-Bootstrap:** sl-DLLs neben ASI ausliefern; IAT-Umleitung auf
  `sl.interposer.dll`; `slInit`/`slSetD3DDevice`; `slIsFeatureSupported(DLSS-G/Reflex)`
  loggen. Noch ohne FG-Aktivierung — reiner „Streamline lebt im Prozess"-Nachweis.
- **P3 — Datenpfad:** NGX-Hook (Buffer-Tags via `slSetTagForFrame`), Camera-Hook
  (`slSetConstants`), dann `slDLSSGSetOptions` (2x) hinter INI-Flag. HUD-Problematik:
  ohne Hudless-Buffer taggt auch der Nexus-Mod das finale Color-Target — UI-Artefakte
  wie beim Original möglich.
- **P4 — Härtung:** ResizeBuffers/Device-Recreation, Alt-Tab/Fullscreen, HDR (Nutzer fährt
  HDR10 mit 1000 Nits), Koexistenz ReShade/RenoDX, Fail-closed bei Signatur-Mehrdeutigkeit,
  Versions-Gate über PE-TimeDateStamp (Logger loggt ihn bereits).

## 11. Risks

- **WinGDK vs. Steam Binary:** anderer Build (Größen 177 962 496 vs. 182 713 424 B);
  Camera-Signatur/Layout-Bytes und Struct-Offset `0x1AF9` sehr wahrscheinlich abweichend.
  Mitigation: Wildcard-/Fuzzy-Scan + genau-1-Treffer-Gate, sonst fail-closed.
- **Game-Updates:** jede neue Version kann Signatur brechen → PE-TimeDateStamp-Gate,
  Diagnose-Modus als Dauerausstattung.
- **Anti-Cheat:** keines beobachtet (ReShade/UE4SS/ASI laufen bereits) — WAHRSCHEINLICH
  unkritisch, UNVERIFIED für Online-Anteile.
- **MS-Store-Paketschutz:** betrifft nur die EXE auf Disk; Runtime-Ansatz umgeht ihn
  vollständig. Keine ACL-/takeown-Aktionen (Vorgabe).
- **Swapchain-Ownership:** Dreieck Streamline-Interposer ↔ ReShade-`dxgi.dll` ↔ ggf.
  RenoDX-Addon. Ladereihenfolge/Kompatibilität muss in P2 explizit getestet werden;
  schlimmstenfalls ReShade temporär deaktivieren.
- **FidelityFX/Streamline-Koexistenz:** entfällt weitgehend, da kein FFX-DX12-Pfad im
  Build; falls P0 statisch gelinktes FI findet, darf es nicht gleichzeitig aktiviert werden.
- **UI/HUD-Artefakte:** kein Hudless-Tag verfügbar → gleiche Einschränkung wie der
  Nexus-Mod (Docs erwähnen UI-bezogene Artefakte).
- **HDR:** DLSS-G + HDR10-Swapchain (Nutzer: `HDRDisplayOutputNits=1000`) ist ein bekannter
  Artefakt-/Crash-Kandidat bei Format-Mismatch — in P4 explizit testen.
- **Device-Recreation/ResizeBuffers:** Streamline-Interposition deckt das normalerweise ab;
  eigene VMT-Fallback-Hooks müssten Recreation selbst behandeln.
- **Reflex ohne echte Marker:** Ohne saubere SimulationStart/RenderSubmit-Marker nur
  Näherung über Game-Thread-Callback — wenn Qualität nicht belegbar, Reflex nicht
  aktivieren (keine Fake-CVar-Lösung).

---

## Addendum: P0/P1-Ergebnisse aus den Diagnose-Läufen (2026-08-07)

Drei Spielstarts mit aktiviertem `[Diagnostics]`-Block; Quelle: `BeastOfReincarnationFix.diag.log`.

**WinGDK-Build-Identität:** `SizeOfImage 0xB0E7000`, `TimeDateStamp 0x71FB0449`, 9 Sections,
`.text` RVA 0x1000 / 0x75A06AC Bytes.

**FSR3 Frame Interpolation: NICHT im Build (jetzt BESTÄTIGT).** `r.FidelityFX.FI.Enabled`
existiert als String nicht im Image (`none`), während die FSR3-Settings-Strings
(`FSR3.UseNativeDX12`, `FSR3.QualityMode`: `wide`) vorhanden sind. Dreifach-Beleg
zusammen mit fehlender FFX-DLL und fehlender Menü-API. Reflex-/Streamline-Strings: keine.

**NGX-Stack lebt:** `_nvngx.dll` (Treiber), `nvngx_dlss.dll` 310.7 laden bei Renderer-Init
(~22 s); `r.NGX.Enable = 1`. Bemerkenswert: die seitlich abgelegten `nvngx_dlssg.dll`
(DLSS-G MFGLW) und `nvngx_dlssd.dll` werden vom NGX-Loader **bereits in den Prozess
geladen** — es fehlt nur der Streamline-Treiber dazu. ReShade-`dxgi.dll` lädt bei +0 ms,
System-DXGI/D3D12Core bei ~22 s, RenoDX danach; UE4SS ist deaktiviert.

**CVar-Probe:** Readback über `GetConsoleVariable*Value` funktioniert (echte Werte:
`r.ScreenPercentage = 77`, `r.NGX.Enable = 1`); der Schreibpfad über
`ExecuteConsoleCommand` griff dagegen nicht (auch Positiv-Kontrolle unverändert) —
für P2 muss ein funktionierender Set-Pfad gebaut werden (offen, vermutlich
IConsoleManager-Pattern oder Game-Thread-Dispatch).

**Camera-Signatur — Strategie-Wechsel war nötig und hat funktioniert:**
- Steam-Signatur exakt und wildcarded: 0 Treffer. 14 Prolog-Kandidaten: alle Fehltreffer
  (1–6 % Body-Übereinstimmung). Der WinGDK-Build ist mit anderem Codegen/Inlining gebaut.
- **Die Klassen-Layouts sind dagegen identisch:** Feld-Offsets `0x1AF9` (Flag), `0x25D0`,
  `0x3C0/0x3C8/0x3E0/0x3E8` (Zeit-Doubles) tauchen im WinGDK-Code unverändert auf,
  inkl. eines ausgelagerten Helpers `cmp byte [rdx+0x1AF9],0 → cmovne(+0xBC90 / +0x370)`
  bei `exe+0x266c8f0`.
- **Eindeutiger Hook-Anker gefunden:** der movsd-Cluster
  `F2 0F 10 ?? E8 03 00 00 F2 0F 10 ?? C0 03 00 00 F2 0F 5C ?? E0 03 00 00 F2 0F 5C ?? C8 03 00 00`
  matcht **genau 1×** (`exe+0x39ff8e8`, dieser Build). Basis-Register dort: `rbx` =
  Kamera-Objekt (Steam: `rdx`). Der Cluster liegt am Funktionsende (danach
  Cookie-Check/Epilog; Stores nach `[rbx+0x1860..0x1890]`) — für einen safetyhook-
  **Mid-Hook** irrelevant, Instruktionsgrenze genügt.
- Konsequenz für §9: Der Camera-Hook wird als Mid-Hook auf den movsd-Cluster gebaut
  (Signatur versionstolerant, genau-1-Treffer-Gate), Objektzugriff danach über das
  geteilte Layout. Risiko des Hooks sinkt von „hoch" auf „mittel".

## Addendum 2: Datenfluss des Proxy-Hooks (vollständig disassembliert)

Callback = Proxy-RVA `0x2040` (der 16-Byte-Patch springt dorthin, Installer `0x1E60`).
Er ist **reiner Datensammler** und ruft selbst keine Streamline-API.

**Was der Callback aus dem Kamera-Objekt (`rdx`) liest — das ist die Layout-Spezifikation
für unseren Port:**

| Offset | Typ | Bedeutung | Ziel |
|---|---|---|---|
| `+0x1AF9` | uint8 | Gate-Flag, muss != 0 sein | — |
| `+0x25D0..0x25DC` | 4× int32 | `FIntRect` Viewport (left/top/right/bottom), Gültigkeit 1..0x4000 | Render-Extent |
| `+0x3F0` | 128 B = FMatrix44**d** | **ProjectionMatrix** (LWC/double) | `cameraViewToClip`, daraus FOV/Aspect/Near |
| `+0x4F0` | 128 B = FMatrix44d | **ViewMatrix** (Orthonormalitäts-Check) | `cameraUp/Right/Fwd`, `clipToPrevClip` |
| `+0xB08` | 3× double | **Kamera-Weltposition** | `cameraPos` |
| `+0xBC8` | float | Skalenfaktor (WorldToMeters?), 1.0..1e6 — **im Constants-Build ungenutzt** (UNVERIFIED) | — |
| `+0x10`, `+0xBC60`, `+0xBC68` | ptr/double | nur Validitäts-Checks | — |

Objektgröße wird per `VirtualQuery` bis `+0xBC70` geprüft → das Objekt ist mit hoher
Wahrscheinlichkeit **`FViewInfo`/`FSceneView`** (Render-Thread, kein UObject; deshalb
nicht im Dumper-7-SDK). **Korrektur zur Anker-Analyse:** Die Felder `0x3C0/0x3C8/0x3E0/0x3E8`
(Zeit-Deltas), auf die unsere movsd-Signatur ankert, werden von der *gehookten
Spielfunktion* benutzt, **nicht** vom Callback. Für den Port zählt allein, dass wir einen
Zeiger auf dasselbe Objekt bekommen — die Feldliste oben ist die eigentliche Schnittstelle.

**Ablage:** Der Callback schreibt einen Snapshot unter SRWLock nach `.data 0x64320`
(Proj, camera-to-world, camPos, fovY, aspect, frameIndex, pixelCount) und sichert bei
Frame-Wechsel den Vorgänger nach `0x64460` (für `prevClipToClip`). Bei mehreren Views pro
Frame gewinnt der mit der größten `pixelCount` — so werden Shadow-/Reflection-Views
ausgesiebt. Das müssen wir 1:1 nachbauen.

**`sl::Constants`-Herkunft** (Aufbau in Proxy-Funktion `0x5B00`, `structVersion = 2`):
- **Aus dem Camera-Hook:** `cameraViewToClip`, `clipToPrevClip`, `cameraPos`,
  `cameraUp/Right/Fwd`, `cameraFOV` (`2·atan(1/Proj[1][1])`), `cameraAspectRatio`
  (`Proj[1][1]/Proj[0][0]`), `cameraNear` (`|Proj[3][2]|`, Fallback 10.0).
- **Aus NGX-Parametern:** `jitterOffset` (Jitter.Offset.X/Y), `mvecScale`
  (MV.Scale.X/Y ÷ MVec-Auflösung, Fallback 1.0), `reset`.
- **Lokal invertiert:** `clipToCameraView`, `prevClipToClip`.
- **Hartkodiert:** `clipToLensClip` = Identität, `cameraFar` = 1e8, `depthInverted` = true
  (Reversed-Z), `cameraMotionIncluded` = true, `motionVectors3D/Jittered/orthographic` = false,
  `motionVectorsInvalidValue` = 0, `cameraPinholeOffset` = 0.

**Aufrufort:** `slGetNewFrameToken` + `slSetConstants` laufen **im NGX-`EvaluateFeature`-Hook**
(Proxy `0x46A0`/`0x4740` → `0x4AF0` → `0x5B00`), nicht im Camera-Hook und nicht in Present.
Dort werden auch die Buffer getaggt: `slSetTagForFrame` mit **3 Tags** — Depth
(`kBufferTypeDepth`, NGX-Param "Depth"), MVec (NGX-Param "MotionVectors") und ein
drittes mit `resource = nullptr` (BufferType 53, vermutlich HUDless — explizites
„nicht vorhanden"). **Color/Output/HUDless werden nicht getaggt** → erklärt die
bekannten UI-Artefakte.

**DLSS-G-Aktivierung:** `slDLSSGSetOptions` mit `mode = eOn`, `numFramesToGenerate = 1`,
`numBackBuffers = 3`, `colorBufferFormat = R10G10B10A2_UNORM` im **Present-/Swapchain-Pfad**
(Proxy `0x7B80`), nicht im NGX-Pfad.

**Konsequenz für unsere Architektur:** Der Port braucht drei Hook-Punkte, die alle bereits
identifiziert sind — Camera-Mid-Hook (Anker `exe+0x39ff8e8`) als Datensammler,
NGX-`EvaluateFeature`-Detour für Tagging + Constants, und den Present-/Swapchain-Pfad für
DLSSG-Options. Die Reihenfolge und Arbeitsteilung übernehmen wir unverändert vom Proxy.

## Addendum 3: P1b — Validierungs-Hook widerlegt den movsd-Anker

Erster Validierungslauf (read-only Mid-Hook auf `exe+0x39ff8e8`, Basis `rbx`, 3 Dumps):
**`layout verdict: MISMATCH`.** Konkret:

- `+0x1AF9` gateFlag = **0** (erwartet != 0)
- `+0x3F0` und `+0x4F0` exakt **Identitätsmatrizen**, `+0xB08` Position = 0,0,0
- `+0x25D0` weder plausible `FIntRect` (Werte wie `left 288521790`) noch plausibler
  Pointer (`0x3e11333711327e3e`) → **beide Lesarten falsch, weil das Objekt falsch ist**
- Erster Hit bereits bei **+7,2 s**, also deutlich vor Renderer-Init (~22 s)
- Nur `+0xBC8 = 100` sah plausibel aus (UE-Default `WorldToMeters`) — Zufall bei diesem
  Objekt-Layout, kein Gegenbeweis.

**Schlussfolgerung:** Die Funktion bei `exe+0x39ff8e8` benutzt zufällig dieselben
Zeit-Delta-Offsets (`0x3C0/0x3E8`) wie die gehookte Steam-Funktion, operiert aber auf
einem anderen Objekttyp. Der Anker ist verworfen. Die Methodik hat funktioniert wie
beabsichtigt: Der Validierungs-Hook hat eine falsche Annahme in einem Testlauf
aufgedeckt, statt sie in die Implementierung zu tragen.

**Neues Ziel (P1c):** Der Getter bei `exe+0x266c8f0` (26 Bytes, sauberer Funktionsanfang):

```asm
80 BA F9 1A 00 00 00    cmp    byte ptr [rdx+0x1AF9], 0
48 8D 8A 90 BC 00 00    lea    rcx, [rdx+0xBC90]
48 8D 82 70 03 00 00    lea    rax, [rdx+0x370]
48 0F 45 C1             cmovne rax, rcx
C3                      ret
```

Das ist exakt das Flag-Auswahlmuster (`+0x1AF9` wählt zwischen `+0x370` und `+0xBC90`),
das auch die vom Nexus-Mod gehookte Steam-Funktion verwendet — hier als eigenständiger
Getter ausgelagert, mit `rdx` = View-Objekt. Signatur ist ohne Wildcards eindeutig und
enthält alle drei charakteristischen Offsets.

**Layout-Hypothese (UNVERIFIED, wird im nächsten Lauf geprüft):** Beginnt bei `+0x370`
eine UE5-`FViewMatrices` (Matrizen als `FMatrix44d`, je 128 B), ergäbe die übliche
Reihenfolge `+0x370` ProjectionMatrix, `+0x3F0` InvProjectionMatrix, `+0x470` ViewMatrix,
`+0x4F0` InvViewMatrix. Das würde erklären, warum der Nexus-Callback ausgerechnet `+0x3F0`
und `+0x4F0` liest — und die 4. Zeile der InvViewMatrix wäre unmittelbar die
Kamera-Weltposition. Der erweiterte Dump prüft beide Substruktur-Varianten
(`+0x370…` und `+0xBC90…`) und benennt die aktive anhand des Flags.

## Addendum 4: View-Objekt BESTÄTIGT (P1d) — Layout vollständig verifiziert

Methode: `.pdata`-gestützter Inline-Scan (603.930 Funktionseinträge, 1.992 Treffer über
1.217 Funktionen) → Rangliste nach Anzahl *verschiedener* Muster → Top-Kandidat
`exe+0x2697180` (Fragmente via chained unwind) mit fünf Mustern auf **`rdi`**.
Anschließend read-only Mid-Hooks per konfigurierbarer RVA.

**Ergebnis: TREFFER.** Beide `rdi`-Sites (`exe+0x26980b0`, `exe+0x2698223`) liefern
dasselbe Objekt mit voll plausiblen Werten; die `rsi`-Gegenprobe (`exe+0x1a0afdf`)
lieferte nichts. Gemessen bei aktivem DLSS auf 5120×1440 (32:9):

| Feld | Wert | Bewertung |
|---|---|---|
| `+0x1AF9` gateFlag | **1** → aktive Substruktur ist `+0xBC90` | wie vom Proxy erwartet |
| `+0x25D0` FIntRect | `0,0,3021,850` | **`FIntRect`-Lesart bestätigt** — DLSS-Renderauflösung (59 % von 5120×1440) |
| Aspect aus Projektion | 3.5556 | deckt sich mit 3021/850 = 3.554 → **Haupt-View** |
| fovY | 73.74° | plausibel |
| `+0xB08` Position | finit, konsistent mit View-Translation | ✔ |

**Der `+0x25D0`-Widerspruch aus Addendum 2 ist damit aufgelöst:** Es ist ein `FIntRect`.
Die Pointer-Lesart der Steam-Spielfunktion bezog sich auf eine andere Codestelle.

**Verifiziertes `FViewMatrices`-Layout** (Basis `+0x370`, zweite Kopie `+0xBC90`, Auswahl
per Flag `+0x1AF9`) — hergeleitet aus den echten Zahlenwerten, nicht geraten:

| Offset (Basis `+0x370`) | absolut | Inhalt | Beleg |
|---|---|---|---|
| `+0x000` | `0x370` | **ProjectionMatrix (gejittert)** | `M[2][0]/M[2][1]` = TAA-Jitter ≠ 0, `M[2][3]=1`, `M[3][2]=10` (Reversed-Z, Near=10) |
| `+0x080` | **`0x3F0`** | **Projektion OHNE Jitter** | identisch, aber `M[2][0]=M[2][1]=0` |
| `+0x100` | `0x470` | **InvProjectionMatrix** | exakte Kehrwerte: `1/0.375=2.6667`, `1/1.3333=0.75`, `1/10=0.1` |
| `+0x180` | **`0x4F0`** | **ViewMatrix** (world→view) | orthonormal ✔, Translation passt zu `+0xB08` |

**Damit ist die Datenversorgung des Nexus-Mods vollständig erklärt und bestätigt:**
Er liest `+0x3F0` = **unjitterte** Projektion für `cameraViewToClip` (korrekt — Streamline
will die Projektion ohne Jitter, der Jitter kommt separat als `jitterOffset` aus NGX) und
`+0x4F0` = ViewMatrix, deren 3×3 er transponiert, um Kamera-Basisvektoren zu erhalten
(= korrekte Inversion einer orthonormalen View-Matrix). Beide Offsets sind im WinGDK-Build
identisch belegt.

**Defekt in P1d (behoben in P1e):** Die Scan-Muster P6–P8 waren als `0F 10 ??` (`movups`)
spezifiziert. Der Code an Site 1 nutzt aber `movsd` (`F2 0F 10 ??`) — das Muster matchte
**innerhalb** der Instruktion, wodurch die Hook-Adresse einen Byte zu spät lag
(`0x26980b0` statt `0x26980af`). Folge: safetyhook relozierte `movups` statt `movsd`,
was die oberen 64 Bit von `xmm4` mit Fremddaten füllt statt zu nullen — praktisch
folgenlos, aber ein echter Verhaltenseingriff und damit ein Verstoß gegen die
Read-only-Zusage. Site 2 (`0x2698223`) ist korrekt ausgerichtet (echtes `movups`), und
**beide Sites lieferten identische Daten** — der Befund oben ist davon unberührt.
Konsequenz: Muster müssen präfixbewusst sein (`F2`/`F3`/`66`/REX vor `0F 10`).

**Nächster Schritt (P2):** versionstolerante Signatur statt harter RVA, Snapshot-Sammler
(global + Prev-Frame, Auswahl über größte Pixelzahl wie der Proxy), danach
Streamline-Bootstrap. Weiterhin offen: CVar-Schreibpfad.

**Testbedingung für alle Runtime-Läufe:** Das Spiel startet wegen eines Bugs immer mit
FSR1. DLSS muss im Menü aktiviert werden, sonst laufen weder NGX-Pfad noch die
DLSS-Renderauflösung — und ohne NGX gibt es später keine Depth/MVec/Jitter-Daten.

## Addendum 5: P2 abgeschlossen — Streamline initialisiert, DLSS-G BESTÄTIGT verfügbar

**Snapshot-Sammler (P2a/P2b) läuft stabil.** Signaturen (register-agnostisch, an
Struktur-Offsets verankert) lösen mit genau 1 Treffer auf; Site B `exe+0x2698223`,
Basisregister aus ModR/M dekodiert. Nach Behebung des Frame-Erkennungs-Bugs
(Vergleich lag auf der Projektions- statt der View-Matrix, dadurch fror der Zustand bei
konstantem FOV ein) fließen Live-Daten: Frame-Zähler 129 → 1440 in 20 s,
Kameraposition folgt der Bewegung, `publishes/stored`-Zähler belegen den Durchsatz.

**`slInit` erfolgreich** (`0 / eOk`) mit echten SL-2.12.0-Headern, Preferences als
`eUnreal`/`5.4`/eigene projectId, Plugin-Pfad auf `NativeDLSSG_Streamline\`,
Features DLSS-G + Reflex + PCL + DLSS. Streamlines eigenes Logging läuft in unser
diag.log (`[BoR][SL-log]`).

**Feature-Abfrage auf der echten GPU (Adapter 0, RTX 4070 Ti):**

| Feature | `slIsFeatureSupported` |
|---|---|
| **DLSS-G (Frame Generation)** | **`0 (eOk)` → SUPPORTED** |
| Reflex | `0 (eOk)` → SUPPORTED |
| PCL | `0 (eOk)` → SUPPORTED |
| DLSS (Super Resolution) | `0 (eOk)` → SUPPORTED |

`slGetFeatureRequirements(DLSS-G)`: D3D12 = YES, OS 10.0.26200 (nötig 10.0.19041) OK,
Treiber 610.74 (nötig 512.15) OK. Die Abfrage ohne Adapter meldet ebenfalls `eOk` —
OS/Treiber sind also nicht der limitierende Faktor. Adapter 1 (zweite Enumeration
derselben Karte) und der Software-Adapter melden erwartungsgemäß
`eErrorAdapterNotSupported`; für die Bewertung zählt Adapter 0.

**Damit ist die Machbarkeitsfrage der Executive Summary beantwortet:** Der WinGDK-Build
bringt DLSS-G nicht mit, aber Hardware, Treiber, OS und die Streamline-Runtime sind im
Prozess lauffähig, und die Kameradaten liegen validiert vor. Was fehlt, ist reine
Integrationsarbeit.

**Bekannte Einschränkungen / offene Punkte nach P2:**
- `frameIndex` zählt derzeit View-Gruppen, nicht präsentierte Frames (Zwischenheuristik);
  ersetzt durch `BeginFrame()` aus dem Present-Hook in P3.
- SL-Warnung `Ignoring plugin 'sl.pcl' since it has duplicated unique id` — unkritisch,
  aber beobachten.
- `slIsFeatureLoaded` meldet erwartungsgemäß nichts Sinnvolles, solange
  `slSetD3DDevice` nicht gerufen wurde.
- CVar-Schreibpfad weiterhin offen (aus P0).

**P3 — verbleibende Bausteine bis echter Frame Generation:**
1. **`slSetD3DDevice`** mit dem echten `ID3D12Device` des Spiels. Problem: SL will das
   Device unmittelbar nach seiner Erstellung; unser Diagnose-Thread läuft viel früher.
2. **Swapchain-Interposition** — DLSS-G gibt generierte Frames ausschließlich über SLs
   Proxy-Swapchain aus. Entweder IAT-Hook auf `CreateDXGIFactory*`/`D3D12CreateDevice`
   **vor** der Factory-Erstellung des Spiels (zeitlich machbar: ASI lädt bei +0 ms,
   DXGI/D3D12 erst bei ~22 s) oder `PreferenceFlags::eUseManualHooking` +
   `slUpgradeInterface`. **Konflikt:** ReShade liegt als `dxgi.dll` im Spielordner und
   proxyt dieselben Aufrufe; RenoDX hängt als ReShade-Addon daran. Die Ladereihenfolge
   muss experimentell geklärt werden.
3. **NGX-`EvaluateFeature`-Detour** für Depth/MotionVectors/Jitter/MV-Scale/Reset.
4. **`slSetTagForFrame`** (setzt `PreferenceFlags::eUseFrameBasedResourceTagging`
   voraus — im aktuellen Default NICHT gesetzt) und **`slSetConstants`** aus
   ViewState + NGX-Daten.
5. **`slDLSSGSetOptions`** (`eOn`, 1 generierter Frame, 3 BackBuffer) im Present-Pfad.

## Anhang: Verifikationsstatus der Hauptquellen

- ASI-Architektur: Code vollständig gelesen (Datei:Zeile-Belege in §2).
- DLSSMOD: Installer-Quelltext + Disassembly der Proxy-DLL; Kernaussagen (Runtime-Scan
  identisch, keine Disk-Patches, keine EXE-Namen im Binary, Streamline-API-Strings,
  eingebettete Camera-Signatur 4×, UTF-16-Pfad-Strings) unabhängig nachgeprüft.
- Game-Build: `package.manifest` + `global.ucas` + Dateisystem-Enumeration; Korrektur
  gegenüber Erstbefund: Fehlen von FFX-Modulen in `global.ucas` ist für UObject-lose
  Module beweisfrei → FI-Frage bleibt offen bis P0.

---

## Addendum 6: Abschluss — Projekt eingestellt, OptiScaler ist die Lösung

Stand 2026-08-07. Der Port wird **nicht weitergeführt**. Auf dem Zielsystem läuft DLSS
Frame Generation inzwischen über **OptiScaler 0.10** (installiert als `dxgi.dll`,
`Dx12Upscaler = dlss`, `HUDFix = true`) zusammen mit Streamline 2.12 — also über
„OptiFG mit Upscaler-FG-Source", nicht über FSR3-FG.

**Der Fehler, der diese Untersuchung in die falsche Richtung gelenkt hat:** In §8.4 stand
ursprünglich, OptiScaler könne ausschließlich FSR-3.1-Frame-Generation erzeugen. Das galt
für ältere Versionen und war zum Zeitpunkt der Untersuchung bereits überholt. Wäre das von
Anfang an klar gewesen, wäre OptiScaler die erste Empfehlung gewesen und nicht der
Fallback.

### Wo der eigene Port steht

Vollständig implementiert und im laufenden Spiel verifiziert:

- Streamline geladen und initialisiert (`slInit` = `eOk`)
- D3D12-Device und DXGI-Factory interposed (echte SL-Proxy-Objekte, alle 24
  vtable-Einträge inkl. `CreateSwapChainForHwnd` in `sl.interposer.dll`)
- `slSetD3DDevice` = `eOk`, DLSS-G/Reflex/PCL/DLSS auf der RTX 4070 Ti `SUPPORTED`
- View-State-Sammler liefert live unjitterte Projektion, ViewMatrix, Position, Rect
- NGX-`EvaluateFeature`-Detour liefert Depth, MotionVectors, Jitter, MV-Scale, Reset
- Alle vier Pflicht-Tags akzeptiert (Depth, MotionVectors, HUDLessColor aus dem
  NGX-`Output` nach dem Upscaler-Aufruf, Backbuffer/UI als explizites „nicht vorhanden")
- `slSetConstants` akzeptiert, `slDLSSGSetOptions(eOn)` = `eOk`, Reflex-Optionen gesetzt

**Blockiert bei:** DLSS-G generiert trotzdem keine Frames.
`numFramesActuallyPresented` bleibt 1, `estimatedVRAMUsageInBytes` 0, `DLSSGStatus` = 0
(keine Fehlerbits). Kein Fehlercode, dem man folgen könnte. Verbliebene Verdächtige, in
dieser Reihenfolge:

1. Die Swapchain hat **2 Backbuffer** (`Created swap-chain … buffers 2 (requested 3)`).
   DLSS-G erwartet 3. Eine Korrektur würde eine eigene COM-Hülle um die
   (bereits SL-eigene) Factory erfordern, um `BufferCount` bei der Swapchain-Erstellung
   anzuheben.
2. `eFailGetCurrentBackBufferIndexNotCalled` — laut `sl_dlss_g.h` müssen D3D-Integrationen
   `IDXGISwapChain3::GetCurrentBackBufferIndex` aufrufen. Unreal tut das offenbar nicht.
   Das Bit war nie gesetzt, könnte aber erst bei tatsächlichem FG-Anlauf gesetzt werden.
   Wir kommen an die Proxy-Swapchain nicht heran (die Factory ist SLs eigener Proxy,
   ihre `CreateSwapChain*`-Aufrufe laufen nicht durch unseren Wrapper) — offene Lücke.
3. Präsentation läuft über DWM-Komposition (`fullscreen iFlip is 0`), nicht über
   Independent Flip.

**Widerlegte Hypothesen** (dokumentiert, damit sie niemand erneut verfolgt):
Reihenfolge-Problem beim Einschalten (die FG-Puffer blieben nachweislich 83 s bestehen);
Reflex fehlt (Plugin geladen, Optionen akzeptiert); `slDLSSGGetState` vom falschen Thread
(die Abfrage lief immer schon aus dem NGX-Hook auf dem Render-Thread).

### Warum eingestellt

- OptiScaler erreicht das Ziel bereits und ist ausgereift.
- Es löst mit seinem HUD-Fix ein Problem, das dieser Port **strukturell nicht lösen kann**:
  Unreal komponiert das HUD direkt in den Backbuffer, es gibt keine separate UI-Ebene zum
  Taggen. Selbst mit generierten Frames hätte der Port ein flimmerndes HUD.
- Der verbliebene Weg ist offen, nicht kurz: COM-Hülle um die Factory, danach die nächste
  Unbekannte.

### Was aus dieser Arbeit weiterhin nützlich ist

- Die Untersuchung selbst (Addenda 1–5): belastbares Wissen über den WinGDK-Build.
- Die Diagnose-Werkzeuge in `src/diagnostics.cpp`, alle opt-in und default aus:
  Modul-Dump mit Watcher, PE-Sections, CVar-String-Scan + Set/Readback-Sonde,
  `.pdata`-gestützter Funktionsauflöser, Inline-Zugriffs-Scan mit Ranking und der
  read-only Layout-Validierungs-Hook. Damit lässt sich in diesem Spiel jede
  Engine-Struktur finden und verifizieren, statt sie zu raten.
- `src/viewstate.cpp`: verifizierter Zugriff auf `FViewMatrices` des Haupt-Views.
- Die reparierte `Hook::HookIATByName` (die alte `HookIAT` konnte per Konstruktion nie
  treffen — siehe Commit-Historie).

### Sicherheitshinweis

`[Diagnostics] Enabled` ist der Hauptschalter für alles hier Beschriebene. Solange er
`false` ist, wird nichts gehookt. **Wer ihn wieder einschaltet, während OptiScaler
installiert ist, muss `RedirectGraphicsInit = false` und `[DLSSG] Enable = false` lassen** —
sonst streiten sich zwei Systeme um denselben Streamline-Stack.

---

## Addendum 7: Port wieder aufgenommen — die Factory ist jetzt erreichbar

Stand 2026-08-09. Die Einstellung aus Addendum 6 wird zurückgenommen. Begründung des
Nutzers: natives DLSS-G ist OptiFG deutlich vorzuziehen, und der Blocker war nie ein
Rätsel, sondern eine benannte, ungebaute Korrektur.

**Was Addendum 6 als „eine eigene COM-Hülle um die Factory" beschrieb, ist gebaut** —
ohne Hülle. Statt eines vollständigen `IDXGIFactory7`-Wrappers mit rund vierzig
Weiterleitungsmethoden klont `src/swapchain.cpp` die vtable genau des einen
Factory-Objekts, das `sl.interposer.dll` zurückgibt, und ersetzt zwei Einträge:
`CreateSwapChain` (10) und `CreateSwapChainForHwnd` (15). Alles andere zeigt weiter auf
Streamlines eigenen Code. `safetyhook::VmtHook` tauscht dabei nur den vtable-Zeiger dieses
Objekts, keine andere Factory im Prozess ist betroffen. Eingehängt wird an der letzten
Stelle, an der der Zeiger noch uns gehört: `CreateFactoryCommon` in `src/gfxinit.cpp`,
unmittelbar vor dem `return` ans Spiel.

Damit sind die ersten beiden Verdächtigen aus Addendum 6 adressiert:

1. **BufferCount.** Die Detours heben ihn auf einer *Kopie* der Beschreibung auf
   mindestens 3 an; die Struktur des Spiels wird nie beschrieben. `ResizeBuffers` (13) und
   `ResizeBuffers1` (39) klemmen denselben Wert nach, sonst fiele er beim ersten
   Auflösungswechsel zurück. Schalter: `[DLSSG] ForceBackBufferCount`, 0 schaltet die
   Korrektur ab und behält Logging und Punkt 2 — damit sind beide Verdächtigen getrennt
   testbar.
2. **`eFailGetCurrentBackBufferIndexNotCalled`.** Die zurückgegebene Swapchain wird
   ebenfalls vtable-geklont; `Present` (8) und `Present1` (22) rufen vor dem Weiterleiten
   `IDXGISwapChain3::GetCurrentBackBufferIndex`. Ob das Objekt diese Schnittstelle
   überhaupt führt, wird einmalig per `QueryInterface` geklärt — auch weil Index 39 sonst
   hinter das Ende der vtable schriebe. Die Referenz wird sofort wieder freigegeben:
   eine gehaltene Referenz auf die Swapchain überlebte keinen Resize.

**Offen und im selben Lauf zu klären:** Die Zeile `Created swap-chain … buffers 2
(requested 3)` stammt aus Streamlines eigenem Log, nicht aus unserem. Ob die „2" die
Anforderung des Spiels oder das Ergebnis war, war deshalb nie belegt. Beide Detours loggen
jetzt zuerst, was das *Spiel* angefordert hat, und nach der Erstellung, was die Swapchain
tatsächlich meldet. Meldet sie trotz Korrektur weniger Puffer als angefordert, schreibt
das Modul das ausdrücklich hin — dann liegt es nicht am BufferCount.

Verdächtiger 3 (DWM-Komposition statt Independent Flip) ist unangetastet. Die Swap-Effect
wird nur berichtet, nie umgeschrieben: das Präsentationsmodell eines Spiels still zu
ändern, das etwas anderes angefordert hat, repariert weniger als es bricht.

**Zur HUD-Frage aus Addendum 6:** Das Argument, der Port könne strukturell nur ein
flimmerndes HUD liefern, trifft in dieser Form nicht mehr zu. `HUDLessColor` wird seit P4
aus der NGX-`Output`-Ressource getaggt — also aus dem fertig hochskalierten Bild *vor* der
UI-Komposition, genau der Definition des Tags. Was fehlt, ist `UIColorAndAlpha`; die geht
als ausdrückliches „nicht vorhanden" raus. Ob das reicht, entscheidet sich am Bild, nicht
am Argument.

Neue Schalter, beide unter `[DLSSG]`: `ForceBackBufferCount` (Default 3) und
`CallBackBufferIndex` (Default true). Beide greifen nur, wenn `ObserveGraphicsInit` und
`RedirectGraphicsInit` ohnehin an sind — die Kette bleibt fail-closed.

---

## Addendum 8: Drei Verdächtige erledigt — übrig bleibt der VSync-Zustand

Lauf vom 2026-08-09, 07:53–07:55, mit dem Swapchain-Hook aus Addendum 7. DLSS wurde bei
+73 s im Menü ausgewählt; danach lief die Sitzung noch rund sieben Sekunden.

**Verdächtiger 1 (BufferCount) ist WIDERLEGT.** Die Detour-Zeile sagt es direkt:

```
CreateSwapChain: the game asked for BufferCount 3, 5120x1440, format 24,
                 swap effect FLIP_DISCARD, windowed yes, flags 0x802
swapchain 0x…6f0 hooked. IDXGISwapChain3: yes. Actual buffers: 3.
```

Das Spiel fordert selbst schon drei Puffer an, die Korrektur war ein No-Op. Damit ist auch
Streamlines Zeile `Created swap-chain … buffers 2 (requested 3)` endlich lesbar: sie
beschreibt die *native* Kette, die Streamline selbst hinter seinem Proxy anlegt, nicht die
Anforderung des Spiels. Sie war nie ein Befund über uns. Bemerkenswert nebenbei: das Spiel
benutzt `IDXGIFactory::CreateSwapChain` (Index 10), nicht `CreateSwapChainForHwnd`.

**Verdächtiger 2 (`eFailGetCurrentBackBufferIndexNotCalled`) ist erledigt.**
`GetCurrentBackBufferIndex is now called once per frame: yes` — und das Statusbit war
ohnehin nie gesetzt.

**Verdächtiger 3 (DWM-Komposition) ist weitgehend erledigt.** `RSYNC: … fullscreen iFlip
is 1` in der Mehrzahl der Stichproben. Independent Flip läuft, anders als im Lauf, der zu
Addendum 6 führte.

**Auch die fehlenden Common Constants sind kein Thema mehr.** Die Warnung
`missing common constants - Frame Generation will be disabled for the frame` läuft bis
+72,7 s und hört mit dem ersten Tagging auf. Zwischen Early-Enable und der DLSS-Auswahl im
Menü ist sie erwartet; danach kommt sie nicht wieder.

**Trotzdem generiert DLSS-G nichts.** In dem Fenster, in dem alles grün ist — vier Tags
akzeptiert, Konstanten akzeptiert, `slDLSSGSetOptions(eOn)` = eOk, `status raw 0x00000000`
ohne ein einziges Fehlerbit — bleibt `FRAMES PRESENTED` bei 1 pro Stichprobe und
`estimated VRAM` bei 0 Bytes, obwohl `eRequestVRAMEstimate` gesetzt ist. Eine VRAM-Schätzung
von 0 heißt: DLSS-G hat seinen Arbeitssatz nie angelegt, das Feature ist nie angelaufen.

**Was als einzige rote Zeile übrig bleibt**, durchgehend über die ganze Sitzung, rund
einmal pro Frame (985 gefaltete Wiederholungen in 5 s):

```
ERROR vsyncState.cpp:50[updateFromNVAPI]
RSYNC: Inconsistency detected! NVAPI bCplVsyncOn=1
       but DRS VSync mode=0x60925292 (App-Controlled)
```

Der NVIDIA-Treiber meldet gleichzeitig „Control-Panel-VSync ist an" und „das Profil
überlässt VSync der Anwendung". Streamlines VSync-Zustandsautomat kann sich nicht
entscheiden — und der taktet die Präsentation von DLSS-G. Es ist die einzige `ERROR`-Zeile
in dem Fenster, in dem alle anderen Zeilen `eOk` melden. `checkGsyncAndVsync` meldet in
derselben Sitzung `VSync enabled is 0`, also genau der Widerspruch aus der Fehlerzeile.

**Nächster Schritt, ohne Codeänderung:** VSync im NVIDIA-Profil für dieses Spiel explizit
setzen, so dass beide Quellen übereinstimmen (bei `syncInterval 0` plus `ALLOW_TEARING`
und aktivem iFlip ist „Aus" bzw. „3D-Anwendungseinstellung verwenden" das Passende), dann
mit einer längeren Sitzung als sieben Sekunden erneut messen. Bleibt `FRAMES PRESENTED`
danach bei 1, ist der VSync-Zustand ebenfalls widerlegt und der nächste Kandidat ist die
native Zwei-Puffer-Kette hinter Streamlines Proxy.

---

## Addendum 9: VSync-Hypothese widerlegt — und ein bisher übersehener Unterschied

Lauf vom 2026-08-09, 08:12–08:14, rund 125 s, mit explizit gesetztem VSync im
NVIDIA-Profil.

**Die Einstellung ist angekommen und hat den Fehler beseitigt:** `RSYNC: Inconsistency
detected` kommt im gesamten Log kein einziges Mal mehr vor (vorher rund einmal pro Frame).
Das Profil hat die WinGDK-EXE also gematcht.

**Geändert hat es nichts.** `FRAMES PRESENTED` bleibt bei 1 pro Stichprobe, `estimated VRAM`
bei 0 Bytes, `status raw 0x00000000`. Tags und Konstanten laufen sauber durch — die
NGX-Zeile meldet über die ganze Sitzung `tagged 138 (4 tags/call, hudless 138)
constants 138 | skipped: view 0 prev 0 data 0`. Die VSync-Hypothese aus Addendum 8 ist
damit **widerlegt**. Nebenbei: `fullscreen iFlip` steht in diesem Lauf auf 0 statt 1, ohne
dass sich am Ergebnis etwas ändert — auch Verdächtiger 3 erklärt nichts.

Bestätigt wurde dabei der Overlay-Schalter: bei +93,6 s ging `slDLSSGSetOptions(… eOff)`
= eOk raus, bei +95,3 s wieder `eOn`. Der Live-Toggle und der neue Aus-Pfad funktionieren.

**Das Log ist ausgereizt.** Streamline läuft bereits auf `eVerbose`. In der Frühphase
protokolliert `dlfgPresent` pro Frame `missing common constants`; sobald das Tagging
einsetzt, verstummt der Pfad vollständig — keine Warnung, kein Fehler, keine Aktivität.
Er findet also alles, was er braucht, und generiert trotzdem nicht.

**Ein Unterschied, der bisher nicht gewürdigt wurde:** Das Spiel erzeugt seine Swapchain
über `IDXGIFactory::CreateSwapChain` (vtable-Index 10, die alte Schnittstelle) — im
gesamten Log kein einziger `CreateSwapChainForHwnd`. Für einen UE5-DX12-Titel ist das
ungewöhnlich, und praktisch jede DLSS-G-Integration draußen läuft über den modernen Pfad.
Streamline wickelt die alte Schnittstelle zwar ein (der Proxy existiert, `cloneFakeBuffers`
läuft, die FG-Puffer bleiben erhalten), aber ob sein DLSS-G-Präsentationspfad dort
vollständig greift, ist offen. Das Fehlerbild passt: alles akzeptiert, kein Fehlerbit,
nichts generiert.

**Zwei nächste Schritte, in dieser Reihenfolge:**

1. **Gegen eine funktionierende Referenz auf derselben Maschine diffen.** OptiScaler 0.10
   fährt auf genau diesem Build echtes DLSS-G. Sein Streamline-Log bei gleicher
   Ausführlichkeit zeigt, wie ein *laufendes* DLSS-G auf diesem Spiel aussieht: welche
   Tags, welche Reihenfolge, welche Optionen, welche Swapchain. Kostet keine Zeile Code
   und ist die einzige verbliebene Quelle für echte Vergleichsdaten.
2. **Den Erzeugungspfad umschreiben.** Unser Factory-Detour besitzt den Aufruf inzwischen;
   er könnte den Legacy-`CreateSwapChain` in ein `CreateSwapChainForHwnd` übersetzen
   (HWND aus `OutputWindow`, Fullscreen-Desc aus `Windowed`). Bounded, aber eine echte
   Verhaltensänderung an der Präsentation — erst nach Schritt 1.

---

## Addendum 10: Abgleich gegen OptiScalers DLSS-G-Backend

Verglichen wurde `OptiScaler/framegen/dlssg/DLSSG_Dx12.cpp` (plus `IFGFeature.cpp`,
`Streamline_Hooks.cpp`) gegen unser `src/dlssg.cpp`. OptiScaler ist hier eine gültige
Referenz, und zwar aus einem Grund, der vorher nicht sauber getrennt war: es hat **zwei**
Einstellungen. `FGInput=dlssg` ist laut eigener Doku „limited to games that use Streamline
and DLSSG" — das kann dieses Spiel nicht liefern. `FGOutput=dlssg` dagegen „requires
streamline dlls inside 'OptiScaler/streamline' folder": OptiScaler bringt seinen eigenen
Streamline-Stack mit und fährt echtes DLSS-G als Generator, unabhängig davon, ob das Spiel
Streamline kennt. Auf diesem Titel läuft also `FGInput=upscaler` + `FGOutput=dlssg` — genau
unsere Architektur.

**Was übereinstimmt** (und damit als Fehlerquelle ausscheidet):

- Beide laden `sl.interposer.dll` selbst, initialisieren SL mit dem Device des Spiels und
  rüsten die Factory über `slUpgradeInterface` hoch.
- **Der Legacy-Pfad ist unschuldig.** OptiScaler erzeugt seine FG-Swapchain ebenfalls mit
  `factory->CreateSwapChain(cmdQueue, desc, swapChain)`. Die Spur aus Addendum 9 ist damit
  widerlegt.
- `queueParallelismMode`: OptiScaler setzt `eBlockPresentingClientQueue` explizit — das ist
  der Enum-Wert 0 und damit exakt unser Default. Kein Unterschied.
- `sl::Constants`: gleiche Form. Insbesondere teilen beide die MV-Skalierung durch die
  Breite bzw. Höhe der Motion-Vector-Ressource; `depthInverted`, `cameraMotionIncluded`,
  `jitterOffset` und `reset` stimmen überein.
- Generiert wird in beiden Fällen innerhalb von Streamlines Proxy-Swapchain.

**Der eine strukturelle Unterschied.** OptiScalers `Present()` endet mit
`return Dispatch();` — und `Dispatch()` ist die Funktion, die `slDLSSGSetOptions`,
`slSetConstants` und über `SetResource` auch `slSetTagForFrame` absetzt. Options,
Konstanten und Tags gehen also **aus dem Present-Pfad heraus, unmittelbar bevor der Frame
präsentiert wird**. Wir setzen alles drei aus dem NGX-`EvaluateFeature`-Detour ab, also
während des Upscaling-Passes auf dem Render-Thread, einen ganzen Pass früher.

Dazu passend die Buchführung: OptiScaler übergibt `slGetNewFrameToken` eine **eigene**
`frameId` aus einem Zähler, der in `Present()` hochgezählt wird (`_frameCount`,
`willDispatchFrame`), und hält einen Ringpuffer über `BUFFER_COUNT` Frames, damit jede
Ressource für genau den Frame getaggt wird, zu dem sie gehört. Es verweigert den Dispatch,
solange `Depth` und `Velocity` für diesen Index nicht als bereit markiert sind. Wir
übergeben `nullptr`, lassen Streamline zählen und taggen, was der aktuelle NGX-Aufruf
gerade liefert.

DLSS-G liest Tags und Konstanten beim Present für den Frame-Index zurück, den es gerade
präsentiert. OptiScaler erzwingt die Deckung, indem es beides im selben Aufruf erledigt.
Bei uns liegen zwischen Setzen und Zurücklesen ein Renderpass und ein fremder Zähler. Das
Fehlerbild passt: kein Fehlerbit, keine Warnung, nichts generiert.

Zwei kleinere Abweichungen: OptiScaler taggt `UIColorAndAlpha` mit einer echten Ressource
(die sein HUDFix erzeugt), wir mit `nullptr`; und es sendet `slDLSSGSetOptions(eOn)` in
jedem Frame neu, wir nur bei Änderung.

**Vorgehen.** Das Teil, das für die Umstellung gefehlt hat, existiert seit Addendum 7: der
Present-Hook auf der Proxy-Swapchain. Die NGX-Ressourcen müssen weiterhin im NGX-Detour
gelesen werden — das ist die einzige Stelle, an der Depth, Motion Vectors und Jitter
überhaupt zu bekommen sind. Aber statt sie dort abzusetzen, werden sie pro Frame
zwischengelegt; Token, Konstanten, Tags und Options gehen dann aus dem Present-Detour raus,
direkt bevor weitergeleitet wird.

---

## Addendum 11: Der Aufrufort war es nicht — aber zwei Optionsfelder waren falsch

Lauf vom 2026-08-09, 09:11–09:13, mit `SubmitFromPresent = true`.

**Die Umstellung greift nachweislich.** Das Log zeigt
`FIRST TAG SUBMISSION - from the PRESENT path`, `slSetTagForFrame [present]: 5 tag(s),
frame token 1, viewport 0, command list 0x0000000000000000` = `eOk`, und über die ganze
Sitzung 136 Tokens und 136 getaggte Frames pro Zwei-Sekunden-Fenster. Die Null-Command-List
wird akzeptiert, wie sl_core_api.h es für reine `eValidUntilPresent`-Tags zusagt.

**Am Ergebnis ändert es nichts.** `FRAMES PRESENTED` bleibt 1, `estimated VRAM` 0,
`status raw 0x00000000`. Der Aufrufort allein war es also nicht.

Beim erneuten Feldvergleich der `DLSSGOptions` sind dafür zwei Werte aufgefallen, die wir
**falsch** behauptet haben. sl_dlss_g.h markiert `numBackBuffers`, die beiden
mvecDepth-Größen, die beiden Color-Größen und die drei Formatfelder als „Optional" — wir
haben alle gefüllt:

- `numBackBuffers = 3`, während Streamlines eigenes Log die native Kette hinter seinem Proxy
  als `buffers 2 (requested 3)` meldet.
- `colorBufferFormat = 10` (das Format der NGX-`Output`-Ressource, R16G16B16A16_FLOAT),
  während der Backbuffer laut unserem eigenen Swapchain-Hook **Format 24**
  (R10G10B10A2_UNORM) hat. Das Feld ist als „native format used for the SWAP-CHAIN back
  buffers" dokumentiert, nicht als Format dessen, was wir als HUDLessColor übergeben.

OptiScalers funktionierendes Backend setzt genau drei Felder — `mode`,
`numFramesToGenerate`, `queueParallelismMode` — und lässt die Runtime den Rest an der
Swapchain messen, die sie ohnehin besitzt. Ein optionales Feld, das man falsch angibt, ist
strikt schlechter als eines, das man wegläs
st: es ist eine Behauptung, die DLSS-G keinen
Grund hat anzuzweifeln und jeden Grund, danach zu planen.

Beide Aufrufstellen (EARLY und FULL) senden jetzt nur noch die drei Felder plus
`eRequestVRAMEstimate`, das ausschließlich die VRAM-Schätzung füllt. Was wir behauptet
hätten, schreibt die FULL-Zeile weiterhin zur Kontrolle ins Log.

**Korrektur zu einem Zwischenbefund:** Die `flipMetering`-Zeilen sind kein neues Signal.
Sie stehen schon bei +5,5 s (`pfnNvAPI_SetFlipConfig API available`,
`Driver reports SetFlipConfig V2 support`) und +9,4 s (`Achieved 'good' FC feedback state`)
im Log; sie waren in früheren Läufen nur nicht sichtbar, weil dort nach WARN/ERROR
gefiltert wurde.

**Falls auch das nichts ändert**, ist der nächste Schritt kein weiterer Einzelversuch,
sondern der Referenzlauf: OptiScaler mit `FGInput=upscaler` und `FGOutput=dlssg` auf
demselben Spiel, Streamline-Log bei gleicher Ausführlichkeit, und die beiden Sitzungen
nebeneinander.

---

## Addendum 12: Streamline hatte gar kein Device — der Agility-SDK-Pfad

Lauf vom 2026-08-09, 09:20. Das Overlay zeigte etwas, das in keinem Log vorher aufgefallen
war: „Frames presented: waiting for the first DLSS-G state query" bei gleichzeitig 21030
Presents durch unseren Hook. Also lief alles — nur die DLSS-G-Zustandsabfrage nie.

Die Zusammenfassung von GfxInit sagt es in einer Zeile:

```
redirection state: armed = yes, disabled = no, Streamline ready = yes, device handed to SL = no.
```

Und Streamline selbst, ab der Swapchain-Erstellung einmal pro Frame:

```
ERROR pluginManager.cpp:1331[initializePlugins] D3D or VK API hook is activated without
device being created, did you forget to call `slSetD3DDevice` ...?
```

**Ursache:** `D3D12CreateDevice` kommt im ganzen Log **null Mal** vor. Die 60-Sekunden-Liste
der abgefangenen Aufrufe enthält aus `d3d12.dll` nur `D3D12GetInterface` und
`D3D12SerializeVersionedRootSignature`. `D3D12GetInterface` ist der **Agility-SDK**-Einstieg
— passend zum `D3D12`-Unterordner im Spielverzeichnis: das Device entsteht über
`ID3D12DeviceFactory`, nicht über den schlichten Export, den gfxinit umleitet. `d3d12.dll`
ist außerdem ein Delay-Import, es gibt also auch keinen statischen IAT-Eintrag zum Haken.

Ohne Device initialisiert Streamline **keines** seiner Plugins. Alles danach — Tags,
Konstanten, Optionen — geht in eine Runtime, die nicht handeln kann, und zwar lautlos:
unsere eigenen Aufrufe liefern weiterhin `eOk`.

Das erklärt rückblickend nicht alle früheren Läufe — dort war `slSetD3DDevice` erfolgreich
(die EARLY-`slDLSSGSetOptions` bei +5,2 s belegt es). Der Build wechselt den Device-Pfad
also offenbar; umso wichtiger ist eine Lösung, die von beiden Wegen unabhängig ist.

**Korrektur.** Die Swapchain-Erstellung ist die eine Stelle, an der das Device erreichbar
ist, egal wie es entstanden ist: eine D3D12-Swapchain wird **aus der Command-Queue**
erzeugt, und eine Queue kennt ihr Device. Unser Factory-Detour übergibt es jetzt dort per
`slSetD3DDevice`, bevor der Aufruf weitergereicht wird — also noch rechtzeitig, damit
Streamline seine Proxy-Swapchain mit angehängter Frame Generation baut. `gfxinit` behält
seinen Weg; wer zuerst kommt, gewinnt, der zweite sieht `Streamline::Device()` bereits
gesetzt und tut nichts.

Zusätzlich meldet das Overlay diesen Zustand jetzt selbst: „Streamline has NO device —
frame generation cannot start." Er war bisher nur im Log sichtbar, und auch dort nur, wenn
man nach der richtigen Zeile gesucht hat.

---

## Addendum 13: Alles akzeptiert, Device gesetzt — und weiterhin kein generierter Frame

Lauf vom 2026-08-09, 09:28–09:30, mit der Device-Übergabe aus der Swapchain-Erstellung.

**Die Korrektur greift.** `slSetD3DDevice returned 0 (eOk) - the device was handed over
HERE, from swapchain creation` bei +6188 ms, also **vor** dem Swapchain-Bau. Danach:

- `slDLSSGSetOptions [EARLY, before swapchain creation] … = 0 (eOk)`
- `FG swapchain buffers: RETAINED` — die Frame-Generation-Puffer überleben die Erstellung
- der `initializePlugins`-Fehler kommt nur noch einmal vor (vor der Übergabe) statt
  hunderte Male pro Sekunde
- `missing common constants` nur noch dreimal in der Frühphase, danach Ruhe
- 132 Frame-Tokens, 132 Tag-Aufrufe à 5 Tags inkl. HUDLessColor, 132 Konstanten pro
  Zwei-Sekunden-Fenster, `skipped: view 0 prev 0 data 0`
- `slDLSSGSetOptions [FULL] … = eOk`

Das ist der erste Lauf, in dem die gesamte Kette nachweislich intakt ist.

**Ergebnis unverändert:** `FRAMES PRESENTED` 1, `estimated VRAM` 0 Bytes,
`status raw 0x00000000`.

Die einzige verbliebene Auffälligkeit ist dieselbe wie in Addendum 8, und sie liegt
innerhalb von Streamline:

```
dlfgSwapchain.cpp:203[linkSwapchainToCmdQueue]
Created swap-chain 0x18e51d04020 (5120,1440) - buffers 2 (requested 3)
```

Das Spiel fordert 3 an, unser Detour reicht 3 weiter, unser Proxy meldet 3 — und
Streamline legt seine native Kette mit 2 an, obwohl 3 angefordert waren. Ob das ein Befund
oder normale SL-Buchführung ist, lässt sich von außen nicht entscheiden.

**Damit ist der Punkt erreicht, an dem weitere Einzelhypothesen nichts mehr wert sind.**
Widerlegt sind inzwischen: BufferCount, `GetCurrentBackBufferIndex`, Independent Flip, der
VSync-Zustand, der Legacy-Erzeugungspfad, der Aufrufort der Submission, die falsch
behaupteten Optionsfelder und das fehlende Device. Jede davon war plausibel, jede kostete
einen Lauf.

**Nächster und einziger sinnvoller Schritt: der Referenzlauf.** OptiScaler mit
`FGInput=upscaler` und `FGOutput=dlssg` auf demselben Spiel und derselben Maschine,
Streamline auf `eVerbose`, und die beiden Sitzungen Zeile für Zeile nebeneinander. Wir
haben dann zwei Läufe derselben Runtime auf derselben Hardware, von denen einer generiert
und einer nicht — das ist eine Art von Evidenz, die aus unserem Log allein nicht mehr zu
gewinnen ist.

Nebenbei korrigiert: die Zeile `redirection state: … device handed to SL = no` fragt jetzt
Streamline statt der eigenen Buchführung von gfxinit. Sie meldete „no", während die
Übergabe über den neuen Weg längst stattgefunden hatte.

---

## Addendum 14: Der Referenzlauf — Streamline erweitert die Kette bei OptiScaler, bei uns nicht

Referenzlauf vom 2026-08-09, 09:37, OptiScaler mit `FrameGen.FGInput: Upscaler` und
`FrameGen.FGOutput: DLSSGWithNvngx`, dieselbe Maschine, dasselbe Spiel, derselbe
Streamline 2.12. Dieser Lauf **generiert** — belegt durch
`dlfgPresent.cpp:1030[presentCommon] DLSS-G interpolation state changed from disabled to
enabled (mode=sl::DLSSGMode::eOn)`. Diese Zeile fehlt in jedem unserer Läufe.

**Der harte, quantitative Unterschied:**

```
OptiScaler:  Created swap-chain 0x263423da850 (5120,1440) - buffers 6 (requested 3)
unser Port:  Created swap-chain 0x18e51d04020 (5120,1440) - buffers 2 (requested 3)
```

Die vollständige Erstellungssequenz im Referenzlauf zeigt, woher die 6 kommen. Das Spiel
fordert `Count: 3, Flags: 802` an. Danach ruft **Streamline selbst** ein zweites
`CreateSwapChain` mit `Count: 6, Flags: 842` — es verdoppelt die Kette und setzt
`DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT`. Unmittelbar danach laufen
`cloneFakeBuffers` und fünf `vram alloc [sl.dlss_g …]`. Bei uns passiert diese Erweiterung
nicht.

**Was den Unterschied NICHT erklärt.** Die Reihenfolge widerlegt unsere `EarlyEnable`-
Prämisse: OptiScaler ruft `slDLSSGSetOptions` zum ersten Mal bei +09:38:05, also
**23 Sekunden nach** der Swapchain-Erstellung um +09:37:42. Streamline erweitert die Kette
trotzdem — zu einem Zeitpunkt, an dem DLSS-G noch nie eingeschaltet war. Die Annahme aus
dem `EarlyEnable`-Block, SL entscheide beim Swapchain-Bau anhand des DLSS-G-Modus, ist
damit hinfällig.

**Was ihn erklären könnte.** Der Weg zur Factory ist ein anderer:

| | Factory |
|---|---|
| OptiScaler | Spiel bekommt die **echte** DXGI-Factory; bei der Swapchain-Erstellung ruft OptiScaler `slUpgradeInterface` darauf → SL-Log: `sl.cpp:679 Upgrading IDXGIFactory to use SL proxy` |
| unser Port | `CreateDXGIFactory*` wird auf `sl.interposer.dll` umgeleitet, das Spiel bekommt sofort SLs Proxy |

`Upgrading IDXGIFactory to use SL proxy` kommt in unserem Log **null Mal** vor. Eine
Factory, die direkt aus dem Interposer stammt, durchläuft also einen anderen Pfad als eine
nachträglich hochgerüstete — und offenbar einen, bei dem DLSS-G sich nicht an die Swapchain
hängt.

**Nächster Schritt:** den Weg des Referenzlaufs nachbauen. Die Umleitung von
`CreateDXGIFactory*` auf den Interposer entfällt; das Spiel bekommt die echte Factory, und
unser Detour ruft `slUpgradeInterface` darauf, bevor die Swapchain erzeugt wird. Das ist
kein Rateversuch mehr, sondern das Nachstellen einer Sequenz, die auf dieser Maschine
nachweislich generiert.

---

## Addendum 15: Factory-Route widerlegt — und der Early-Enable steht im Verdacht

Lauf vom 2026-08-09, 10:08–10:10, mit `FactoryMode = upgrade`.

**Die Route funktioniert wie beabsichtigt.** `slUpgradeInterface returned 0 (eOk)`, der
Zeiger wird ersetzt (`0x…36e0 -> 0x…1820`), und Streamlines eigene Zeile
`Upgrading IDXGIFactory to use SL proxy` steht 54× im Log — die hatte auf der
Interposer-Route **null** Treffer.

**Und sie ändert nichts.** `Created swap-chain … buffers 2 (requested 3)`, kein
`interpolation state changed`, `FRAMES PRESENTED` 1. Die Factory-Route ist damit widerlegt.

**Der Lauf zeigt dafür etwas Genaueres.** Die Sequenz um die Swapchain-Erstellung:

```
Hook sl.dlss_g:slHookCreateSwapChain:before - OK      (alle DLSS-G-Hooks sitzen)
slDLSSGSetOptions() is called on the thread 40808     <- unser EARLY eOn
linkSwapchainToCmdQueue] Created swap-chain … buffers 2 (requested 3)
cloneFakeBuffers: ENTRY - width=5120, height=1440, format=24, bufferCount=2
vram alloc [sl.dlss_g 1..5]                            (28/56/84/112/140 MB)
flushAll] Flushing all worker queues
vram free  [sl.dlss_g 4..0]                            (alles wieder weg)
collectGarbage] Destroyed …(nv.sl.dlss_g.tex2d.fake-swapchain-buffer)
cloneFakeBuffers: ENTRY - … bufferCount=2              (zweiter Anlauf, wieder 2)
```

DLSS-G legt seinen Arbeitssatz an — dieselben fünf Blöcke wie im Referenzlauf — und gibt
ihn sofort wieder frei. Der Unterschied liegt allein in `bufferCount=2` gegen 6.

**Der Verdacht, und diesmal mit Reihenfolge belegt:** Unser EARLY-`slDLSSGSetOptions(eOn)`
steht *unmittelbar vor* `linkSwapchainToCmdQueue`. Im Referenzlauf kommt das erste
`slDLSSGSetOptions` **23 Sekunden nach** der Erstellung — DLSS-G hat beim Bau der Kette
also gar keine Optionen, und Streamline rechnet 3 × 2 = 6. Bei uns liegen Optionen vor,
und es kommen 2 heraus.

Der `EarlyEnable`-Mechanismus war auf der Annahme gebaut, Streamline entscheide beim
Swapchain-Bau anhand des DLSS-G-Modus und verwerfe die FG-Puffer, wenn er aus ist. Addendum
14 hat diese Annahme bereits widerlegt; dieser Lauf legt nahe, dass der frühe Aufruf nicht
nur überflüssig, sondern **schädlich** ist: er lässt Streamline die Kette gegen Optionen
dimensionieren, die zu diesem Zeitpunkt noch gar nicht vollständig sein können.

**Default umgestellt:** `[DLSSG] EarlyEnable = false`. Das ist die Reihenfolge des
Referenzlaufs — Optionen erst, wenn die Swapchain steht und echte Größen bekannt sind.

---

## Addendum 16: Nicht der Aufruf fehlte, sondern der Zeitpunkt

Lauf vom 2026-08-09, 10:18–10:20, mit `EarlyEnable = false`.

**Auch der Early-Enable war es nicht.** Kein `slDLSSGSetOptions` vor der Erstellung — und
weiterhin `Created swap-chain … buffers 2 (requested 3)`, kein `interpolation state
changed`, `FRAMES PRESENTED` 1. Damit ist die Hypothese aus Addendum 15 widerlegt; der
Default bleibt trotzdem `false`, weil der Referenzlauf belegt, dass der frühe Aufruf
jedenfalls nicht nötig ist.

**Was der Lauf stattdessen zeigt, ist ein Zeitpunkt.** Die Reihenfolge auf unserer Seite:

```
+4922 ms  CreateSwapChain: the game asked for BufferCount 3   <- die Command-Queue des
                                                                 Spiels ist das Argument,
                                                                 existiert also bereits
+6750 ms  slSetD3DDevice returned 0 (eOk) - handed over HERE, from swapchain creation
+6797 ms  linkSwapchainToCmdQueue] Created swap-chain … buffers 2
```

Im Referenzlauf bekommt Streamline das Device bei dessen **Erzeugung**, rund 230 ms vor der
Swapchain — und damit bevor das Spiel seine Command-Queues anlegt.

`sl.dlss_g` installiert einen `slHookCreateCommandQueue`-Hook. Kennt Streamline das Device
nicht, wenn die Queue entsteht, feuert dieser Hook nie und DLSS-G hat keine Present-Queue,
an die es sich hängen könnte. Genau dazu passt das beobachtete Verhalten: Streamline legt
den kompletten Arbeitssatz an (dieselben fünf Blöcke wie die Referenz) und gibt ihn
unmittelbar wieder frei.

Die Übergabe aus der Swapchain-Erstellung (Addendum 12) war also richtig, aber
prinzipbedingt zu spät: an dieser Stelle ist die Queue schon da.

**Korrektur.** `D3D12GetInterface` wird jetzt mit umgeleitet. Fragt das Spiel darüber eine
`ID3D12DeviceFactory` an, wird deren vtable geklont und `CreateDevice` (Index 9, aus
`d3d12.h` abgelesen, nicht geraten) abgefangen. Das Device geht in dem Moment an
`slSetD3DDevice`, in dem es entsteht — vor jeder Command-Queue. Die Übergabe aus der
Swapchain bleibt als Auffangnetz bestehen; wer zuerst kommt, gewinnt.

---

## Addendum 17: Der Weg zur Device-Factory führt über ID3D12SDKConfiguration1

Lauf vom 2026-08-09, 10:51. Die Umleitung von `D3D12GetInterface` steht jetzt korrekt
(`REDIRECT GetProcAddress(d3d12.dll, D3D12GetInterface): original … -> replacement …`,
danach `forwarding to the REAL d3d12.dll!D3D12GetInterface`), unser Hook läuft — aber die
`ID3D12DeviceFactory`-Zeile bleibt aus. Das Spiel fragt `D3D12GetInterface` also **nicht**
nach der Device-Factory.

Zwei eigene Fehler auf dem Weg dahin, beide behoben und beide lehrreich:

1. Der Fall stand im DXGI-Zweig von `RedirectionFor`, das Spiel fragt aber `d3d12.dll`
   (`KindD3D12`) — er konnte nie greifen. `GetProcAddress` lieferte weiter die echte
   Adresse.
2. Die Zieladresse wurde über `ResolveWrapperTarget` aufgelöst. Das fragt zuerst den
   Interposer und ruft `DisableRedirect`, wenn der Export fehlt — `sl.interposer.dll`
   exportiert `D3D12GetInterface` nicht. Der erste Aufruf hätte die gesamte Umleitung für
   die Sitzung abgeschaltet.

**Der tatsächliche Weg** ist eine Ebene höher: das Spiel holt sich über `D3D12GetInterface`
die `ID3D12SDKConfiguration` und erzeugt die Device-Factory daraus, per
`ID3D12SDKConfiguration1::CreateDeviceFactory` (vtable-Index 4; `SetSDKVersion` stammt aus
der Basisschnittstelle). Genau das wird jetzt geklont und abgefangen; die
zurückgegebene Factory wird ihrerseits gewickelt und `CreateDevice` (Index 9) abgefangen.

`ID3D12SDKConfiguration` ohne die `1` hat kein `CreateDeviceFactory` — deshalb entscheidet
ein `QueryInterface`, ob Index 4 überhaupt existiert, statt blind hinter das Ende der
vtable zu schreiben.

Außerdem loggt der Hook ab jetzt **jede** CLSID/IID, die durch `D3D12GetInterface` geht,
einmal je Wert. Zweimal auf die falsche Schnittstelle zu tippen hat je einen Lauf gekostet;
die Zeile beantwortet das künftig ohne Rateschritt.

**Nebenbefund vom Nutzer:** Das Spiel läuft mit dem Mod flüssiger als ohne, obwohl keine
Frame Generation aktiv ist. Das ist erklärbar und kein Zufall — `slReflexSetOptions`
(`eLowLatency`) plus `slReflexSleep` laufen pro Frame, und Streamlines Proxy-Swapchain
setzt laut Log `SetMaximumFrameLatency changed from 0 to 1`. Beides verkürzt die
Frame-Queue. Reflex ist damit ein eigenständiger Gewinn dieses Ports, unabhängig davon, ob
DLSS-G je anläuft.

---

## Addendum 18: Die beiden IIDs sind DRED — die Agility-Hypothese ist widerlegt

Lauf vom 2026-08-09, 11:03. Der Hook auf `D3D12GetInterface` läuft und protokolliert jetzt
jede angefragte Schnittstelle. Es sind genau zwei, und beide sind aus `d3d12.h`
identifizierbar:

```
{82BC481C-6B9B-4030-AEDB-7EE3D1DF1E63}  = ID3D12DeviceRemovedExtendedDataSettings
{DBD5AE51-3317-4F0A-ADF9-1D7CEDCAAE0B}  = ID3D12DeviceRemovedExtendedDataSettings1
```

Das ist DRED, reine Absturz-Diagnostik. `D3D12GetInterface` hat mit der Device-Erzeugung
in diesem Build **nichts** zu tun. Die Annahme aus Addendum 16, das Spiel gehe über
`ID3D12DeviceFactory`, ist damit widerlegt — und die daraus abgeleitete
`ID3D12SDKConfiguration1`-Kette aus Addendum 17 läuft ins Leere. Beide Hooks bleiben
bestehen (sie kosten nichts und würden einen Build, der diesen Weg nimmt, sofort greifen),
aber sie sind hier ohne Wirkung.

**Das eigentliche Rätsel ist damit schärfer, nicht kleiner:** Das Spiel löst aus `d3d12.dll`
ausschließlich `D3D12GetInterface` und `D3D12SerializeVersionedRootSignature` auf — per
Name, kein einziger Ordinal-Aufruf im ganzen Log. **Keine dieser Funktionen erzeugt ein
Device.** Wo dieser Build sein `ID3D12Device` herbekommt, ist von außen derzeit nicht
feststellbar. Fest steht nur: es existiert, wir bekommen es über die Command-Queue der
Swapchain, und `slSetD3DDevice` akzeptiert es mit `eOk`.

**Was als Nächstes versucht wird**, und was schon zweimal vorgeschlagen, aber nie
ausgeführt wurde: `ForceBackBufferCount = 6`. Der einzige messbare Unterschied zum
Referenzlauf ist `buffers 2` gegen `buffers 6`; unsere Korrektur hebt bisher nur auf 3 an,
also auf den Wert, den das Spiel ohnehin anfordert — sie war in jedem bisherigen Lauf ein
No-Op. Streamline meldet „(requested 3)"; wenn das die Anforderung der Anwendung ist, sieht
es mit dieser Einstellung 6, und das ist exakt die Zahl, mit der die Referenz arbeitet.

---

## Addendum 19: ForceBackBufferCount = 6 lässt das Spiel abstürzen — und widerlegt den Hebel

Lauf vom 2026-08-09, mit `ForceBackBufferCount = 6`. Das Spiel stürzte ab:

```
Unhandled Exception: EXCEPTION_ACCESS_VIOLATION reading address 0x000000000067006e
```

**Die Ursache ist die Einstellung selbst.** Das Log belegt die Wirkung:
`CreateSwapChain: BufferCount 3 -> 6`, danach meldet die Swapchain sechs Puffer. Dieser
Wert ist für die Anwendung sichtbar: `GetCurrentBackBufferIndex` liefert damit 0..5,
während das Spiel seine Per-Frame-Ressourcen für drei Puffer angelegt hat. Es indiziert
über das Ende hinaus. Die Absturzadresse `0x67006e` ist als UTF-16 gelesen `"ng"` — also
Textdaten, die als Zeiger interpretiert wurden. Ein Out-of-Bounds im Klartext.

Zurückgesetzt auf 3. Die INI trägt jetzt eine ausdrückliche Warnung; die Einstellung darf
nie über das hinausgehen, was das Spiel selbst anfordert.

**Der Fehlversuch beantwortet dafür die Frage, für die er gedacht war.** Streamlines Zeile
lautete in diesem Lauf:

```
Created swap-chain … - buffers 2 (requested 6)
```

Also weiterhin **2**, obwohl 6 angefordert wurden. Damit steht zweierlei fest:

1. „requested" ist tatsächlich der Wert der Anwendung, nicht ein interner Wunsch von SL.
2. Die Zahl der nativen Puffer ist **kein Hebel, den die Anwendung bedienen kann.**
   Streamline legt hier zwei an, unabhängig vom Descriptor.

Der Unterschied zum Referenzlauf (sechs) entsteht damit nicht aus der Beschreibung, die man
Streamline übergibt, sondern aus Streamlines eigenem Zustand zum Zeitpunkt der Erstellung —
und der ist von außen nicht setzbar.

---

## Addendum 20: Der Mechanismus, vollständig — Disassembly von sl.dlss_g.dll, zwei funktionierende Referenzen, Log-Diff

Stand 2026-08-09, Sitzung ohne Spielstart. Vier unabhängige Quellen, parallel ausgewertet:
(a) statische Analyse der `sl.dlss_g.dll` 2.12.0 aus unserem eigenen Payload, (b) der
OptiScaler-Quelltext (FGOutput=DLSSGWithNvngx, der Referenzlauf), (c) die Binärverteilung
des NativeDLSSG-Nexus-Mods (funktioniert auf dem **Steam**-Build desselben Spiels),
(d) der Zeilen-Diff `OptiScaler.log` (Referenz, 09:37) gegen unser Diag-Log. Der
Referenzlog ist als `docs/logs/OptiScaler-reference-2026-08-09-0937.log.gz` archiviert —
er lag nur im Spielordner und wäre beim nächsten OptiScaler-Einsatz überschrieben worden.

### 20.1 Die Puffer-Frage ist gelöst — und sie war nie das Gate

`linkSwapchainToCmdQueue` berechnet die native Puffer-Anzahl als

```
buffers = min(maxNumFramesToGenerate + 1, 6)
```

(slHookCreateSwapChain, RVA 0x53180–0x531eb; die Formel gilt identisch für alle drei
Create-Pfade). `maxNumFramesToGenerate` (ctx+0x45e4) wird im Konstruktor auf 5 gesetzt und
**ausschließlich** in `slOnPluginStartup` verändert: liefert die NGX-Capability-Abfrage
`DLSSG.MultiFrameCountMax` einen Wert > 0, wird `min(wert, 5)` geschrieben → Referenz
5+1 → **6**. Schlägt sie fehl (Status 0xBADxxxxx oder Wert <= 0), wird hart **1**
geschrieben → **2** Puffer, mit der Warnzeile `NGX parameter indicating multi-frame
support not found or invalid`. Der Descriptor des Spiels geht nur als Fallback ein, wenn
die Rechnung 0 ergäbe — deshalb war `requested 6` wirkungslos (Addendum 19).

**Und: die Puffer-Anzahl ist keine Freigabebedingung.** ctx+0x4158 wird im gesamten Modul
an genau drei Stellen gelesen: als BufferCount der beiden Descriptoren, als Schleifengrenze
in `cloneFakeBuffers`, als Zählerargument in `setupSwapChain`. Kein Vergleich gegen eine
Mindestanzahl, keine Verzweigung „wenn zu wenig Puffer, keine Generierung". **Die
Arbeitshypothese „2 statt 6 Puffer verhindert die Generierung" ist damit widerlegt.**
`buffers 2` bleibt als *Diagnosemarker* nützlich (er zeigt die fehlgeschlagene
Capability-Abfrage an), ist aber kein Ziel.

### 20.2 Warum unsere Capability-Abfrage fehlschlägt: der OTA-2.11-Mischbetrieb

Wir lassen die Header-Default-Flags `eAllowOTA | eLoadDownloadedPlugins` stehen. Folge,
im Log nachweisbar über die Quellzeilennummern zweier verschiedener Builds: SL findet unter
`C:\ProgramData\NVIDIA\NGX\models\*_0\versions\133888\` fünf OTA-Plugins **2.11.0** und
lädt sie ZUERST. `getNGXFeatureRequirements` und die Registrierung der DLSS-G-Pflicht-Tags
liefen bei uns ausschließlich im 2.11-`sl.common` (commonEntry.cpp:931/:1258); die
lokalen 2.12-Plugins ersetzen die OTA-Versionen danach, **wiederholen diese Abfragen aber
nie** (commonEntry.cpp:999/:1356 fehlen bei uns komplett). Ergebnis:
`Multi-frame not supported, max generated frames 1 (… NGX feature supports 1)` — bei
identischem Snippet (`nvngx_dlssg.dll 310.7.0`), identischem Treiber (610.74), identischer
GPU. Die Referenz löscht beide Flags (`eLoadDownloadedPlugins flag not passed to
preferences, OTA'd plugins will not be loaded!`) und bekommt
`Multi-frame supported, max generated frames 5 (… NGX feature supports 5)` → 6 Puffer.
Nebenbefund: `sl.dlss` blieb bei uns als einziges Plugin dauerhaft auf 2.11.0 — wir laden
`kFeatureDLSS`, obwohl der Upscaler des Spiels über sein eigenes NGX läuft; keine Referenz
lädt es.

### 20.3 Das eigentliche Gate: `shouldInterpolate` — und seine vier stillen Abbruchgründe

Die Zeile, die uns fehlt (`DLSS-G interpolation state changed from disabled to enabled`,
dlfgPresent.cpp:1030) feuert genau dann, wenn das Bool-Ergebnis von `shouldInterpolate`
(RVA 0x4a1a0, dlfgPresent.cpp:2198) gegenüber dem Vorframe wechselt. Ein vollständiger
Scan dieser Funktion zeigt: **kein** Zugriff auf die Puffer-Anzahl, **kein** Waitable
Object, **keine** Reflex-/PCL-Marker-Prüfung. Stattdessen, in Reihenfolge:

1. `mode == eOff` → false, **ohne Log**.
2. `mode == eDynamic` nur mit Systemunterstützung; `mode >= 4` → invalid.
3. `mode == eAuto` → FPS-Heuristik.
4. `numFramesToGenerate == 0` → false, **ohne Log**.
5. HDR-Formatprüfung (nur in einer Konfiguration; verlangt R10G10B10A2 — haben wir).
6. Ein 100.0-Countdown (ctx+0x4490), der in einem Setup-/Reset-Pfad neu geladen wird und
   bis zum Ablauf false liefert.
7. **Vordergrund-Test**: über `sl.param.common.keyboardAPI` (implementiert in sl.common:
   `GetForegroundWindow` → Prozess-Id-Vergleich, inkl. Elternprozess). Spiel nicht im
   Vordergrund → false, **ohne Log**, für die gesamte Dauer.

**Der entscheidende Befund zu Punkt 1:** `presentCommon` legt die Options-Struktur lokal
an, **null-initialisiert sie** (RVA 0x45ff5–0x46034; Mode-Feld = 0 = eOff) und füllt sie
über einen **frame-genauen Lookup** aus dem Container ctx+0x4338. Der Rückgabewert des
Lookups wird nicht geprüft: ein Miss heißt eOff für diesen Present. Dazu passt der
Modul-String `Repeated slDLSSGSetOptions() call for the frame %lld` — die Optionen werden
**pro Frame** abgelegt. Wir senden sie **nur bei Änderung**, also genau einmal; jede
weitere Present-Iteration läuft in die genullte Struktur und `shouldInterpolate` liefert
still false. **Beide funktionierenden Referenzen senden `slDLSSGSetOptions` in jedem
Frame** (OptiScaler: DLSSG_Dx12.cpp:355–366 in `Dispatch()`; NativeDLSSG: Aufrufstellen
RVA 0x7b46/0x7e3f). Das erklärt das komplette Symptombild inklusive der fehlenden
Fehlerbits, denn:

**DLSSGStatus == 0 beweist nichts.** Es existiert kein „interpoliert nicht"-Bit (nur die
fünf Fail-Bits), und `updateStatus` springt bis Frame 100 sofort ans Ende — in den ersten
100 Frames ist der Status *immer* 0. `estimatedVRAMUsageInBytes == 0` ist ebenfalls kein
Signal: die Schätzung läuft über einen NGX-Callback und wird bei fehlender Unterstützung
ausdrücklich genullt.

### 20.4 Present-Marker: von beiden Referenzen gesendet, vom Guide verlangt, von uns weggelassen

Der offizielle Programming Guide verlangt die Reflex-Integration und speziell
`ePresentStart`/`ePresentEnd` „to provide correct frame indices matching those in common
constants". `sl.dlss_g` referenziert `sl.param.latency.markerPresentFrame` — den vom
PCL-Plugin aus den Present-Markern gepflegten Frame-Index. OptiScaler sendet (wenn das
Spiel keine eigenen Marker liefert, unser Fall) genau `ePresentStart` **vor** und
`ePresentEnd` **nach** dem echten Present, gefolgt von `slReflexSleep` — alles mit
demselben expliziten Frame-Index (FG_Hooks.cpp:1169–1265). Der NativeDLSSG-Mod sendet die
volle Kette 0..5 und legt die Simulation-Marker dabei einfach an den Beginn des
Render-Abschnitts — ein Präzedenzfall dafür, dass „unehrliche" Simulation-Marker in der
Praxis funktionieren. Unsere bisherige Begründung („wir hooken Present nicht; SLs Proxy
tut das") war seit Addendum 7 überholt: wir sitzen längst auf dem Present der
Proxy-Swapchain.

### 20.5 Weitere Korrekturen und Ausschlüsse aus dem Log-Diff

- **„Alloziert und sofort wieder frei" ist NORMAL.** Auch der Referenzlauf zeigt nach dem
  ersten `cloneFakeBuffers` flushAll → `vram free` → `Destroyed …fake-swapchain-buffer` →
  zweites `cloneFakeBuffers`. Das Muster aus Addendum 13/15 war nie ein Fehlersignal.
- **vsync ist identisch:** beide Erstellungszeilen enden auf `- vsync 0`.
- **Das Waitable-Flag ist kein Diskriminator:** `createSwapChain` odert 0x40 bedingungslos
  in beide Descriptoren; 0x842 vs 0x802 ist Folge, nicht Ursache.
- **Die Device-Timing-Sorge aus Addendum 16 ist widerlegt:** der NativeDLSSG-Mod übergibt
  das Device ebenfalls erst bei der Swapchain-Erstellung (aus der Queue, wie wir) und
  generiert. OptiScaler übergibt es früher, aber notwendig ist das nicht.
- **Host SDK version:** Referenz meldet 2.11.1 (OptiScaler ist gegen 2.11.1-Header
  gebaut), wir 2.12.0. Nicht als Ursache belegt; nur als Restunterschied notiert.
- **Offene Frage 4 (vtable-Klon):** SL identifiziert seine Proxys über QueryInterface mit
  der privaten IID {ADEC44E2-61F0-45C3-AD9F-1B37379284FF}, nicht über vtable-Vergleiche.
  OptiScaler benutzt trotzdem Detours auf die Funktionskörper statt vtable-Austausch;
  Restrisiko notiert (SL-interne Aufrufe über den Original-vtable-Zeiger sehen unsere
  Detours nicht), aber kein Beleg für einen Schaden.
- Referenz-Ankersequenz für einen erfolgreichen Anlauf (Checkliste für künftige Logs):
  `allocateNGXResourceCallback` (126 NGX-Ressourcen) → `ngx.cpp:470 ModelVersion parameter
  indicates FG v2 or later (0x200)` → `dlfgPresent.cpp:2092 Engaging WAR4639162` →
  62 ms später `interpolation state changed`. Im Referenzlauf passiert das alles erst
  ~23 s NACH der Swapchain, beim ersten `slDLSSGSetOptions`.

### 20.6 Umgesetzt (Build vom 2026-08-09 12:06, deployt)

Alle Änderungen einzeln schaltbar, Defaults = Referenzverhalten:

| Schalter | Default | Wirkung |
|---|---|---|
| `OptionsEveryFrame` | true | `slDLSSGSetOptions` pro submittetem Frame (nach akzeptiertem eOn); Wiederholungen still, gezählt als `options` in der [BoR][NGX]-Zeile |
| `PresentMarkers` | true | `ePresentStart` vor, `ePresentEnd` + `slReflexSleep` nach dem Original-Present, mit dem Token des Frames |
| `RequestVramEstimate` | false | kein `eRequestVRAMEstimate`-Flag mehr (keine Referenz setzt eines) |
| `SlNoOta` | true | `eAllowOTA \| eLoadDownloadedPlugins` aus den slInit-Flags |
| `SlManualHookingFlag` | true | `eUseManualHooking` in den slInit-Flags (beide Referenzen) |
| `SlLoadDlssFeature` | false | `kFeatureDLSS` nicht mehr in featuresToLoad |

Dazu ohne Schalter: `slReflexSetOptions(eOff)` einmal direkt nach `slSetD3DDevice`
(OptiScaler-Muster; eLowLatency folgt wie bisher mit dem ersten Frame).

### 20.7 Der nächste Lauf — welche Zeile welche Frage beantwortet

Testbedingung wie immer: DLSS im Menü wählen, Spielfenster im **Vordergrund** lassen
(20.3 Punkt 7!), mindestens ~60 s nach der DLSS-Auswahl weiterspielen.

1. `eLoadDownloadedPlugins flag not passed …` statt `Searching for OTA'd plugins` →
   SlNoOta greift. Danach muss `getNGXFeatureRequirements` von commonEntry.cpp:**999**
   kommen (2.12), nicht :931 (2.11).
2. `Multi-frame supported, max generated frames N` vs. die Warnzeile → beantwortet, ob
   die Capability jetzt durchgeht; direkt daran hängt `buffers 6` vs `2`. **Beides ist
   für die Generierung unkritisch** (20.1) — reiner Zustandsindikator.
3. **Die Antwort schlechthin:** `dlfgPresent.cpp:1030 … interpolation state changed from
   disabled to enabled` plus `FRAMES PRESENTED` ≥ 2 pro Sample. Erscheint sie nicht,
   obwohl `options` in der [BoR][NGX]-Zeile mit `tagged` mitläuft, sind die stillen
   Killer 2–4 aus 20.3 dran (Countdown, Fokus) — dann zuerst prüfen, ob `cloneFakeBuffers`
   periodisch wiederkehrt (Reset-Schleife → Countdown-Dauerfeuer).
4. `Repeated slDLSSGSetOptions() call for the frame` → wir senden doppelt pro Frame
   (dann die OptionsEveryFrame-Implementierung prüfen).
5. Falls es generiert, aber ruckelt: Simulation-Marker (0/1) am Render-Beginn nachrüsten —
   NativeDLSSG-Präzedenzfall, bewusst noch NICHT eingebaut (eine Variable weniger).

---

## Addendum 21: ES GENERIERT — der erste erfolgreiche Lauf, zwei Korrekturen und ein offener Pacer

Lauf vom 2026-08-09, 12:20–12:23, mit dem Addendum-20-Build. Log archiviert als
`docs/logs/first-generation-run-2026-08-09-1220.diag.log.gz`.

**DLSS Frame Generation läuft zum ersten Mal in diesem Port:**

```
+21,0 s  dlfgPresent.cpp:1030[presentCommon] DLSS-G interpolation state changed
         from disabled to enabled (mode=sl::DLSSGMode::eOn, numFramesToGenerate=1)
+21,0 s  swapChainData.cpp:471[throttleFlipQueue] SetMaximumFrameLatency changed from 1 to 2
```

`numFramesActuallyPresented` steht ab da konstant auf **2** (ein echter + ein generierter
Frame pro Present — so liest sich der Zähler im 2x-Modus wirklich, nicht als
Intervallsumme), das FPS-Overlay zeigt ~das Doppelte der real gerenderten Rate, Latenz
laut Nutzer 20–25 ms mit FG gegen 9–12 ms ohne — der normale FG-Aufpreis. Der Overlay-
Toggle funktioniert in beide Richtungen: bei +62,6 s kam sauber
`interpolation state changed from enabled to disabled`, `SetMaximumFrameLatency 2 -> 1`,
Zähler zurück auf 1. Keine einzige `Repeated slDLSSGSetOptions()`-Warnung — das
Optionen-pro-Frame-Muster ist korrekt implementiert.

**Womit es generiert, ist genauso aufschlussreich:** `SlNoOta` hat gegriffen (kein
`Searching for OTA'd plugins`, `getNGXFeatureRequirements` kommt von commonEntry.cpp:999,
also vom 2.12-Build) — und trotzdem meldet NGX weiter `Multi-frame not supported … NGX
feature supports 1`, die native Kette hat weiter **2 Puffer**. Damit ist zweierlei belegt:

1. Die Kausalkette aus Addendum 20.2 („OTA-2.11-sl.common ist schuld an supports 1") ist
   **widerlegt** — die Antwort bleibt auch mit reinem 2.12-Stack „1". Der Unterschied zur
   Referenz (supports 5) liegt woanders, vermutlich in der NGX-Identität (applicationId
   0x0F71CA1E vs. unsere projectId/eUnreal-Identität). Für den Port ist das egal, siehe 2.
2. **FG generiert mit `buffers 2`** — der endgültige, im Betrieb bestätigte Beweis für
   Addendum 20.1: die native Puffer-Anzahl war nie das Gate. Die 2-vs-6-Spur, die die
   halbe Untersuchung geleitet hat, war durchgehend ein reines Symptom.

Was den Unterschied tatsächlich gemacht hat (die Addendum-20-Änderungen liefen als Paket;
die Einzelattribution stünde noch aus, ist aber müßig): `OptionsEveryFrame` und/oder
`PresentMarkers` — exakt die beiden Kandidaten aus der Disassembly.

### 21.1 Korrektur: der FG-VERDICT bewertete den Erfolg als Fehlschlag

Die Verdict-Zeile meldete „NOT generating", während nachweislich generiert wurde, aus zwei
falschen Annahmen: sie verlangte `estimatedVRAMUsageInBytes > 0` (das Feld bleibt ohne
`eRequestVRAMEstimate` per Design 0, das Flag ist seit Addendum 20 aus) und sie erwartete
einen „dreistelligen" Präsentationszähler (im 2x-Modus ist 2 der Erfolgswert). Beides
korrigiert: `presentedPeak >= 2` ist jetzt das Kriterium, VRAM nur noch informativ.

### 21.2 Korrektur: Reflex hing am FG-Schalter

Nutzerbeobachtung nach dem FG-Off-Toggle: Latenz gut, aber gefühlt „Reflex aus". Stimmt —
`ReflexBeginFrame`/`ReflexEndFrame` und der Present-Marker-Stash waren auf
`frameGenerationRequested` gegatet. Solange FG nie generierte, fiel das nicht auf (Enable
stand immer auf true); mit funktionierendem Toggle nahm „FG aus" plötzlich
`slReflexSleep` und alle PCL-Marker mit. **Entkoppelt:** Reflex/PCL läuft jetzt immer,
wenn `EnableReflex = true` und der NGX-Pfad Frames liefert — unabhängig vom FG-Zustand.
Das stellt auch den Zustand wieder her, aus dem die alten „mit Mod flüssiger als
ohne"-Messungen stammten (70–85 fps): die hatten Enable=true ohne Generierung, also
Reflex aktiv.

### 21.3 Offen: ein Pacer bei ~46 fps nach dem ersten FG-Engagement

Die auffälligste Beobachtung des Laufs: Die **real gerenderte** Rate (unser eigener
Zähler im NGX-Detour, von SL unabhängig) lief nach dem FG-Start bei 67–83 fps, fiel im
Fenster +36–46 s (Overlay offen, Spiel per FreezeOnF12 eingefroren) und steht danach
**brettflach bei 46,1 ± 0,3 fps** — mit FG an (präsentiert ~92) UND nach dem
FG-Off-Toggle (präsentiert = gerendert = 46). Frame-zu-Frame-Abstände 14–30 ms, über
Minuten ohne Drift: das ist ein Pacer, keine GPU-Last. Verdächtige, in dieser Reihenfolge:

1. **Reflex ohne Sleep:** ab dem FG-Off-Toggle stand der Treiber weiter auf eLowLatency,
   aber unsere `slReflexSleep`-Aufrufe stoppten (das Gating aus 21.2). Ein Low-Latency-
   Modus, dessen Sleep nie gerufen wird, kann treiberseitig genau so ein Pacing
   hinterlassen. Durch die Entkopplung in 21.2 ab dem nächsten Build behoben — **erst
   neu messen, dann weiterspekulieren.**
2. **Flip Metering:** `setFlipConfig`-Aktivität auch nach dem FG-Off (`FC feedback: 1`
   bei +84 s, `Achieved 'good' FC feedback state` bei +155 s). dlfg konfiguriert das
   Treiber-Flip-Pacing und gibt es beim Deaktivieren möglicherweise nicht vollständig
   frei — dazu passt die Guide-Aussage, Swapchains sollten beim FG-Umschalten neu erzeugt
   werden.
3. Das Plateau begann im Overlay-Fenster — ein Nebeneffekt des F12-Freezes
   (Slomo-Layer) ist nicht ausgeschlossen.

Messplan (je ein Start): (a) neuer Build, FG an, Toggle aus → bleibt die Rate frei, war
es das Sleep-Gating (Verdächtiger 1, erledigt). (b) Falls weiter 46: kompletter Lauf ohne
FG (`Enable = false` von Anfang an, nie einschalten) → frei = Verdächtiger 2 (dlfg-
Zustand nach erstem Engagement), auch 46 = Verdächtiger liegt vor dem FG-Start.

### 21.4 Latenz-Einordnung (keine Baustelle)

9–12 ms ohne FG → 20–25 ms mit FG ist der erwartete Preis der Interpolation: DLSS-G hält
den echten Frame zurück, bis der generierte dazwischengeschoben ist (~ein Frametime-Aufschlag
plus Pacing). Reflex holt davon bereits das Meiste zurück; weniger geht mit 2x-FG nicht.

## Addendum 22: Warum FG nicht skaliert — Pipeline-Modell, Kandidaten-Rangliste, [FG-time]-Instrumentierung (2026-08-10)

Ausgangsfrage (docs/fg-performance-investigation-prompt.md): Mit FG werden ~80–118 fps
presented bei GPU 75–85 % und CPU-Gesamt ~30 % — nichts ist gesättigt, trotzdem skaliert
es nicht. Die Base-Rate fällt mit FG um 25–40 %. Dieses Addendum ist die statische
Analyse (fünf parallele Quell-/Log-/Referenz-Reviews, kreuzverifiziert); die Feldmessung
dazu beschreibt `docs/fg-measurement-playbook.md`.

### 22.1 Das Pipeline-Modell: ein Thread trägt alles, und der Present blockiert ihn

Drei log-belegte Tatsachen ergeben zusammen das Modell:

1. **Alles läuft auf EINEM Thread.** EvaluateFeature (Upscale), unsere SL-Submission,
   `slDLSSGSetOptions`, der State-Poll UND sl.dlss_g's `presentCommon` melden dieselbe
   Thread-Id (Erfolgslauf: 45076; aktueller Feldlauf: 32896 — `dlfgPresent.cpp:800`
   und unsere Query-Zeile). Es gibt keinen Overlap zwischen „Frame produzieren" und
   „Frame präsentieren".
2. **Unser Present-Hook sitzt auf der SL-Proxy-Swapchain** (gfxinit.cpp: Upgrade first,
   hook second). Der „Original-Present", den der Detour forwarded (swapchain.cpp:306),
   IST sl.dlss_g: Composition des generierten Frames, beide echten Presents und das
   Flip-Metering-Pacing laufen **synchron innerhalb dieses Aufrufs**.
3. **`eBlockPresentingClientQueue` ist alternativlos.** sl_dlss_g.h:57–64: die
   präsentierende Client-Queue wird blockiert, bis die DLSSG-Workload fertig ist;
   `eBlockNoClientQueues` ist Vulkan-only und fällt auf D3D12 zurück. OptiScaler fährt
   denselben Modus.

Base-Rate = 1 / (CPU-Frame-Produktion + Present-Block). Wächst der Present-Block, fällt
die Base-Rate, ohne dass GPU oder CPU gesättigt erscheinen — exakt die Feldsignatur.
Die Arithmetik der Feldwerte zeigt außerdem: presented = exakt 2 × rendered
(118 = 2×59; 124 = 2×62). **FG lässt keine Frames aus** — stille
shouldInterpolate-Aussetzer (20.3) sind als Ursache des stationären Verlusts widerlegt;
der komplette Verlust sitzt in der Base-Rate.

### 22.2 Der härteste neue Befund: 2 statt 6 interne FG-Puffer (NGX-Identität)

Log-Diff Erfolgslauf vs. OptiScaler-Referenz (beide Snippet 310.7.0, dieselbe 4070 Ti,
dieselbe Spielanforderung BufferCount 3 / Flags 0x802):

| | wir | OptiScaler-Referenz |
|---|---|---|
| `slOnPluginStartup` | „Multi-frame **not** supported, max generated frames **1** (SL Plugin supports 5, NGX feature supports **1**)" | „Multi-frame supported, max generated frames **5** (… NGX feature supports **5**)" |
| `linkSwapchainToCmdQueue` | „buffers **2** (requested 3)" | „buffers **6** (requested 3)" |
| `cloneFakeBuffers` | bufferCount=**2** | bufferCount=**6** |
| Dynamic MFG | not supported | supported |
| NGX-App-Id | 86AA7B4 | 2A2D8352 |

Die Puffer-Formel ist seit Addendum 20.1 disassembliert: `buffers =
min(maxNumFramesToGenerate + 1, 6)`, gespeist allein aus der NGX-Capability
`DLSSG.MultiFrameCountMax`. Unsere Identität (applicationId 0 + eUnreal + projectId,
streamline.cpp:705–708) bekommt vom Treiber 1; OptiScalers Streamline-Proxy meldet sich
mit `applicationId = 0x0F71CA1E` (OptiScaler/proxies/Streamline_Proxy.h:301) und bekommt 5.
Addendum 19/20 hat belegt, dass die Pufferzahl kein FUNKTIONS-Gate ist (FG generiert mit 2).
Für die PERFORMANCE ist sie aber genau der Vorlauf, den das Pacing hat: beide Läufe heben
bei FG-Ein `SetMaximumFrameLatency` auf 2 (`throttleFlipQueue`), und eine Latenzgrenze 2
gegen einen 2er-Ring heißt: der präsentierende (= alles tragende) Thread wartet im Present
auf freie Flip-Slots. Die Referenz puffert dasselbe Warten in einem 6er-Ring.
→ A/B-Schalter `[DLSSG] SlApplicationId` (Messplan M3). Erfolgskriterium ist eine einzige
Log-Zeile: kippt „buffers 2 (requested 3)" auf 6 und „NGX feature supports 1" auf 5?

### 22.3 Kandidaten-Rangliste (Beweisstand nach der statischen Runde)

1. **Present-Block durch synchrone FG-Arbeit + Pacing im Present-Call** (22.1) —
   strukturell sicher, Größe unbekannt. Quantifizierung: `[FG-time]` present-Bucket.
   Nicht abschaltbar; Milderung nur über 2./3./6.
2. **2er-Puffer-Ring wegen NGX-Identität** (22.2) — härtester behebbarer Kandidat.
   Test: M3 (`SlApplicationId = 0x0F71CA1E`), ggf. + M4 (`SlSetFeatureLoaded`).
3. **HUDLessColor-Zusatzpfad**: Wir taggen per Default HUDLess (NGX-Output, 5120×1440
   R16G16B16A16F) + zwei nullptr-Tags; die Referenz lief nachweislich mit GENAU ZWEI Tags
   (Depth, MVecs — OptiScalers FGHUDFix ist default false). Jede HUDLess-Rekomposition ist
   GPU-Arbeit im geblockten Fenster. Test: M2 (`TagHudLess = false`), M6 (`NullTags = false`).
4. **Reflex-Limiter/Sleep-Interaktion unter FG**: Der aktuelle Feldlauf (13:49) fuhr
   `ReflexFpsLimit = 115` + `ReflexBoost = true`. Vor FG-Start rendert er frei 129–142 fps
   (Limiter nachweislich nicht bindend: erlaubt wären 230 Presents/s), nach FG-Start rastet
   die Rate brettflach auf 61,7–62,2 fps mit Evaluate-Abständen in einem engen
   15,1–17,3-ms-Band ein — eine Pacer-Signatur, kein Last-Rauschen. Ob der Frame-Start-Sleep
   (bei Limit > 0 blockiert er wirklich, 78c441c) oder das Present-Pacing die 16 ms setzt,
   trennt `[FG-time]` (sleep- vs. present-Bucket). Tests: M0 (Limit 0, Boost aus) vs. M8.
5. **Eigenanteil des Mods** (~10 SL-Roundtrips pro Present inkl. `slDLSSGSetOptions` jede
   Frame): erwartet < 100 µs, war aber nie gemessen. `[FG-time]` submit/setopt/tags/const/
   token-Buckets beziffern ihn; darüber A/B M5 (`RenderSubmitMarkers = false`).
6. **Ressourcen-Lifecycle**: Wir taggen eValidUntilPresent + null-CmdList aus dem Present;
   OptiScaler taggt Depth/MVecs mit eOnlyValidNow + Spiel-CmdList aus dem Render-Pass
   (Streamline kopiert dann selbst). Folge-Experiment NUR falls 2.+3. nichts erklären —
   größerer Umbau, Overlap-Gewinn unklar, weil die Client-Queue ohnehin geblockt wird.
7. **Versteckter gesättigter Kern**: CPU-Gesamt 30 % kann einen 100-%-Kern verstecken.
   `[FG-time]` loggt pro Sekunde max-Kern-% und Present-Thread-Busy-% (Spin vs. Block).

**Widerlegt in dieser Runde** (nicht erneut verfolgen):
- SL-eVerbose-Logging als Dauerkosten: im Steady-State ist SL praktisch still
  (6 Zeilen in 70 s); es bleibt nur Hitch-Quelle bei Zeilen-Bündeln. (Schalter
  `SlLogLevel` existiert jetzt trotzdem für saubere A/Bs.)
- Stille FG-Aussetzer als Ursache des stationären Verlusts (presented = exakt 2×rendered).
- Flip-Metering-Renegotiation IM FG-Fenster: nicht belegbar; die einzige WARN
  („FC feedback: 1") lag 22 s NACH dem FG-Aus. Auf Ada läuft Metering über NvAPI
  SetFlipConfig V2, beide Läufe erreichen 'good'.
- `numFramesActuallyPresented` als Ratenmaß: sättigt bei 2 pro Sample. Sauberes Maß in
  derselben Zeile: der `inputsFence`-Wert tickt einmal pro FG-verarbeitetem Realframe.

### 22.4 Die [FG-time]-Instrumentierung

Pro Sekunde eine Zeile (Schalter `[DLSSG] PresentTimingLog`, Default true, Budget 900
Zeilen), unabhängig von FG-Zustand und SubmitFromPresent. Zerlegung jedes realen Presents
mit QPC (µs):

- `gap` — Detour-Eintritt minus Ende des Vorframes: Zeit, die das Spiel braucht, um den
  nächsten Frame zu produzieren (Simulation + Render + Upscale).
- `submit` — unsere komplette Vorarbeit (Token, Marker, Tags, Constants, Options, ggf.
  Frame-Start-Sleep) bis unmittelbar vor dem Forward.
- `present` — der Forward selbst = sl.dlss_g-Composition + Pacing + beide echten Presents
  (+ ReShade + DXGI darunter). **Der Verdachts-Bucket.**
- `post` — ePresentEnd + ggf. Post-Present-Sleep + ViewState::BeginFrame.
- Subserien: `sleep`, `setopt`, `tags`, `const`, `token` (einzeln getimte SL-Calls).
- Pro Fenster: Present-Thread-Busy-% (GetThreadTimes: hoch = Spin, niedrig = Block) und
  max-Kern-% über alle Kerne (NtQuerySystemInformation).

Lesarten: `present p95 >> submit p95` → der Verlust liegt in sl.dlss_g, nicht bei uns.
`sleep` im ms-Bereich → Limiter/Reflex-Pacing. `gap p95 ≈ Frametime` bei kleinem
`present` → das Spiel selbst liefert nicht schneller. Frametime der Base-Rate ≈
gap + submit + present + post (Konsistenzcheck; die Summe liegt ein paar µs unter der
echten Frametime, weil die gap-Uhr erst NACH der Aggregator-Arbeit — inkl. des
Sekunden-Flushs — startet, damit die Messung sich nicht selbst in die gap-Serie bucht).

### 22.5 Offene Enden aus der statischen Runde

- Der ~46-fps-Pacer (21.3) ist weiterhin nie nachgemessen; der aktuelle Feldlauf zeigt
  mit Limit 115 ein strukturell gleiches Plateau bei 62. M0 vs. M8 im Playbook deckt ihn ab.
- Warum dieselbe GPU derselben Snippet-Version je nach App-Id 1 vs. 5 meldet
  (Treiber-Profil? DRS?), bleibt offen — für uns zählt nur, ob der Schalter die
  Puffer-Zeile kippt.
- Ob sl.reflex unsere eRenderSubmit-Marker bei `useMarkersToOptimize = false` überhaupt
  auswertet, ist aus den Headern nicht belegbar (M5 misst es).
- NGX-Descriptor-Heap-Wraparound (3× im FG-Fenster, je ~10–18 s Abstand, in der Referenz
  nie) bleibt als Hitch-Verdächtiger notiert, erklärt aber keine Dauerrate.

## Addendum 23: Der Täter ist der Reflex-FPS-Limiter — [FG-time]-Befund aus dem ersten instrumentierten Feldlauf (2026-08-10, 15:36)

Eine einzige Session mit dem 44cd289-Build (INI-Start mit `ReflexFpsLimit = 0`,
Limiter/Boost/FG/Qualität live über das Overlay variiert) beantwortet die Kernfrage.
Log: Session 15:36, 901 [FG-time]-Zeilen.

### 23.1 Mit Limit 0 ist nichts kaputt: GPU-gebunden, FG skaliert

Performance-Mode, FG an, Limit 0: gap p50 ≈ 9–11 ms (Spiel produziert), present p50
≈ 0,1–2,8 ms (SL-Composition/Pacing), submit p95 ≈ 30–60 µs, GPU 90–98 %. 75–80 fps
ohne FG → 117 presented mit FG (+50 %); der Base-Rate-Preis (−25 %) ist echte
GPU-Composition-Arbeit, keine Serialisierung. **Kandidat 5 (Mod-Eigenanteil) ist damit
abgehakt**: tags ≈ 15 µs, const ≈ 3 µs, setopt ≈ 1 µs, token ≈ 1 µs pro Frame.
Der Post-Present-Sleep von 4–12 ms bei Limit 0 + eLowLatency(+Boost) ist Reflex'
Just-in-time-Pacing im GPU-Bound — gewollt, kostet keinen Durchsatz.

### 23.2 Mit JEDEM Limit > 0 blockiert der Frame-Start-Sleep 13–16,6 ms — egal welcher Cap

| Fenster | Cap (effektiv erlaubte Presents/s) | sleep p50 | gerendert |
|---|---|---|---|
| +195–208 s | 111 (222) | 11,3 → 15,2 ms (kriecht hoch) | 44–47 |
| +209–219 s | **240 (480!)** | 16,3–16,7 ms | 41–42 |
| +270–274 s | 240 (480) | 14,4 → 15,7 ms (kriecht) | 41–45 |

Der Treiber-Limiter paced unter FG auf ein ~15–16,6-ms-Band **unabhängig vom Cap-Wert**
(240er-Cap dürfte 480 Presents/s zulassen und paced trotzdem auf ~83). Das langsame
Hochkriechen über Sekunden sieht nach einem aufintegrierenden Regler aus. GPU fällt
dabei auf 70–85 %. **Damit ist das Ursprungssymptom der Untersuchung exakt reproduziert
und erklärt**: die Feldmessung „~80 presented, GPU 75–85 %" (und das 62-fps-Plateau des
13:49-Logs) liefen alle mit `ReflexFpsLimit = 115` aus der INI. Der 6476cfd-Fix
(Intervall ÷ Presents) war notwendig, reicht aber nicht: der Sleep selbst paced falsch.
Warum der Treiber so paced (2 dlfg-Presents pro Sleep? Marker-Geometrie?), ist offen —
für den Fix unerheblich. Die alte „mit Limit 0 gegengetestet"-Entwarnung war ein
Fehlschluss der Vor-Instrumentierungs-Ära.

Fix-Richtung (noch nicht gebaut): bei aktivem FG kein `frameLimitUs` an sl.reflex
geben, sondern selbst am Frame-Start pacen (Waitable Timer, Intervall ÷ (gen+1)) —
oder OptiScalers Weg (NvAPI `SetSleepMode.minimumIntervalUs` statt ReflexOptions,
Reflex_Hooks.cpp:683–701), der auf diesem Spiel nachweislich lief.

### 23.3 UltraPerformance: das Spiel ruft DLSS gar nicht mehr — FG hat nichts zu interpolieren

Nach `quality override set to UltraPerformance` (+318 s, +413 s, +489 s): **eval = 0**,
alle Presents marker-only (`[FG-hb] presents 93–106, with frame 0, marker-only 93–106`,
evaluate gap zählt 2000 → 4000 ms hoch), setopt/tags/const = 0. Es wird auch nie ein
DLSS-Feature für UP erzeugt (Erzeugungen #4–#10 nur für Performance/Quality/Balanced;
bei 33 % wäre es 1690×475). „FG bringt bei UP nichts" ist also präzise: **DLSS SR
selbst läuft im UP-Override nicht**, presented = rendered, FG säuft still ab (Status
bleibt 0x0 — konsistent mit dem No-Interpolating-Bit-Befund aus 20.3). Eigenes
Arbeitspaket für das Upscaler-Modul, kein FG-Problem.

### 23.4a Feldergebnisse M2/M3 (Läufe 16:08 und 16:12, beide Balanced, Limit 0, FG an)

**M3 / `SlApplicationId = 0x0F71CA1E`: WIDERLEGT.** Die Id kam nachweislich an —
Preferences-Log zeigt `applicationId = 259115550 (0x0F71CA1E)` ohne Engine-Identität,
und die NGX-Identität wechselte von `app 86AA7B4` auf `app 1144D1D` — der Treiber
antwortet trotzdem „Multi-frame not supported, max generated frames 1", Chain bleibt
bei `buffers 2 (requested 3)`. Die slInit-applicationId ist also NICHT der Schlüssel,
über den die Referenz ihre 5/6 bekam (deren NGX-Identität `2A2D8352` entsteht auch
nicht 1:1 aus ihrer slInit-Id `0x0F71CA1E`). Kandidat 2 ist über diesen Hebel
geschlossen; angesichts des gesunden GPU-Bound-Zustands bei Limit 0 nicht weiter
verfolgenswert. (Logs: docs/logs/M2.diag.log — Achtung, Dateiname vertauscht: „M2"
ist der SlApplicationId-Lauf, „M3" der TagHudLess-Lauf.)

**M2 / `TagHudLess = false`: Der HUDLess-Pfad kostet ~1,4–2,3 ms Present-Block pro
Frame, aber kaum Netto-FPS.** present-Bucket p50 fällt von 1,51–1,60 ms (HUDLess an,
16:08-Lauf) auf 0,09–0,10 ms (aus, 16:12-Lauf); die gerenderte Rate steigt nur von
~52,2 auf ~52–56 (präsentiert ~104 → ~104–111), weil im GPU-Bound der frei gewordene
Client-Slack vom Reflex-JIT-Sleep aufgefangen wird (post/sleep steigt 4,2–6,9 →
8,4–9,7 ms). Empfehlung: `TagHudLess = true` bleibt Default (HUD-Qualität bei der
Interpolation); der Schalter ist als dokumentierter Perf-Trade-off (~2–6 %) erledigt.

### 23.4b Validierungslauf des d7710ca-Builds (Session 17:44, Log archiviert)

**UltraPerformance-Fix BESTÄTIGT.** Beim Umschalten auf UP (+54,9 s) feuert der Clamp
(„UltraPerformance would drive 33% … clamped to 50"), unmittelbar danach entstehen
DLSS-Features #2/#3 mit `quality UltraPerformance` bei 2560×720 (50 %) — und im
UP-Fenster laufen **56–60 Evaluates/s** mit vollem Tag/Constants/Options-Fluss
(`[FG-time] n=60 eval=60`), wo der 15:36-Lauf `eval=0` und nur Marker-only zeigte.
DLSS SR und FG überleben UltraPerformance jetzt.

**Limiter-Pacer: deployt, sauber inaktiv bei Cap 0, Feld-Test mit gesetztem Cap steht
noch aus.** Die Session lief ohne FPS-Limit; `pace[0]` in jeder [FG-time]-Zeile und
keine ENGAGED-Zeile belegen, dass der Pacer ohne Cap nichts anfasst. Post-Present-Sleep
7,2–9,6 ms (Reflex-JIT mit Boost, GPU-bound), 51–58 gerendert — gesundes Limit-0-Bild
wie in 23.1. Der Beweis, dass ein gesetzter Cap jetzt gehalten wird (pace[N] statt
13–16-ms-sleep, presented ≈ Cap), braucht eine Session mit aktiviertem Limit.

Deploy-Prozess seit diesem Abend: keine Hardlinks mehr — die ASI wird als normale Kopie
direkt als `…\WinGDK\dxgi.dll` deployt (User-Entscheid nach mehreren
Misch-Zuständen der Hardlink-Ära; ein zeitgleich aufgetretener Flicker-Bug verschwand
mit dem Aufräumen, Confounder: dabei flogen auch ReShade+renodx raus und
`r.ParallelShadowsNonWholeScene=1` stand als Engine-Eingriff in der INI).

### 23.4 Neubewertung der Rangliste aus 22.3

1. ~~Kandidat 4 (Reflex-Limiter)~~ → **BESTÄTIGTE URSACHE** des Ursprungssymptoms.
2. Kandidat 1 (Present-Block) → quantifiziert: p50 0,1–2,8 ms unter Last — real, aber
   sekundär; erklärt einen Teil des −25-%-Base-Preises.
3. Kandidat 2 (2er-Ring / `SlApplicationId`, M3) → weiter offen, jetzt als Optimierung
   des Base-Preises statt als Mystery-Löser.
4. Kandidat 3 (HUDLess, M2) → weiter offen, gleiche Einordnung.
5. Kandidat 5 (Mod-Eigenanteil) → **abgehakt** (< 100 µs, siehe 23.1).
6. Kandidat 7 (versteckter Kern) → kein Befund; thread busy 91–97 % trat nur im
   UP-Fenster ohne DLSS auf (Renderthread nahe Sättigung bei 97 fps, plausibel).
