texcache-convert - Unified Data & Texture Cache Converter for GTA: San Andreas (3DS)

Prepares ready-to-copy Nintendo 3DS SD card files on Windows, macOS, or Linux from:
- Verified PC US 1.0 folders -> textures.cache (~699 MiB)
- Steam / RGL / Retail 1.01/2.0 PC folders (--prepare-sd + --patches) -> /3ds/gtasa/
- PlayStation 2 DVD .iso images -> standalone /3ds/gtasa-ps2/ (~3.5 GiB + ~284 MiB cache)

Source folders and .iso files are read-only and never modified.

Easiest way (interactive mode - zero command syntax):
- Windows: Extract the entire ZIP first (right-click -> Extract All...), then
  double-click texcache-convert.exe (or drag a PC folder or PS2 .iso onto it).
  If Windows SmartScreen appears, choose More info -> Run anyway.
- macOS / Linux: Extract the archive and run ./texcache-convert in Terminal.
  On macOS, clear quarantine first if prompted:
    xattr -d com.apple.quarantine ./texcache-convert && chmod +x ./texcache-convert

Command-line examples (quote paths with spaces; no trailing \ before " on Windows):
- PC 1.0 cache:  .\texcache-convert.exe "C:\gtasa-1.0" "C:\gtasa-texcache"
- PC downgrade:  .\texcache-convert.exe --prepare-sd --patches "C:\JPD_WithPatches.zip" "C:\gtasa-steam" "C:\gtasa-3ds"
- PS2 disc ISO:  .\texcache-convert.exe "C:\gtasa-ps2.iso" "C:\gtasa-ps2"
- macOS / Linux: ./texcache-convert ~/gtasa-ps2.iso ~/gtasa-ps2

Copy to the Nintendo 3DS SD card:
- PC 1.0 cache only: copy textures.cache to sdmc:/3ds/gtasa/texcache/textures.cache
- PC --prepare-sd folder: copy its contents into sdmc:/3ds/gtasa/
- PS2 .iso output folder: copy its contents into sdmc:/3ds/gtasa-ps2/

Full guide, troubleshooting, and releases:
https://github.com/haritos90/gta-sa-3ds-texcache-convert
https://github.com/haritos90/gta-sa-3ds-texcache-convert/releases
