# gta-sa-3ds-texcache-convert

Offline texture cache converter (`texcache-convert`) for [gta-sa-3ds](https://github.com/haritos90/gta-sa-3ds). It converts a verified PC US 1.0 copy of _Grand Theft Auto: San Andreas_ into `textures.cache` on Windows, macOS, or Linux before copying the file to the New Nintendo 3DS SD card.

> **WARNING:** On-console generation of `textures.cache` **TAKES APPROXIMATELY 8.4–14 HOURS ON HARDWARE**. Precomputing `textures.cache` on Windows, macOS, or Linux with `texcache-convert` uses the same shared encoder (`rg_etc1` at `medium` quality), produces byte-identical native ETC1/ETC1A4 texture payloads (`3,654` texture dictionaries / `32,431` textures, `698.96 MiB`), and finishes in minutes.

## Before you start

- **Clean PC US 1.0 game folder:** Requires a verified clean **PC US 1.0** installation — specifically the game root folder directly containing `models/`, `data/`, and `audio/` (do not pick `models/` itself or an outer wrapper folder). Downgrade Rockstar Games Launcher or Steam installs first with [gtasa-open-downgrader](https://github.com/xxanqw/gtasa-open-downgrader) (GUI) or [gta-sa-multiplatform-downgrader](https://github.com/haritos90/gta-sa-multiplatform-downgrader) (CLI). No game data is hosted in this repository.
- **Time and local storage:** Runs in roughly **1–15 minutes** depending on CPU cores (`100%` CPU usage during conversion is expected). Keep both the game folder and the output folder on a local drive rather than converting directly onto the 3DS SD card.
- **Free disk space:** Needs about **750 MiB** of free space on the computer (`textures.cache` is `~699 MiB`).
- **Terminal wizard (no GUI window):** `texcache-convert` is a command-line tool with a built-in interactive guided terminal wizard that shows auto-detected folder suggestions, PC 1.0 status checks, and a live progress bar with ETA.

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

Interactive mode requires zero command syntax: choose a numbered detected folder or drag-and-drop a folder from File Explorer or Finder into the terminal window and press `Enter`.

- **Windows:** Double-click `texcache-convert.exe` (or drag the downgraded PC 1.0 game folder — the folder directly containing `models/`, `data/`, and `audio/` — directly onto `texcache-convert.exe`). The tool scans the Windows Registry (Steam, Rockstar Games Launcher, and retail installs), common folders, and removable 3DS SD cards, displays numbered folder suggestions with PC 1.0 hash verification badges, accepts numbered picks or drag-and-drop paths, and shows a live progress bar with ETA.
- **macOS / Linux:** Open Terminal in the extracted folder and run `./texcache-convert` for the same guided prompts, auto-detected folder suggestions, PC 1.0 hash verification, drag-and-drop path input, and live progress bar with ETA.

### Option B — Command-line one-liner

Pass two folder paths: first the downgraded PC 1.0 game folder (directly containing `models/`, `data/`, and `audio/`), then a separate output folder. The output folder is created automatically and **must be outside the game folder** (never place the output folder inside the game folder). Replace the concrete example paths below with your actual folders without typing `< >` angle brackets; keep `"..."` quotes around any path containing spaces (on Windows, avoid a trailing `\` immediately before the closing `"`, such as `"C:\Games\GTA SA"` rather than `"C:\Games\GTA SA\"`; on macOS and Linux, use a full path such as `"/Users/name/GTA San Andreas"` when quoting because `~` does not expand inside quotes), or drag a folder from File Explorer or Finder directly into the terminal window instead of typing its path.

- **Windows (Command Prompt or PowerShell):**

```powershell
.\texcache-convert.exe "C:\gtasa-1.0" "C:\gtasa-texcache"
```

- **macOS / Linux:**

```sh
./texcache-convert ~/gtasa-1.0 ~/gtasa-texcache
```

### What to expect while running

`texcache-convert` reads the PC 1.0 game folder in read-only mode and runs in three stages:

1. **Scanning:** Indexes the texture archives under `models/` and `data/` without modifying any game files.
2. **Converting:** Encodes all textures across host CPU cores using the console `medium` (`rg_etc1`) setting while updating a live progress bar with ETA.
3. **Finalizing:** Writes output to `textures.cache.tmp` during conversion and renames it to `textures.cache` only upon completion. Cancelling with `Ctrl+C` removes the incomplete `textures.cache.tmp` file cleanly.

## Step 3: Copy `textures.cache` to the 3DS SD card

In this guide, `sdmc:/` means the root of the Nintendo 3DS SD card (for example `E:\3ds\gtasa\texcache\textures.cache` when the SD card mounts as drive `E:` on Windows).

1. Confirm the output folder contains `textures.cache` (not `textures.cache.tmp`) and that its size is approximately `699 MiB` (`698.96 MiB`).
2. Create `sdmc:/3ds/gtasa/texcache/` on the SD card if it does not already exist.
3. Copy `textures.cache` into `sdmc:/3ds/gtasa/texcache/textures.cache`. Do not place `textures.cache` inside `sdmc:/3ds/gtasa/cache/` — the `cache/` directory is reserved for runtime caches (`collision.cache`, `geometry.cache`, and `player/<hash>.cache`).
4. Launch the installed title on the New Nintendo 3DS and verify that it skips on-console texture conversion and proceeds directly to loading the main menu.

## Additional reference

<details>
<summary>Troubleshooting</summary>

- **Not PC 1.0 warning or missing game files:** Verify that the input path points to the game root folder directly containing `models/`, `data/`, and `audio/` (not `models/` itself and not an outer wrapper folder). If the PC 1.0 check reports mismatched files, downgrade the installation to clean PC US 1.0 first.
- **Output folder inside the game folder:** `texcache-convert` refuses to write output inside the game directory. Choose a separate output folder such as `C:\gtasa-texcache` on Windows or `~/gtasa-texcache` on macOS/Linux.
- **Windows SmartScreen ("Windows protected your PC"):** Select **More info**, then **Run anyway**. Also ensure the `.zip` archive was extracted via **Extract All...** before launching `texcache-convert.exe`.
- **macOS Gatekeeper ("cannot be opened" or "unidentified developer"):** Run `xattr -d com.apple.quarantine ./texcache-convert` and `chmod +x ./texcache-convert` in Terminal inside the extracted folder.
- **Windows Command Prompt appears stuck mid-conversion:** On older Windows console hosts where QuickEdit mode pauses output when clicking inside the window (the title bar begins with `Select`), press `Enter` or `Esc` to resume output.
- **Low disk space error:** Free at least `750 MiB` on the local drive holding the output folder before starting conversion, and generate `textures.cache` on the computer's local drive before copying it to the SD card.

</details>

<details>
<summary>Advanced command-line flags</summary>

- `-j N`, `--jobs N`: set the number of worker threads (default: every host CPU core).
- `-i`, `--interactive`: open the guided interactive prompts even when command-line options are supplied.
- `--rebuild`: ignore an existing completed `textures.cache` in the output folder and reconvert every entry from scratch.
- `--verify`: optional and slow; re-encodes every committed entry in an existing `textures.cache` at its recorded encoder setting and compares it byte-for-byte against the file:
  - Windows (PowerShell or Command Prompt): `.\texcache-convert.exe --verify "C:\gtasa-1.0" "C:\gtasa-texcache\textures.cache"`
  - macOS / Linux: `./texcache-convert --verify ~/gtasa-1.0 ~/gtasa-texcache/textures.cache`
- `--no-progress`: disable the live progress bar (useful when redirecting output to a log file or non-interactive terminal).
- `-v`, `--verbose`: print detailed per-archive progress lines.
- `--encoder SETTING`: developer and benchmarking option only; selects the ETC1 encoder setting (`medium` is the default and matches on-console conversion; `low`, `fast-worst`, `fast-none`, and `fast-all` are also accepted).

</details>

<details>
<summary>Build from source (Windows, macOS, Linux)</summary>

Build from source on Intel Macs or when compiling from a local clone. Run the commands for your operating system from the root of this repository. The output folder is created automatically and must be outside the game folder; replace the example paths with your actual folders without `< >` brackets, keep `"..."` quotes around paths containing spaces (with no trailing `\` before `"` on Windows), or omit both paths to launch interactive mode.

### Windows (PC)

Requires Visual Studio with the **Desktop development with C++** workload and CMake (`>= 3.16`). Run in PowerShell:

```powershell
cmake -S . -B build
cmake --build build --config Release
.\build\Release\texcache-convert.exe "C:\gtasa-1.0" "C:\gtasa-texcache"
```

### macOS

Requires Xcode Command Line Tools and CMake (`>= 3.16`):

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j$(sysctl -n hw.ncpu)
ctest --test-dir build --output-on-failure
./build/texcache-convert ~/gtasa-1.0 ~/gtasa-texcache
```

### Linux

Requires GCC or Clang and CMake (`>= 3.16`):

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j$(nproc)
ctest --test-dir build --output-on-failure
./build/texcache-convert ~/gtasa-1.0 ~/gtasa-texcache
```

</details>

## Core Sync

The shared ETC1/ETC1A4 encoder and cache container sources under `core/texcache/` and `core/rg_etc1/` are copied verbatim from [haritos90/gta-sa-3ds](https://github.com/haritos90/gta-sa-3ds) (`port/3ds/texcache/` and `thirdparty/rg_etc1/`) so host conversions remain byte-identical with on-console generation. The upstream commit SHA and SHA-256 digests of all 10 files are recorded in `core/UPSTREAM_SYNC`.

- Verify local `core/` files against `core/UPSTREAM_SYNC`:

```sh
bash scripts/sync-core.sh --check
```

- Verify local `core/` files against both `core/UPSTREAM_SYNC` and a local `gta-sa-3ds` checkout:

```sh
bash scripts/sync-core.sh --check /path/to/gta-sa-3ds
```

- Synchronize `core/` and regenerate `core/UPSTREAM_SYNC` from a local `gta-sa-3ds` checkout:

```sh
bash scripts/sync-core.sh --sync /path/to/gta-sa-3ds
```

## License

Released under the [GNU General Public License v3.0](LICENSE). Vendored `rg_etc1` (`core/rg_etc1/`) is licensed under the zlib license; see [core/rg_etc1/VENDOR.md](core/rg_etc1/VENDOR.md).
