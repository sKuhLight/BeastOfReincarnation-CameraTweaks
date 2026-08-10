# Auftrag: Flickering mit horizontalen Glitch-Linien — Reststrecke

Du arbeitest im Repo `C:\Users\pasca\Documents\repositorys\BoR\BeastOfReincarnationFix`
(Branch `main`). Der Mod ist ein funktionierender DLSS-FG-Port (dxgi.dll-Proxy,
Streamline 2.12). Symptom: zeitweises Flickern mit **horizontalen Riss-/Glitch-Linien**.
Die Analyse vom 2026-08-10 abends (4 parallele Reviews: PresentMon-CSV, Log-Diff über
drei Sessions, Code, Web) hat die Mechanik weitgehend geklärt — dieses Dokument ist der
Stand plus die offene Reststrecke. Setup: RTX 4070 Ti, 5120×1440 @ 240 Hz G-Sync,
Treiber 610.74, HDR10, Spiel läuft **windowed** (FLIP_DISCARD, „windowed yes").

## Was BELEGT ist (nicht erneut untersuchen)

1. **Das Flickern ist Tearing.** Das Spiel präsentiert nativ mit SyncInterval 0 +
   `DXGI_PRESENT_ALLOW_TEARING` (Flags 0x200, Chain 0x802 — beides vom Spiel, nicht vom
   Mod). FG erzeugt 2 Flips pro Realframe; deren Display-Platzierung ist mittig gepaced
   (A/(A+B) p50 = 0,499 — das Metering funktioniert!), aber die Flips hängen an KEINEM
   Refresh-Raster (Phasenlage modulo 4,167 ms gleichverteilt, χ²≈11 bei df=9) und
   Streamline meldet im Flicker-Fenster durchgehend `GSYNC FS OFF is 1, VSync enabled
   is 0`. Jeder Flip landet an beliebiger Scanout-Position → wandernde horizontale
   Linien. Beleg: `docs/logs/flicker-*`-Artefakte, CSV-Auswertung in der Analyse-Session.
2. **`ForceVsync = 1` ist der verifizierte Killswitch.** Der Overlay-/INI-Schalter
   schreibt Presents auf (SyncInterval 1, Flags 0x0) um, und das schlägt bis in die
   ECHTEN dlfg-Presents durch — dlfg loggt selbst `SyncInterval=1`
   (validation-1744-Log, +15391 ms), rsync bestätigt `VSync enabled is 1`. Kosten im
   Feld: keine (present-Bucket p50 0,08–0,17 ms, Client-Rate unverändert). Die
   „Flicker weg/da"-Historie deckt sich exakt mit den ForceVsync-Toggles der Sessions:
   17:44-Lauf (ForceVsync=on) = sauber; 18:11:44–18:17:56 on = sauber; ab 18:17:56 off
   → Flicker-Capture. **Die Deploy-Methode (Hardlink vs. Kopie) war unbeteiligt.**
3. **Verstärker DLAA:** Der Wechsel auf DLAA/100 % (18:16:15) halbierte die Base-Rate
   54→31 fps und produzierte als einzige Session 5× `eWarnOutOfVRAM` (natives
   5120×1440 + HDR10 + FG auf 12 GB). Niedrige Base-Rate = größere Hold-Schwankungen
   pro Flip = sichtbarere Tears.
4. **Entlastet:** ReShade (lädt 0 Addons, im Fenster stumm; renodx nicht im Prozess),
   Flip-Metering-Zustand (flappt in der flickerfreien 15:36-Session HÄUFIGER als im
   Flicker-Lauf), `interpolation state changed`-Rate (überall ~2–3/min),
   sanitizeResourceExtent (1× beim Start, in allen Sessions), Deploy-Methode.
5. **Wichtige Messwarnung:** `msBetweenPresents` ist für FG UNBRAUCHBAR (generierte
   Frames loggen ~0 ms — PresentMon-Issue #388, normales FG-Muster). Belastbar ist nur
   `msBetweenDisplayChange` + `msFlipDelay`. Nicht wieder in diese Falle laufen.
6. NVIDIA-Rezept (offiziell): FG + G-Sync ⇒ **NVCP V-Sync = Ein** (Reflex cappt dann
   knapp unter Refresh). Streamline-Guide 22.3: NVCP „Force ON" überstimmt App-VSync-OFF.

## Sofortmaßnahme für den Spieler (kein Code)

`[DLSSG] ForceVsync = 1` in der INI (nicht nur Overlay — überlebt so den Neustart).
Optional zusätzlich in der NVCP für die Spiel-EXE V-Sync = Ein (gleiche Wirkung von der
Treiberseite). Bei DLAA + FG auf 12 GB mit VRAM-Warnungen rechnen — Balanced/Quality
ist die sichere Kombination.

## Die Reststrecke (offene Fragen, je ein Lauf)

| Nr. | Frage | Test | Erwartung/Entscheid |
|---|---|---|---|
| R1 | Hält `ForceVsync = 1` unter dem Flicker-Szenario? | INI-gesetzt, DLAA, gleiche Szene, 60 s PresentMon + sauberes Fenster (KEIN Alt-Tab, KEIN F12 — das 18:19-Capture war dadurch verunreinigt) | CSV: SyncInterval 1/Flags 0, DisplayChange auf Raster, keine Linien → Fall geschlossen, Doku |
| R2 | ~~Warum meldet rsync `GSYNC FS OFF is 1`?~~ **GELÖST (Session 19:13):** G-Sync stand in der NVCP auf „nur Vollbild", das Spiel läuft windowed → VRR griff nie. Nach Umstellung auf „Fenster- und Vollbildmodus" meldet rsync im Gameplay `GSYNC FS OFF is 0` und kippt nur bei Fokusverlust auf 1 (Alt-Tab 19:15:40 ↔ +112 s belegt). Semantik der Zeile damit geklärt: 0 = VRR aktiv. | — | Restlücke: oberhalb 240 presented (Menüs) fällt VRR raus → `ReflexFpsLimit ≈ 230` als Schutznetz; das validiert zugleich den Pacer (R1-Capture kann mit ForceVsync=0 + Cap gefahren werden) |
| R3 | Lohnt ein neuer Mod-Modus „Tearing-Flag strippen, SyncInterval 0 lassen"? | Implementieren (risikofrei: Present OHNE 0x200 auf 0x800-Chain ist legal — swapchain.cpp-Analyse F9; heute existiert kein solcher Modus, ForceVsync=1 koppelt beides) als `ForceVsync = 2` o. ä.; A/B gegen R1 | G-Sync-freundlicher No-Tear-Modus ohne VSync-Latenz — nur sinnvoll, wenn R2 VRR bestätigt |
| R4 | Ist Smooth Motion überall aus? | NVIDIA App: global + Spiel-Profil prüfen | Nur Ausschluss-Häkchen (610.74 fixte einen Smooth-Motion-Flicker) |
| R5 | DLAA+FG-VRAM-Grenze dokumentieren | 10 min DLAA + FG, `eWarnOutOfVRAM` zählen; dann Balanced als Gegenprobe | Release-Notes-Absatz: „DLAA bei 5120×1440+HDR mit FG braucht >12 GB" |
| R6 | Die unerklärte 3-s-Blockade (18:19:19, present p50 162–204 ms, ohne Fokus-/Slomo-Ereignis) | Nur falls sie wieder auftritt: [FG-time]-Umfeld + SL-Log der Sekunde sichern | Einzelfall vs. Muster |

## Methodik (unverändert gültig)

Eine Variable pro Lauf; 60 s gleiche Szene; PresentMon-Kommando siehe
`docs/fg-measurement-playbook.md` Abschnitt 0 (`--v1_metrics`); Diag-Log nach jedem
Lauf wegkopieren; Capture-Hygiene: kein Alt-Tab, kein F12-Freeze im Messfenster.
Rohdaten der Analyse: `C:\Tools\flickering.csv` (Capture 18:18:27–18:19:27),
Session-Logs im Scratchpad der Analyse-Session bzw. als `docs/logs/`-Archive.
