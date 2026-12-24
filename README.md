# SAVEMGR.ELF v1.0 — PS2 Memory Card ↔ USB Save Manager

Complete PlayStation 2 homebrew save manager built with pure **PS2SDK** (zero extra port dependencies). Browse, inspect, back up, restore, copy, safely move, and delete PS2 game saves between `mc0:`, `mc1:`, and a FAT32 USB flash drive (`mass0:/PS2SAVES/`), all inside a hardware-accelerated GS interface inspired by the PlayStation 2 Browser (OSDSYS).

## Features (All 5 Stages Complete)

- **Stage 1 — Memory Card Browser & `icon.sys` Inspector**
  - Auto-detects **NTSC (640×448)** and **PAL (640×512)** with double-buffered flicker-filtered GS rendering
  - Midnight-blue cosmic gradient backdrop with drifting radial ambient glow orbs, glass cards, animated cursor bar, and toast notifications
  - Embedded 8×8 font atlas + custom DualShock 2 button & device icons
  - Parses `icon.sys` for **real game titles** (including Shift-JIS full-width ASCII) and the authentic **4-corner color gradient swatch**
  - Region badges (`PAL`, `NTSC-U`, `NTSC-J`, `SYS`), creation/modification dates, human-readable sizes, sort/filter/mark, and file viewer (`△`)
- **Stage 2 — USB Mass Storage (`mass0:`)**
  - Embedded modern BDM stack (`bdm`, `bdmfs_fatfs`, `usbd`, `usbmass_bd`)
  - Live detection, hot-plug rescan (`○`), and browsing of backups in `mass0:/PS2SAVES/`
- **Stage 3 — Backup to USB**
  - Single save, **marked batch (`□`)**, or **all saves on `mc0:`/`mc1:`** → `mass0:/PS2SAVES/`
  - Live progress bar (phase, filename, KB/MB, percentage)
  - Writes `_savemgr.meta` sidecar to preserve exact PS2 `AttrFile` bits & timestamps
- **Stage 4 — Restore from USB**
  - Restore to `mc0:` or `mc1:` with free-space check and overwrite confirmation
  - Restores original PS2 file/folder attributes & timestamps via `mcSetFileInfo`
  - Works even for plain save folders copied manually onto `mass0:/PS2SAVES/`
- **Stage 5 — Safe Move & Extras**
  - **Safe Move:** Copy → **byte-for-byte verify** → explicit user confirmation → delete original (never deletes on mismatch/error!)
  - Direct **`mc0:` ↔ `mc1:`** card-to-card copy with verify
  - Safe recursive **Delete** with confirmation (always defaults cursor to `Cancel`)
  - Clean exit back to the PlayStation 2 Browser (`rom0:OSDSYS`)

## Project Layout

| File | Purpose |
|------|---------|
| `main.c` | Complete PS2 GS UI, contextual action menu, modals, progress bar & controls |
| `gfx.h` / `gfx.c` | Self-contained GS 2D rendering engine (gradients, orbs, panels, font/icons) |
| `font8x8.h` | Embedded printable ASCII 8×8 bitmap font |
| `mc_ops.h` / `mc_ops.c` | IOP reset, IRX loader, `mc0:`/`mc1:` scanner, `icon.sys` parser, sort/filter |
| `usb_ops.h` / `usb_ops.c` | USB `mass0:` scanner, backup, restore, card copy, byte-verify, move & delete |
| `Makefile` | PS2SDK build script embedding all 10 IRX modules via `bin2c` |

## Build (Docker, `ps2dev/ps2dev`)

PowerShell:
```powershell
docker run --rm -v "${PWD}:/src" -w /src ps2dev/ps2dev sh -c "make clean && make"
```

cmd.exe:
```cmd
docker run --rm -v "%cd%:/src" -w /src ps2dev/ps2dev sh -c "make clean && make"
```

Output: `SAVEMGR.ELF` in this folder.

## Controls

| Button | Action |
|--------|--------|
| `UP` / `DOWN` | Move cursor (hold to auto-scroll) |
| `×` (Cross) | Open **Actions** menu (Backup / Restore / Move / Copy / Files / Delete) |
| `△` (Triangle) | Quick view files inside selected save |
| `□` (Square) | Mark / unmark save for batch backup |
| `○` (Circle) | Rescan `mc0:`, `mc1:`, and `mass0:` USB |
| `L1` / `R1` | Cycle filter (`ALL` / `mc0` / `mc1` / `USB`) |
| `SELECT` | Cycle sort (`NAME` / `SIZE` / `DATE` / `SLOT`) |
| `START` | Exit confirmation (return to PS2 Browser) |

## Run / Test

- **PCSX2:** `System` → `Run ELF…` → select `SAVEMGR.ELF` *(memory card browsing, `mc0:` ↔ `mc1:` copy, safe delete; USB requires real hardware)*.
- **Real PS2:** Copy `SAVEMGR.ELF` to a FAT32 USB stick and launch from **wLaunchELF / uLaunchELF** (`mass:/SAVEMGR.ELF`).
