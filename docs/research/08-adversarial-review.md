# 08 — Adversarialer Review der DLSS-FG-Portabilitäts-Untersuchung

Reviewer: unabhängige Instanz (Fable 5), Auftrag: aktive Widerlegung, nicht Bestätigung.
Datum: 2026-08-11.

Geprüfte Dokumente:
- `docs/dlssfg-portability-research.md` (im Folgenden **RESEARCH**)
- `docs/dlssfg-architecture.md` (**ARCH**)
- `docs/dlssfg-integration-plan.md` (**PLAN**)
- Stichproben: `docs/research/01…07`, `src/` (u.a. `dlssg.cpp`, `streamline.cpp`, `diagnostics.cpp`),
  Prior-Art-Checkouts im Scratchpad (OptiScaler HEAD `a2b3418` 2026-08-10, sl-sdk, dlssg-to-fsr3),
  zwei gezielte Websuchen (OptiScaler-FG-Rewrite; NVIDIA Smooth Motion).

Vorbemerkung zur Fairness: Die Evidenzbasis (01–07) ist ungewöhnlich ehrlich — §9 des RESEARCH
listet Widersprüche explizit, Confidence-Tags existieren und sind meist korrekt. Die Findings
unten betreffen überwiegend die *Synthese- und Ableitungsschicht*: Wo ARCH und PLAN die Hedges
der Evidenz fallen lassen, wo Zahlen eine Präzision suggerieren, die sie nicht haben, und wo
ganze Risikoklassen (Recht, Erstanbieter-Konkurrenz, Dynamic Resolution) fehlen.

---

## Finding 1 — MAJOR — Die "~88 % game-agnostisch"-Zahl ist Zeilen-Zählerei und wird in ARCH zur "Messung" aufgewertet

**Dokument/Abschnitt:** RESEARCH Executive Summary + §1.3; ARCH §2 (Size expectation).

**Behauptung:** *"Roughly 88% of the FG-relevant code here is game-agnostic (CONFIRMED for the
code inventory, HIGH_CONFIDENCE for the bucket boundaries)"* (RESEARCH); *"core/ + taps/ +
discovery/ ~80–85 % — HIGH_CONFIDENCE (measured in this repo)"* (ARCH §2).

**Warum fragwürdig:**
1. **Der Nenner ist diagnostik-dominiert.** Report 01 §5 sagt selbst: *"a very large fraction of
   `dlssg.cpp` is diagnostics, verdict logic, log narration and A/B switches"*, und der eigentliche
   Mechanismus (`SubmitFromPresent` + `BuildConstants` + `ReadNgxRaw`) ist **< 400 Zeilen**.
   `dlssg.cpp` allein hat 5.169 Zeilen (nachgezählt). Wer einen Nenner aus ~14.700 Zeilen bildet,
   von denen Tausende Log-Narration sind (inkl. spielspezifisch gebrandeter `[BoR][NGX]`-Strings
   im "game-agnostischen" NVIDIA-Bucket), misst nicht Portabilität, sondern Geschwätzigkeit.
2. **Zeilenanteil ≠ Portierungsaufwand.** Die 3 % GAME_SPECIFIC (~450 Zeilen Kamera-Resolver in
   `diagnostics.cpp:2035–2285` + Patterns) sind exakt der Teil, der laut Report 01 die meisten
   Debugging-Sessions gekostet hat und pro Spiel/Patch neu anfällt. Eine Aufwandsmetrik würde
   die Verhältnisse umkehren.
3. **ARCH §2 deklariert eine Projektion als Messung.** Gemessen wurde die Bucket-Verteilung des
   *bestehenden* Mods (mit zugegebenen "judgement calls" an den Bucket-Grenzen). Die Layer-Anteile
   der *noch nicht existierenden* Architektur (core 80–85 %, adapter 10–15 %, profile 0–5 %) sind
   Extrapolation — "HIGH_CONFIDENCE (measured in this repo)" ist eine Tag-Aufwertung, die RESEARCH
   §9.11 ("share figures are not comparable") selbst untersagt.

**Korrektur:** Die 88 % als "Anteil der Zeilen, nicht des Aufwands" kennzeichnen; die
<400-Zeilen-Mechanismus-Zahl als die eigentlich tragfähige Aussage nach vorn ziehen; ARCH-Tabelle
auf LIKELY herabstufen und "measured" streichen. Für PLAN Phase 5/6 eine *Aufwands*-Messgröße
definieren (Personentage pro Port, klassifiziert), nicht Zeilen.

---

## Finding 2 — MAJOR — "INI-only Game-Profiles" ist von der OptiScaler-Evidenz nicht gedeckt

