# gta-sa-3ds-texcache-convert

Unified offline data and texture cache converter (`texcache-convert`) for [gta-sa-3ds](https://github.com/haritos90/gta-sa-3ds). On Windows, macOS, or Linux, it prepares ready-to-copy Nintendo 3DS SD card data from either:

- **PC installs (Retail 1.0, 1.01, 2.0, Steam, or Rockstar Games Launcher):** Builds `textures.cache` directly from a verified PC US 1.0 folder, or non-destructively downgrades Steam/RGL/Retail installs (`--prepare-sd`) and precomputes `textures.cache` into an SD-ready `gtasa/` folder.
- **PlayStation 2 DVD `.iso` images:** Converts a verified PS2 disc image (`SLUS-20946` v3.00, `SLES-52541` v2.01, or recognized retail serials) into a standalone SD-ready `gtasa-ps2/` folder with converted world archives, native SPU2 ADPCM SFX and `P2AD` audio streams, remapped localized `.gxt` texts, and precomputed `textures.cache` (`~283.5 MiB`).

> **WARNING:** On-console generation of `textures.cache` **TAKES APPROXIMATELY 8.4–14 HOURS ON HARDWARE**. Precomputing `textures.cache` on Windows, macOS, or Linux with `texcache-convert` uses the same shared encoder (`rg_etc1` at `medium` quality), produces byte-identical native ETC1/ETC1A4 payloads (`698.96 MiB` for PC 1.0; `283.49 MiB` for PS2), and finishes in minutes.

## Before you start

- **Source game data (read-only):** Supply either a PC _Grand Theft Auto: San Andreas_ installation folder (directly containing `models/`, `data/`, and `audio/`) or a PlayStation 2 DVD `.iso` image (`~4.2–4.5 GiB`). Source folders and `.iso` files are never modified. No game data is hosted in this repository.
- **Local patch archive for non-1.0 PC installs:** Downgrading Steam, Rockstar Games Launcher, or Retail 1.01/2.0 PC installs requires a local `JPD_WithPatches.zip` (or extracted patches folder) passed via `--patches` or selected in interactive mode. Desktop PC users who only want a standalone PC downgrader can continue using [gta-sa-multiplatform-downgrader](https://github.com/haritos90/gta-sa-multiplatform-downgrader).
- **Free local disk space:** Keep both the source and output on a local drive before copying to the 3DS SD card:
  - PC 1.0 `textures.cache` only: `~750 MiB` free (`698.96 MiB` output).
  - Full PC downgrade + SD folder (`--prepare-sd`): `~5.6 GiB` free.
  - Full PS2 `.iso` conversion + `textures.cache`: `~4.5 GiB` free (`~3.5 GiB` data + `~283.5 MiB` cache).
- **Terminal wizard (no GUI window):** Running `texcache-convert` with no arguments opens an interactive guided terminal wizard with auto-detected PC installs, removable 3DS SD cards, drag-and-drop paths, and a live progress bar with ETA.

## Step 1: Download and extract `texcache-convert`

Download the prebuilt archive for your operating system from [GitHub Releases](https://github.com/haritos90/gta-sa-3ds-texcache-convert/releases):

- **Windows (64-bit PC):** `texcache-convert-<version>-windows-x64.zip` — right-click the `.zip` archive and select **Extract All...** (do not run `texcache-convert.exe` from inside File Explorer's compressed folder preview). If Windows SmartScreen appears on first launch, choose **More info** then **Run anyway**.
- **macOS (Apple Silicon M1–M4):** `texcache-convert-<version>-macos-arm64.tar.gz` — extract the archive, clear quarantine if prompted (`xattr -d com.apple.quarantine ./texcache-convert`), and ensure execute permission (`chmod +x ./texcache-convert`). Intel Macs should use **Build from source** below.
- **Linux (64-bit):** `texcache-convert-<version>-linux-x64.tar.gz` — extract the archive and ensure execute permission (`chmod +x ./texcache-convert`).

<details>
<summary>Optional: Verify download checksum (SHA-256)</summary>

Download `SHA256SUMS` from the same GitHub Release into the folder containing the downloaded archive, then run the command for your operating system:

- **Windows (PowerShell):** Compare the printed hash against the matching line in `SHA256SUMS`:

```powershell
Get-FileHash .\texcache-convert-*-windows-x64.zip -Algorithm SHA256
Get-Content .\SHA256SUMS | Select-String "windows-x64"
```

- **macOS (Terminal):**

```sh
grep macos-arm64 SHA256SUMS | shasum -a 256 -c -
```

- **Linux (Terminal):**

```sh
grep linux-x64 SHA256SUMS | sha256sum -c -
```

</details>

## Step 2: Run `texcache-convert`

### Option A — Interactive wizard (recommended; no commands to type)

Interactive mode requires zero command syntax: choose a numbered detected PC folder or drag-and-drop a PC folder or PS2 `.iso` file into the terminal window and press `Enter`.

- **Windows:** Double-click `texcache-convert.exe` (or drag a PC folder or PS2 `.iso` directly onto `texcache-convert.exe`).
- **macOS / Linux:** Open Terminal in the extracted folder and run `./texcache-convert`.

### Option B — Command-line one-liners

Replace the example paths below with your actual folders or `.iso` path (keep `"..."` quotes around paths containing spaces; on Windows, avoid a trailing `\` immediately before a closing `"`):

- **PC 1.0 `textures.cache` only:**

```powershell
# Windows
.\texcache-convert.exe "C:\gtasa-1.0" "C:\gtasa-texcache"
```

```sh
# macOS / Linux
./texcache-convert ~/gtasa-1.0 ~/gtasa-texcache
```

- **PC downgrade + full SD-ready folder (Steam, RGL, or Retail 1.01/2.0):**

```powershell
# Windows
.\texcache-convert.exe --prepare-sd --patches "C:\Downloads\JPD_WithPatches.zip" "C:\Games\GTA San Andreas" "C:\gtasa-3ds"
```

```sh
# macOS / Linux
./texcache-convert --prepare-sd --patches ~/Downloads/JPD_WithPatches.zip ~/gtasa-rgl ~/gtasa-3ds
```

- **PlayStation 2 `.iso` to full SD-ready `gtasa-ps2` folder:**

```powershell
# Windows
.\texcache-convert.exe "C:\Games\gtasa-ps2.iso" "C:\gtasa-ps2"
```

```sh
# macOS / Linux
./texcache-convert ~/gtasa-ps2.iso ~/gtasa-ps2
```

## Step 3: Copy output to the 3DS SD card

In this guide, `sdmc:/` means the root of the Nintendo 3DS SD card (for example `E:\` when mounted as drive `E:` on Windows):

- **PC 1.0 `textures.cache` only:** Copy `textures.cache` (`~699 MiB`) to `sdmc:/3ds/gtasa/texcache/textures.cache` (not `cache/`).
- **PC `--prepare-sd` output folder:** Copy the contents of the output folder (`anim/`, `audio/`, `data/`, `models/`, `text/`, `stream.ini`, and `texcache/textures.cache`) into `sdmc:/3ds/gtasa/`.
- **PS2 `.iso` output folder:** Copy the contents of the output folder (`anim/`, `audio/`, `data/`, `models/`, `text/`, `stream.ini`, and `texcache/textures.cache`, `~283.5 MiB`) into `sdmc:/3ds/gtasa-ps2/`.

When both `sdmc:/3ds/gtasa/` and `sdmc:/3ds/gtasa-ps2/` are installed on the same SD card, the port displays a startup edition picker (and allows switching in **Options -> Game Edition**). Saved games are kept separate per edition.

## Additional reference

<details>
<summary>Troubleshooting</summary>

- **Unknown or damaged PS2 `.iso`:** Verify that the file is a clean, uncompressed PlayStation 2 DVD `.iso` image (not `.7z`, `.zip`, `.cso`, or `.chd`) containing a recognized retail `SYSTEM.CNF` serial.
- **Not PC 1.0 warning or missing game files:** Verify that the input path points to the game root folder directly containing `models/`, `data/`, and `audio/` (not `models/` itself and not an outer wrapper folder). For Steam, RGL, or Retail 1.01/2.0 installs, use interactive mode or `--prepare-sd --patches <JPD_WithPatches.zip>`.
- **Output folder inside the game folder or non-empty PS2 output:** Choose a new, separate output folder outside the source game directory.
- **Windows SmartScreen ("Windows protected your PC"):** Select **More info**, then **Run anyway**, after extracting the `.zip` via **Extract All...**.
- **macOS Gatekeeper ("cannot be opened" or "unidentified developer"):** Run `xattr -d com.apple.quarantine ./texcache-convert` and `chmod +x ./texcache-convert`.
- **Windows Command Prompt appears stuck mid-conversion:** On older console hosts with QuickEdit mode (title bar starts with `Select`), press `Enter` or `Esc` to resume.

</details>

<details>
<summary>Advanced command-line flags</summary>

- `-j N`, `--jobs N`: set worker thread count (default: all host CPU cores).
- `-i`, `--interactive`: open the guided interactive wizard.
- `--prepare-sd`: copy or downgrade a PC install non-destructively into `OUT_DIR` and generate `OUT_DIR/texcache/textures.cache`.
- `--patches PATH`: local `JPD_WithPatches.zip` archive or extracted patches folder for PC downgrading.
- `--no-texcache`: skip ETC1 `textures.cache` generation during PS2 `.iso` conversion or `--prepare-sd`.
- `--rebuild`: ignore an existing `textures.cache` and reconvert every entry from scratch.
- `--verify`: re-encode every committed entry in an existing `textures.cache` and compare byte-for-byte.
- `--plan`: inspect what on-console generation would convert (read-only).
- `--dump`: decode one entry's source and native mip levels to PNG files.
- `--only PATH`: convert only the named source archive or TXD (repeatable).
- `--no-progress`: disable the live progress bar.
- `-v`, `--verbose`: print detailed per-entry diagnostics.
- `--encoder SETTING`: select the ETC1 setting (`medium` default matches console; `low`, `fast-worst`, `fast-none`, `fast-all`).

</details>

<details>
<summary>Build from source (Windows, macOS, Linux)</summary>

Build from source on Intel Macs or from a local clone. Requires CMake (`>= 3.16`) and a C++17 compiler (Visual Studio Desktop C++ on Windows, Xcode Command Line Tools on macOS, GCC/Clang on Linux):

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
```

</details>

## Core Sync

The shared ETC1/ETC1A4 encoder and cache container sources under `core/texcache/` and `core/rg_etc1/` are copied verbatim from [haritos90/gta-sa-3ds](https://github.com/haritos90/gta-sa-3ds) (`port/3ds/texcache/` and `thirdparty/rg_etc1/`) so host conversions remain byte-identical with on-console generation. The upstream commit SHA and SHA-256 digests of all 10 files are recorded in `core/UPSTREAM_SYNC`.

```sh
bash scripts/sync-core.sh --check
bash scripts/sync-core.sh --check /path/to/gta-sa-3ds
bash scripts/sync-core.sh --sync /path/to/gta-sa-3ds
```

## License

Released under the [GNU General Public License v3.0](LICENSE). Vendored `rg_etc1` (`core/rg_etc1/`) is licensed under the zlib license; see [core/rg_etc1/VENDOR.md](core/rg_etc1/VENDOR.md).
