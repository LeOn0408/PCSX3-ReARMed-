# DarkStation PS3 — changelog

Standalone PS3 port of the PCSX-ReARMed lineage (PCSX3-ReARMed `ps3-port`).
Personal build: the package bundles the user's own PS1 BIOS dump. Do not
redistribute.

## 01.32 — memory card slots (2026-12-07)

- The Memory cards screen is now card-oriented: `LEFT`/`RIGHT` picks SLOT 1
  (the per-game `<ID>.mcd`) or SLOT 2 (`slot2.mcd`), shows the file name and
  size, `X` backs it up to `USRDIR/backups`, `Square` twice deletes it.
- The chosen card slot is stored in `settings.cfg` as `mcslot`. Both cards are
  still always loaded by the core, exactly as before.

## 01.31 — savestate slots (2026-12-07)

- The in-game pause menu (`SELECT+START`) now shows the active slot and lets
  `LEFT`/`RIGHT` pick it; save and load use that slot. The slot is stored in
  `settings.cfg` as `stslot` (0..9).
- The Save manager lists every slot (`.st0`..`.st9`) instead of only `.st0`.

## 01.30 — settings managers reachable, Russian UI hidden (2026-12-07)

- Settings: `X` on **Save manager** / **Memory cards** now opens the manager
  screens. The functions existed but were never called, so the rows did
  nothing. The footer hint mentions `X open`, and the manager creates its
  directory if missing.
- The Russian UI is hidden while the translation is unfinished: the Language
  row is gone from Settings and `ws_lang` is forced to 0. The `lang` key is
  still written to `settings.cfg`.

## 01.29 — RSX safety limit (2026-12-05)

- RSX resolution is capped at 200%. At 300% the GPU stopped flipping and the
  app hung in `wait_prev_flip`.
- `rsx-prof` now includes the active scale.

## 01.28 — RSX profiling (2026-12-05)

- Added `rsx-prof` counters, logged every 600 frames: ms/frame for flush,
  copy, upload, readback and GPU wait, plus draws/verts/uploads/reads.
- No rendering changes.

## 01.27 — DualShock icon (2026-12-05)

- New XMB icon based on the supplied DualShock / PS1 EMU art.
- No emulation changes.

## 01.26 — Russian UI (2026-12-05)

- Settings screen, pause menu, save/memory-card managers and the main menu
  are translated to Russian when Language is set to Russian.
- Values (On/Off/Auto, CPU core, picture mode) follow the selected language.
- No emulation changes.

## 01.25 — first release (2026-11-22)

Base: upstream `Jayglass1/PCSX3-ReARMed-` `ps3-port` @ `0b940ce`
(2026-10-31, "RSX: log textured prim details late in a run").
Title ID stays `WSTN00001` so existing saves and `settings.cfg` keep working.

### Added

- **DarkStation PS3 branding** and its own XMB icon (`ICON0.png`).
  `PARAM.SFO` title is now `DarkStation PS3` (the build script used to force
  `WiiStation PS3`, overriding `sfo_bios.xml`).
- **Settings screen** (DuckStation-style) with persisted `settings.cfg`:
  CPU core (Interpreter / Dynarec / Lightrec), Frameskip (auto), Picture
  (Sharp / Smooth), Controller (Digital / Analog), CPU clock (7 steps),
  Resolution (100–400 % in 25 % steps), FXAA (5 levels), SPU renderer,
  Turbo CD (4 levels), GPU (Software / RSX), FPS overlay, Language (EN / RU),
  Save manager, Memory card manager.
- **In-game pause menu** on `SELECT+START`: Resume, Save state, Load state,
  Exit to game menu.
- **Save state / memory card managers**: `X` backup, `Square` twice to delete,
  `Circle` back; backups go to `USRDIR/backups`.
- **Savestates on the PS3 path**: `USRDIR/savestates/<ID>.st<slot>` (gzip).
- **Game list scanning** of the app folder, `/dev_hdd0/PSXISO`,
  `/dev_hdd0/ROMS/psx`, `/dev_usb000/1`, NTFS volumes (`/dev_ntfs0..3`,
  `/dev_ntfs`) and **exFAT** via the bundled FatFs (`exfat_fs.c`,
  `exfat_probe.c`).
- **DualShock rumble**: `0x4D` motor map, small/large motor values applied
  through `ioPadSetActDirect`.
- **Language switch and Cyrillic font** groundwork (`font_cyr.h`); the
  Russian translation is still incomplete.

### Changed

- `build_app_bios.sh` builds DarkStation packages with the local BIOS and
  `APP_VER`/`VERSION` bumped monotonically (now 01.25).
- Lightrec glue: a late interrupt schedules a new timeslice instead of
  asserting, a single JIT call is capped at one frame, and execution aborts
  when the emulator is asked to stop.

### Fixed

- Lightrec crash on late IRQ (`assert(cycles_pcsx > 0)` with stale
  `next_interupt`).
- Savestate thumbnail was written from an uninitialised buffer.
- PS3 savestate save/load used the Wii (`/wiisxrx/...`) path.
- RSX: mask-bit-tested primitives and texture-window sprites now read VRAM
  back instead of drawing on top of stale GPU output; texture-window
  parameters are captured for the SPU renderer.

### Known issues

- RSX 4x remains unstable; 100 % and 200 % are the safe range.
- Triangle flicker can still appear for a few seconds at 100/200 %.
- In RSX mode texture-window primitives and lines are still drawn on the CPU
  at 1x (visible low-res elements at 2x–4x).
- Russian translation is partial.
- EU/JP BIOS is not selected automatically by disc ID.