**Dokument/Abschnitt:** ARCH §2 (*"profiles/<game> ~0–5 % (target: INI-only, no code) — LIKELY —
OptiScaler precedent"*), §3.4 (*"Target: a new UE title ships with an empty profile"*); PLAN
Phase 5 (*"Target: profile-INI-only"*), Phase 7 Exit.

**Warum fragwürdig:**
1. **Quirk-Flags setzen Quirk-Code voraus.** Jedes der 55 `GameQuirk`-Enum-Mitglieder
   (nachgezählt in `prior-art/OptiScaler/OptiScaler/misc/Quirks.h`) ist ein *im Core implementierter
   Mechanismus*, der erst existierte, nachdem ein Spiel kaputt war. Ein neues Spiel, das einen noch
   nicht implementierten Quirk braucht, kostet Code, kein INI. Der "OptiScaler precedent" beweist
   also das Gegenteil des INI-only-Ziels: Er beweist, dass die Quirk-*Codebasis* über Jahre auf 55
   Mechanismen + ~190 Titeleinträge anwächst.
2. **Das eigene Spiel widerlegt die These bereits.** `Quirks.h:113`:
   `QUIRK_ENTRY_UE(beastofreincarnation, GameQuirk::DisableFSR2Inputs, GameQuirk::DisableFSR3Inputs, GameQuirk::AlwaysCaptureFSRFGSwapchain)` —
   **drei** Quirks, davon zwei, die ganze Input-Erkennungs-Subsysteme abschalten (False-Positive-
   Klasse, die in keinem der drei Hauptdokumente als Kostenklasse auftaucht; siehe Finding 12).
3. **Die Discovery-Ausfallquote liegt genau in der Zielfamilie am höchsten.** RESEARCH §3.7 selbst:
   UE4SS-Resolver-Ausfälle 22 % bei 5.4 (9-Spiele-Sample), ~12 % AOB-Ausfall gesamt, 34 Per-Game-
   Overrides. Wer in F4 portiert, landet statistisch schnell bei "Profil braucht doch eine
   Signatur/einen Override".
4. **PLAN Phase 7 Exit ("≥2 of 3 attempts") ist statistisch bedeutungslos** — zwei Erfolge aus
   drei Versuchen sind mit einer wahren Erfolgsrate von 50 % gut verträglich.

**Korrektur:** Ziel umformulieren: "Profil = INI, *sofern* der benötigte Quirk-Mechanismus schon
im Core existiert; jeder neue Mechanismus ist Core-Arbeit und wird gezählt." Phase-7-Exit auf eine
belastbare Stichprobe heben (z. B. 4 von 5 frischen Titeln, dokumentiert) oder ehrlich als
Trend-Indikator deklarieren.

---

## Finding 3 — MAJOR — ARCH §1: "all CONFIRMED at source level" ist eine unzulässige Tag-Aufwertung

**Dokument/Abschnitt:** ARCH §1 (*"Three research results dictate the shape (all CONFIRMED at
source level)"*).

**Warum falsch:**
- Punkt 3 enthält im selben Absatz: *"Whether true matrices measurably improve DLSS-G output is
  UNKNOWN"*. Ein Ergebnis, dessen Kern-Frage UNKNOWN ist, ist nicht "CONFIRMED at source level".
- Punkt 1 enthält die Abwesenheitsbehauptung *"Motion vectors cannot be found heuristically — no
  prior art exists"*. Source-CONFIRMED ist nur: *OptiScaler tut es nicht* (Report 05 §3.2). Die
  Nichtexistenz von Prior Art überhaupt ist prinzipiell nicht source-konfirmierbar; RESEARCH
  taggt die strukturellen Gründe korrekt HIGH_CONFIDENCE.
- Punkt 1 behauptet außerdem NGX-Konventionen als *"version-independent"* — RESEARCH §3.1 taggt
  den Versions-Span ausdrücklich nur HIGH_CONFIDENCE (gelesen wurden **zwei** öffentliche
  Plugin-Kopien, nicht 4.26→5.6 durchgängig), und "every UE game with native DLSS ships the *same*
  plugin" ist ein Allquantor über einen Markt, in dem Entwickler den Plugin-Quellcode besitzen und
  modifizieren dürfen (NvRTX-Branch-Titel, stark modifizierte Forks à la Fortnite/The Finals sind
  unverifiziert). RESEARCH trägt die Hedges; ARCH wirft sie weg.

Das verletzt die eigene Regel aus RESEARCH §"Confidence tags": *"Nothing has been upgraded."*

**Korrektur:** ARCH §1 Header ersetzen durch differenzierte Tags pro Ergebnis (1: CONFIRMED für
die gelesenen Kopien / HIGH_CONFIDENCE für den Span; 3: CONFIRMED, dass es *läuft* / UNKNOWN, was
es *kostet*). Den Allquantor "every UE game" auf "every UE game using the stock NVIDIA plugin"
einschränken und Nicht-Stock-Integrationen als Triage-Fall (Stand-down/DEGRADED) benennen.

---

## Finding 4 — MAJOR — ARCH §4 "Every step above is field-proven in this repo" ist für die Simulation-Marker nachweislich falsch

**Dokument/Abschnitt:** ARCH §4 (Datenfluss, Schritt 6: *"PCL eSimulationStart/End,
eRenderSubmitStart/End, ePresentStart"* + Schlusssatz *"Every step above is field-proven in this
repo"*).

**Beleg (Code):** `src/dlssg.cpp:4091–4097`:
> *"Deliberately NOT sent on the real path: that one opens its frame with eRenderSubmitStart/End
> … and has never sent a simulation pair, and mirroring an untested marker into the working path
> is not something a gap filler gets to decide. **The asymmetry is the experiment.**"*

Die Simulation-Marker werden also **nur** auf dem Marker-only-Pfad gesendet, sind auf dem realen
Frame-Pfad ausdrücklich **ungetestet**, und RESEARCH §2.3 + Open Question 15 sagen ein Drittes
("deliberately does not implement them yet" / "deliberately unimplemented"). Drei Dokumente,
drei Zustände; die stärkste Formulierung (ARCH: field-proven) ist die falsche. Da RESEARCH §2.3
gleichzeitig festhält, dass fehlende Sim-Marker Latenz/Pacing degradieren, ist das kein
Formfehler: Ein Port, der ARCHs Datenfluss 1:1 nachbaut, übernimmt einen ungetesteten Schritt
im Glauben, er sei erprobt.

**Korrektur:** In ARCH §4 die Sim-Marker als "(experimental — nur auf dem Marker-only-Pfad
erprobt, s. research/01)" kennzeichnen; RESEARCH §2.3 an den Code-Ist-Zustand angleichen.

---

## Finding 5 — MAJOR — Dynamic Resolution wurde aus der Synthese vollständig verloren; Triage-Gates unvollständig

**Dokument/Abschnitt:** RESEARCH §2 (gesamte Input-Contract-Sektion), ARCH §3.1 (`FrameInputs`),
PLAN Phase 4 (Triage-Report).

**Behauptung (implizit):** Der Input-Contract in RESEARCH §2.1/§2.2 sei vollständig.

**Warum falsch:** Report 03 §3.21 dokumentiert CONFIRMED die DRS-Anforderungen:
`DLSSGFlags::eDynamicResolutionEnabled` nur während aktiver DRS, `dynamicResWidth/Height` als
*feste* mittlere Auflösung ("changing it can glitch the frame rate"), Farbziel fix, per-Resource-
`Extent`s werden **verpflichtend**. Grep über alle drei Hauptdokumente:
`eDynamicResolution|dynamicResWidth|dynamic res` → **null Treffer**. Das `FrameInputs`-Interface
(ARCH §3.1) hat ein einzelnes `sl::Extent subrect` und keinerlei DRS-Modusumschaltung. UE5-Titel
fahren aber routinemäßig dynamische Auflösung (TSR-DRS; DLSS-DRS existiert ebenfalls) — genau die
Zielpopulation (c). Ein Port auf einen DRS-Titel schlägt mit dieser Architektur nicht "graceful"
fehl, sondern liefert wechselnde Subrects ohne gesetztes DRS-Flag — laut FG-Guide ein
Glitch-Rezept.

Zusatz: Der PLAN-Phase-4-Triage-Report prüft "engine + version family, D3D12, SR, FG, Reflex" —
aber **nicht** die Environment-Gates, die RESEARCH §8 selbst als CONFIRMED führt: HAGS an,
HDR-Format (FP16/scRGB ⇒ `eFailHDRFormatNotSupported`), Win10 20H1+, Driver-Mindestversionen.
Ein Triage-Verdikt "ARMED", das an HAGS oder einem scRGB-Swapchain zerschellt, ist kein Verdikt.

**Korrektur:** DRS als eigene Zeile in RESEARCH §2.1 aufnehmen; `FrameInputs` um
DRS-Zustand/Extents erweitern oder DRS-Erkennung als Stand-down-Grund definieren (Subrect-Varianz
über N Frames beobachten — Report 03 §"Dynamic res: Yes, observable" liefert die Methode bereits);
Triage-Checkliste um HAGS/HDR-Format/OS/Driver ergänzen.

---

## Finding 6 — MAJOR — Der OptiScaler-Präzedenzfall ist schwächer als dargestellt: `FGOutput=dlssg` ist jung, die "hundreds of titles" gehören einem anderen Backend

**Dokument/Abschnitt:** RESEARCH Executive Summary (*"portable, already proven by third parties"*),
§4.2; ARCH §1 (*"OptiScaler ships the same concept (FGInput=upscaler) across hundreds of titles
and engines"*).

**Warum fragwürdig:**
1. Die reife, feld-erprobte OptiScaler-Konfiguration ist **OptiFG = FSR-FG-Output**. Der
   `FGOutput=dlssg`-Pfad (echtes `sl.dlss_g` als Output) stammt aus dem großen FG-Rewrite der
   v0.9-Linie (Release 2026; Presse: "huge new release", FG-Settings "major rewrite"). Der Satz
   "already proven by third parties" verschmilzt die jahrelange Feldgeschichte des FSR-FG-Outputs
   mit einem jungen DLSS-G-Output. Insbesondere die zentrale Ableitung — *"OptiScaler beweist,
   dass echtes sl.dlss_g mit identity clipToPrevClip in der Breite läuft"* — stützt sich auf
   einen Pfad mit dünner Feldhistorie. (Identity-Matrix im Code verifiziert:
   `OptiScaler/framegen/dlssg/DLSSG_Dx12.cpp:468–480` — aber Code-Existenz ≠ Feldbeweis in der
   Breite.)
2. OptiScalers **eigene** Dokumentation widerspricht dem Komfort-Framing: `OptiScaler.ini`
   (HEAD) zu `FGInput=upscaler`: *"Can be used with any FG Output, **but might be imperfect with
   some**. To prevent UI glitching, **Hudfix is required**."* — Das relativiert sowohl den
   Identity-Matrix-Operating-Point als auch ARCHs "hudless/off — FG runs without HUD-less
   (CONFIRMED)" als *sichere* Default-Empfehlung: läuft ja, aber mit eingestandenem UI-Glitching.
3. RESEARCH/04 behauptet *"OptiScaler ships its own Streamline DLLs + nvngx_dlssg.dll"* — die
   INI sagt *"requires streamline dlls inside 'OptiScaler/streamline' folder + nvngx_dlssg.dll"*,
   was nach Nutzer-Beschaffung klingt. Konnte offline nicht final geklärt werden (siehe
   Nicht-verifiziert-Liste), ist aber für Finding 8 (Redistribution) entscheidungsrelevant.

**Korrektur:** In RESEARCH/ARCH sauber trennen: "Konzept FGInput=upscaler: breit erprobt (mit
FSR-FG-Output). Konzept FGOutput=dlssg: source-verifiziert, feld-jung." Die HUD-less-Aussage um
OptiScalers eigenen Hudfix-Vorbehalt ergänzen.

---

## Finding 7 — MAJOR — Der Satisfactory-"Correctness Oracle" ist methodisch nicht sauber und technisch unbudgetiert

**Dokument/Abschnitt:** PLAN Phase 6 (*"run Satisfactory (UE5.3.2, native FG) as the stand-down +
correctness oracle on the side (A/B our FG vs native FG on identical scenes)"*); RESEARCH §7
(*"the cleanest possible correctness oracle"*).

**Warum fragwürdig:**
1. **Koexistenz zweier Streamline-Instanzen im selben Prozess ist ungelöst.** Satisfactory lädt
   als Native-FG-Titel StreamlineCore; RESEARCHs *eigene* Evidenz (Streamline Issue #77, §3.8)
   zeigt, dass der Engine-Plugin-Present-Hook **selbst bei `r.Streamline.Load.DLSSG=0`** aktiv
   wird. Unser Injektor bekäme SL-geproxte Interfaces vom Spiel *und* brächte einen zweiten
   `sl.interposer` mit. Kein Phasenplan-Punkt budgetiert diese Arbeit; die Stand-down-Logik
   (Phase 4) müsste für das Experiment gezielt deaktiviert werden — der Plan erwähnt nicht einmal,
   dass Oracle-Betrieb und Stand-down-Feature einander ausschließen.
2. **Konfundierung:** Natives FG hat echte Engine-Matrizen, echtes HUD-less via
   ISceneViewExtension, eigenes Pacing. Ein A/B "unser FG vs. natives FG" misst die Summe aller
   Unterschiede, nicht die Korrektheit unserer Integration. Als Qualitäts-*Obergrenze* nützlich,
   als "Correctness Oracle" (suggeriert: Abweichung = unser Fehler) ist es überverkauft.

**Korrektur:** Oracle umdefinieren als "Referenz-Obergrenze, sequentiell erhoben (Session A nativ,
Session B injiziert, Spiel-FG deaktiviert und SL-Koexistenz explizit als eigene Arbeitsposition)".
Die Koexistenz-Machbarkeit (zwei Interposer, ein Prozess) als eigenes Phase-6-Risiko mit
Go/No-Go-Spike aufnehmen.

---

## Finding 8 — MAJOR — Rechtliche Risiken: NVIDIA-Lizenzen komplett unanalysiert, und ein interner Widerspruch bei Signatur-Checks

**Dokument/Abschnitt:** RESEARCH §4.5 (nur GPL), §8 (keine Lizenz-Zeile), PLAN Guiding
Constraints (nur GPL), ARCH §5.

**Warum ein Loch:** Die Dokumente führen eine sorgfältige GPL-Analyse — und **keine einzige
Zeile** zu NVIDIAs eigenen Bedingungen, obwohl:
1. Der Mod **sieben NVIDIA-Binaries redistributiert** (`src/streamline.cpp:54ff`: "The seven DLLs
   of the unmodified NVIDIA SL 2.12.0 payload", inkl. `sl.dlss_g.dll`, `nvngx_dlss.dll`).
   Streamline-Quellcode ist MIT, aber die NGX-Komponenten stehen unter der **NVIDIA RTX SDKs
   LICENSE** (im Scratchpad: `sl-sdk/external/ngx-sdk/license.txt`): Distribution nur *"as
   incorporated … into a software application"* mit *"material additional functionality"* (§1c,
   §2a), **kein** Stand-alone-Vertrieb (§4b), **kein Reverse Engineering** (§4a). Ob ein Mod, der
   neben ein fremdes Spiel gelegt wird, diese Bedingungen erfüllt, ist mindestens offen — und
   gehört vor jede Veröffentlichung geklärt.
2. Die Evidenzbasis und der Plan stützen sich auf Reverse-Engineering des **binary-only**
   `sl.dlss_g` (dlssg-to-fsr3-Erkenntnisse; geplantes JSON-Patching via `slOnPluginLoad`, das
   NVIDIAs HAGS- und VSync-Gates gezielt aushebelt; Architektur-Spoofing). Das kollidiert
   potenziell mit §4a derselben Lizenz und mit dem NVIDIA-Relations-Argument, das RESEARCH beim
   fakenvapi-Verzicht selbst anführt — dieselbe Risikoabwägung wird für die JSON-Patches nicht
   gemacht, obwohl sie qualitativ dasselbe sind (Vendor-Gate defeaten).
3. **Interner Widerspruch:** RESEARCH §8 Hard Rules: *"Do not implement PEB unlinking or
   signature-check bypasses beyond a vendor's own dev workflow"* — gleichzeitig empfiehlt §11.8
   die Übernahme von OptiScalers nvngx-HMODULE-Trick, und §3.1 nennt als portabelste
   Interception-Route (1) *"replace/proxy nvngx.dll … needs the NVIDIA signature-check bypass"*.
   Entweder gilt die Hard Rule (dann fällt Route 1 und der Trick ist grenzwertig), oder sie gilt
   nicht — beides zugleich geht nicht.
4. Unerwähnt außerdem: Spiel-EULAs (Kapitel fehlt vollständig), Microsoft-Store/GDK-Nutzungs-
   bedingungen (nur die *technische* Modifizierbarkeit wird zitiert), und die Wartungspflicht aus
   §2c der RTX-Lizenz bei Weitergabe.

**Korrektur:** Eigenes Kapitel "Legal/Distribution" in RESEARCH §8: (a) RTX-SDKs-Lizenz-Analyse
für die 7 vendored DLLs (Alternative: Nutzer beschafft die NVIDIA-Binaries selbst, wie es die
OptiScaler-INI nahelegt), (b) Konsistenzentscheidung Hard-Rule vs. nvngx-Route, (c) EULA/ToS-Zeile
pro Zielspiel in der Kandidatenmatrix.

---

## Finding 9 — MAJOR — Erstanbieter-Konkurrenz übersehen: NVIDIA Smooth Motion (und Lossless Scaling) fehlen in Prior Art und Marktanalyse

**Dokument/Abschnitt:** RESEARCH §4 (Projekt-Tabelle), §3.8 (addressable market), §7; ARCH §1
(Scope), PLAN (Standing risks).

**Warum ein Loch:** NVIDIA **Smooth Motion** ist Treiber-Level-FG für DX11/DX12-Titel *ohne*
natives FG — seit RTX-50-Launch, inzwischen **offiziell für RTX 40** freigeschaltet (TweakTown/
PC Gamer/TechSpot, 2025/26; Vulkan-Support nachgereicht). Das ist exakt die Wertschöpfung dieses
Projekts ("FG nachrüsten, wo keins ist") auf exakt der Hardware-Population, auf die das Projekt
ohnehin beschränkt ist (Reflex-Gate ⇒ RTX 40+). Die verbleibende差 (Qualitätsvorteil durch echte
MV/Depth aus dem SR-Tap vs. blinde Treiber-Interpolation) mag real sein — aber sie ist dann das
*eigentliche Produktargument* und müsste benannt und gemessen werden. Kein einziges der drei
Hauptdokumente erwähnt Smooth Motion — obwohl das Repo es andernorts kennt
(`docs/flicker-investigation-prompt.md`, R4). **Lossless Scaling** (LSFG), das kommerziell
erfolgreichste FG-Injektionsprodukt überhaupt (S3-Klasse), taucht nur als Unwrap-Chain-Randnotiz
in Open Question 9 auf, nicht als Prior Art / Konkurrenz / Qualitäts-Baseline. AMD AFMF als
dritter Datenpunkt derselben Klasse fehlt ebenso.

**Korrektur:** Beide in die §4-Tabelle aufnehmen (Kategorie S3/driver-level); in §3.8 einen
Absatz "Warum uns Smooth Motion nicht obsolet macht" mit messbarem Qualitätsargument (das
E1-Setup kann direkt einen dritten Arm bekommen: Smooth Motion vs. unser FG auf derselben Szene);
PLAN-Standing-Risks um "Erstanbieter schließt die Lücke per Treiber" ergänzen.

---

## Finding 10 — MINOR — PLAN widerspricht RESEARCH bei der Port-Reihenfolge; das Proof-of-Portability-Kriterium 2 ist faktisch falsch etikettiert

**Dokument/Abschnitt:** PLAN Phase 5/6 + "Proof of Portability" Kriterium 2; RESEARCH §11.13.

**Behauptungen:** RESEARCH §11.13: *"pick **Deep Rock Galactic** as the first port because its
in-binary DX11↔DX12 switch is the only controlled experiment available"* (HIGH_CONFIDENCE on the
ordering). PLAN: Phase 5 = **Lies of P**, DRG erst in Phase 6 und dort nur als *Alternative* zu
SH2R. Nirgends wird die Abweichung begründet. Zusätzlich sagt RESEARCH §3.8, F2 (4.27) bringe
*"a much smaller payoff"* — der Plan kreuzt also zuerst in die Familie mit dem kleinsten Markt.
Vertretbar (float/double-Grenze früh testen, LukeFZ-Referenz), aber unbegründet und im Widerspruch
zur eigenen Empfehlung samt HIGH_CONFIDENCE-Tag.

**Faktenfehler:** PoP-Kriterium 2 verlangt *"one title verified under forced DX12 **where DX11 is
the default** (DRG or Lies of P)"* — Report 07 sagt für DRG ausdrücklich *"defaults to DX12 if
not chosen"*; für Lies of P ist der Default in keiner Quelle belegt (PLAN Phase 5 behauptet
"DX11 default" ohne Beleg; Report 07 sagt nur "DX11 and DX12 selectable").

