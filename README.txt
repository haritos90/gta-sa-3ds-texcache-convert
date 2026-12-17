texcache-convert - Offline Texture Cache Converter for GTA: San Andreas (New 3DS)

Converts a verified PC US 1.0 GTA: San Andreas folder into textures.cache (~699 MiB)
in 1-15 minutes on a computer instead of 8.4-14 hours on the console (~750 MiB free).

Easiest way (interactive mode - zero command syntax):
- Windows: Extract the entire ZIP first (right-click -> Extract All...), then
  double-click texcache-convert.exe (or drag the PC 1.0 game folder onto it).
  If Windows SmartScreen appears, choose More info -> Run anyway.
- macOS / Linux: Extract the archive and run ./texcache-convert in Terminal.
  On macOS, clear quarantine first if prompted:
    xattr -d com.apple.quarantine ./texcache-convert && chmod +x ./texcache-convert

Interactive mode auto-detects GTA: San Andreas installs and 3DS SD cards, verifies
PC 1.0 files, lets you pick a numbered folder or drag-and-drop a folder and press
Enter, and displays a live progress bar with ETA.

Which folder is the game folder:
- Pick the downgraded PC 1.0 folder directly containing models/, data/, and audio/
  (not models/ itself and not an outer wrapper folder).

Command-line examples (do not type < > brackets; quote paths with spaces; avoid a
trailing \ before " on Windows; or drag folders into the terminal window):
- Windows:       .\texcache-convert.exe "C:\gtasa-1.0" "C:\gtasa-texcache"
- macOS / Linux: ./texcache-convert ~/gtasa-1.0 ~/gtasa-texcache
The output folder is created automatically and must be outside the game folder.

Copy to the Nintendo 3DS SD card:
- Confirm the file is named textures.cache (~699 MiB, not textures.cache.tmp).
- Copy it to 3ds/gtasa/texcache/textures.cache on the root of the 3DS SD card
  (for example E:\3ds\gtasa\texcache\textures.cache on Windows; not 3ds/gtasa/cache/).

Full guide, troubleshooting, and releases:
https://github.com/haritos90/gta-sa-3ds-texcache-convert
https://github.com/haritos90/gta-sa-3ds-texcache-convert/releases