**Korrektur:** Entweder Reihenfolge an §11.13 angleichen oder die Abweichung im PLAN mit einem
Satz begründen; PoP-Kriterium 2 umformulieren ("one title verified under DX12 where DX11 is *an
available mode*"); den Lies-of-P-Default vor Phase 5 verifizieren.

---

## Finding 11 — MINOR — LukeFZ-Charakterisierung intern inkonsistent; "external ground truth" überzeichnet

**Dokument/Abschnitt:** RESEARCH §4.1 (Tabelle: *"PureDark / LukeFZ / Uniscaler — closed, paid"*)
vs. §7/PLAN Phase 5 (*"free, public, still-maintained third-party FG injection (LukeFZ)"*).

**Warum fragwürdig:** Beide Aussagen stehen unvermittelt nebeneinander. Report 04 §9.5 räumt
selbst ein, die Closed-Source-Sektion sei *"the weakest section"* (Sekundärquellen). Selbst wenn
der Lies-of-P-Mod frei ist: Er ist **closed source** — als "ground truth" taugt er nur für
Black-Box-Vergleiche (Output/Pacing), nicht als Implementierungs-Referenz; und er ersetzt laut
Titel FSR2-Inputs durch DLSS-FG, was die Vergleichbarkeit mit unserem DLSS-SR-Tap zusätzlich
einschränkt. "Ground truth we get nowhere else" ist damit doppelt relativiert.

**Korrektur:** Tabelle in RESEARCH §4.1 differenzieren (LukeFZ: einzelne Mods frei, closed
source); in PLAN Phase 5 "ground truth" durch "Black-Box-Referenz" ersetzen.

---

## Finding 12 — MINOR — Die Synthese unterschlägt zwei der drei BoR-Quirks und damit eine ganze Kostenklasse

**Dokument/Abschnitt:** RESEARCH Executive Summary + §4.2 (*"this very title already carries
`AlwaysCaptureFSRFGSwapchain` in OptiScaler's [table]"*).

**Beleg:** `Quirks.h:113` listet **drei** Quirks; `DisableFSR2Inputs`/`DisableFSR3Inputs` fehlen
in der Synthese (Report 04 §387 hat sie korrekt). Diese zwei sind qualitativ die interessanteren:
Sie zeigen, dass generische *Input-Autodetektion* auf UE-Titeln False Positives produziert —
eine Fehlerklasse, die die eigene Architektur (taps/ mit "per-frame validity gating") genauso
treffen kann und die nirgends als Risiko geführt wird.

**Korrektur:** Alle drei Quirks in §4.2 nennen; "Input-Detection-False-Positives" als sechste
Quirk-Kategorie in §4.4 aufnehmen.

---

## Finding 13 — MINOR — "SR-or-TSR" im adressierbaren Markt widerspricht dem harten Scope-Gate

**Dokument/Abschnitt:** RESEARCH §3.8 (*"(c) UE5 + DX12 + **SR-or-TSR** + no native FG is the
injection target"*) vs. ARCH §1 (Scope-Gate: *"game ships native DLSS Super Resolution"*).

**Warum falsch:** Ein TSR-only-Titel hat keinen NGX-Call — Tier A hat dort per Konstruktion keine
Quelle für Depth/MV (das ist das zentrale Negativ-Resultat aus Report 05 §3.2). TSR-Titel in
Bucket (c) zu zählen bläht den adressierbaren Markt um genau die Titel auf, die das Scope-Gate
ausschließt. §7 ("UE5 + TSR, no DLSS at all has no verified candidate") zeigt, dass die Autoren
das selbst gemerkt, aber nicht zurückpropagiert haben.

**Korrektur:** Bucket (c) auf "UE5 + DX12 + native DLSS-SR + no native FG" einschränken;
TSR-only als eigenen, ausgeschlossenen Bucket ausweisen.

---

## Finding 14 — MINOR — Multi-View-Konstellationen (Split-Screen, Instanced Stereo) sind unbehandelt

**Dokument/Abschnitt:** RESEARCH §1 (3.8 "largest view wins" als GENERIC), §2.4 (viewport 0);
ARCH §3.1 (`viewId // for multi-view filtering`).

**Warum fragwürdig:** "Largest view wins" und "viewport 0 only" setzen genau **eine** Primärsicht
voraus. Ein Split-Screen-UE-Titel liefert zwei gleich große Primär-Views mit verschiedenen Kameras;
der Filter wählt willkürlich, FG interpoliert den gesamten Backbuffer mit den Konstanten *einer*
Kamera — plausibel falsch, ohne Diagnose. Instanced-Stereo-Layouts (`ClipToPrevClip[2]`,
Report 02 §86) brechen zusätzlich die Offset-Pack-Annahme. Beide Fälle sind selten in der
Zielpopulation, aber sie gehören als *erkennbarer Stand-down-Grund* in die Triage (View-Zählung
pro Frame wird in PLAN Phase 0 Punkt 4 sogar schon geloggt — die Konsequenz fehlt nur).

**Korrektur:** Triage-Regel ergänzen: ">1 gleichgroße Primärsicht pro Frame ⇒ DEGRADED/OFF";
Instanced-Stereo als expliziten Nicht-Support dokumentieren.

---

## Finding 15 — MINOR — ARCH lässt die Hedges der Discovery-Evidenz fallen (FSceneView-Anchor, IConsoleManager)

**Dokument/Abschnitt:** ARCH §2 (engines/unreal: "thin, optional adapters"), §3.3; PLAN Phase 3.

**Warum fragwürdig (Einzelpunkte, alle aus der eigenen Evidenz):**
1. UEVR als *"existence proof across UE 4.8–5.4"* gilt für Titel, auf denen UEVR läuft; die
   einzige quantitative Ausfallmessung im Korpus (UE4SS: ~12 % AOB-Fail, 22 % bei 5.4) zeigt die
   Fehlerquote genau dort, wo dieses Projekt zielt (große custom AAA-Builds). PLAN Phase 3 nennt
   das Risiko immerhin "high" — ARCH §2 nennt den Adapter trotzdem "thin" und beziffert ihn mit
   10–15 % LIKELY, ohne die Ausfallquote zu erben.
2. Der IConsoleManager-Zugriff hat laut RESEARCH §3.5 drei operative Haken (Set-by-Priority
   schluckt Writes lautlos; Game-Thread-Pflicht; "insanely slow" auf obfuskierten Builds) — ARCHs
   `engines/unreal/cvars`-Modul und der Phase-3-Plan erwähnen keinen davon (kein
   Thread-Marshalling, keine SetBy-Eskalation via `SetByConsole`-Priorität o. ä.).
3. Der Kern-Nutzen des Ctor-Ansatzes (stabile *führende* Felder von `FSceneViewInitOptions`)
   hängt an UEVRs eigener Warnung, dass Heuristiken bei UE5 lautlos die Bedeutung wechseln
   (vtable-Probe-Fallback, Report 06) — ARCH übernimmt die Technik ohne den Warnhinweis.

**Korrektur:** ARCH §2-Tabelle um eine "erwartete Ausfallquote pro Familie"-Spalte ergänzen
(F4 ≈ zweistellig, aus dem UE4SS-Korpus); cvars-Modul um Game-Thread-Dispatch und
SetBy-Verhalten spezifizieren.

---

## Finding 16 — NOTE — "MFG does not change the input contract (CONFIRMED)" ist nur header-/changelog-stark; Wartungslast und Versionsdrift des binary-only Plugins unbewertet

**Dokument/Abschnitt:** RESEARCH §2.5, §2.1-Vorbemerkung; PLAN (Standing risks).

`sl.dlss_g` ist unveröffentlicht (RESEARCH sagt es selbst). "CONFIRMED" trägt für den *Header-
Contract*; ob die 4.x-Binaries (Flip Metering auf RTX 50, Pacing-Änderungen) das *Verhalten*
der hier feld-erprobten Lektionen (z. B. Lesson 1: Options jede Frame; Lesson 14: eigener
Limiter) erhalten, ist prinzipiell offen. Dazu: Der Mod vendort SL 2.12.0 mit deaktiviertem OTA —
der Plan enthält keine Update-Policy (wann wird der Payload gehoben, wer re-validiert dann die
16 Lektionen auf N Spielen?). Die Wartungslast "ein Maintainer × N Spiele × Spiel-Patches ×
SL-/Treiber-Drift" wird nirgends auch nur überschlagen, obwohl die Quirk-Ökonomie-Zahlen
(OptiScaler: 55 Flags über Jahre) genau diese Kurve zeigen.

**Korrektur:** Tag auf "CONFIRMED (contract) / UNKNOWN (behaviour of newer binaries)" splitten;
PLAN um eine SL-Payload-Update-Policy und eine ehrliche Wartungs-Überschlagsrechnung ergänzen.

---

## Finding 17 — NOTE — Kleininkonsistenzen

1. ARCH §5: *"Adopt OptiScaler's **four** `sl.dlss_g` JSON patches"* — die eigene Liste
   (RESEARCH §4.3) hat **fünf** Einträge (hooks, exclusive_hooks, external.feature.tags,
   vsync.supported, external.hws.required).
2. RESEARCH Exec Summary: *"the entire game-specific surface is camera-matrix acquisition"* —
   korrekt für den 3 %-GAME-Bucket, verschweigt an dieser Stelle aber die 9 % UNREAL_SPECIFIC,
   die bei einem Nicht-UE-Port ebenfalls Arbeit sind (weiter unten korrekt aufgeschlüsselt).
3. PLAN Phase 0 E1: Bewertung per "captured footage and judge ghosting" — kein objektives
   Kriterium definiert; die ImGui-"Dynamic Objects"-View (Kamera-Motion muss schwarz sein) aus
   RESEARCH §2.6 ist das bessere, bereits dokumentierte Oracle und sollte das primäre
   Exit-Kriterium sein, Footage nur sekundär.
4. RESEARCH §1 (Datenfluss G) sendet `slSetTagForFrame` **vor** `slSetConstants`; ARCH §4 listet
   Constants (3.) vor Tags (4.). Vermutlich egal — aber wenn die Reihenfolge egal ist, sollte
   eines der Dokumente es sagen, statt zwei verschiedene "field-proven" Reihenfolgen zu zeigen.

---

## (a) Nicht selbst verifizierbare Punkte (ehrlich gekennzeichnet)

1. **Einführungsdatum von OptiScalers `FGOutput=dlssg`**: Clone ist shallow (51 Commits bis
   2026-07-05); Websuche belegt den FG-Rewrite in der v0.9-Linie (2026), aber nicht das exakte
   Erstrelease des dlssg-Outputs. Finding 6 stützt sich auf die v0.9-Datierung.
2. **Ob OptiScaler-Releases NVIDIA-Binaries bündeln** (Behauptung in Report 04) oder der Nutzer
   sie beschafft (INI-Wortlaut) — kein Release-Artefakt offline prüfbar.
3. **Lies-of-P-Default-Renderer** (DX11 vs. DX12) — beide Dokumente behaupten Verschiedenes,
   keine Quelle prüfbar.
4. **DRG: exakte Engine-Minor und native DLSS-SR** — nur über Steam-Foren belegt (Report 07 sagt
   das selbst).
5. **NGX-Plugin-Uniformität über alle UE-DLSS-Titel** — nur zwei öffentliche Plugin-Kopien wurden
   gelesen; modifizierte Plugins/NvRTX-Titel bleiben unverifiziert (betrifft Finding 3).
6. **Die zentrale Sachfrage selbst** (bringt `clipToPrevClip` messbar Qualität?) — von allen
   Beteiligten als offen deklariert; E1 ist das richtige Experiment.
7. **WinGDK-Integritätsverhalten, EAC-Policy** — von den Dokumenten selbst korrekt als UNKNOWN
   geführt; nicht prüfbar.
8. **Rechtliche Bewertung** (Finding 8) — ich habe die Lizenztexte gelesen, aber keine
   juristische Prüfung ersetzt; das Finding besagt "unanalysiert", nicht "verboten".

## (b) Gesamturteil

**Ja, mit Einschränkungen.** Die Kernthese — engine-agnostischer Core auf DXGI/D3D12/NGX/
Streamline plus dünner, degradierbarer UE-Adapter — wird von der Evidenz in ihrer *Richtung*
getragen: Der NGX-Tap ist als Datenquelle sauber begründet (inkl. des starken Negativ-Resultats
zu MV-Heuristiken), OptiScaler beweist die Konzept-Machbarkeit auf Source-Ebene, und der eigene
funktionierende BoR-Pfad ist ein echter Existenzbeweis. Die *Quantifizierung* trägt dagegen
nicht: "~88 %"/"80–85 % Core" ist Zeilen-, nicht Aufwandsarithmetik und in ARCH unzulässig zur
Messung aufgewertet; "INI-only Profiles" widerspricht der eigenen OptiScaler-Evidenz (55
Quirk-*Mechanismen* im Code, drei Quirks für genau dieses Spiel); und der DLSS-G-Output-Präzedenz-
fall ist jünger und dünner, als die Executive Summary suggeriert. Drei Löcher sind materiell:
**Dynamic Resolution** (im Contract dokumentiert, in Architektur und Plan verloren), **Recht/
Redistribution** (sieben vendored NVIDIA-DLLs, null Analyse, plus interner Widerspruch bei
Signatur-Checks) und **Erstanbieter-Konkurrenz** (Smooth Motion deckt den Use Case auf derselben
Hardware treiber-seitig ab und fehlt vollständig). Bevor Phase 1 beginnt, sollten Findings 1–9
eingearbeitet sein; keins davon kippt die Architektur, aber mehrere kippen Formulierungen, auf
denen der Phasenplan seine Exit-Kriterien baut.
