# Minimap and Weather Clock 0.5.18

[**Download Minimap 0.5.18 for Windows x64 (.zip)**](https://github.com/Aerox912/Enshrouded-minimap/releases/download/v0.5.18/Enshrouded-Minimap-0.5.18-ShroudForge.zip) · [Latest release](https://github.com/Aerox912/Enshrouded-minimap/releases/latest)

An Enshrouded client mod for ShroudForge. Shows terrain, markers, waypoints, fog of war, the in-game clock and weather. Based on [elxokker’s Minimap](https://github.com/elxokker/Enshrouded-minimap), maintained by Aerox912. See [credits](shroudforge/package/CREDITS.md).

## Requirements

**ShroudForge 1.9.0 for Windows x64** with the map and HUD fixes from [PR #116](https://github.com/bonsaibauer/shroudforge/pull/116) is required. Minimap uses the native plugin lifecycle, map v1 and programmable overlay v3. Without the map service, you may see terrain without live markers.

[**Download the ShroudForge 1.9.0-dev.52821649307 client ZIP**](https://github.com/bonsaibauer/shroudforge/releases/download/v1.9.0-dev.52821649307/client-shroudforge-1.9.0-52821649307.zip). This [official development build](https://github.com/bonsaibauer/shroudforge/releases/tag/v1.9.0-dev.52821649307) includes the fixes. Minimap passed offline tests against [ShroudForge 1.9.0 revision `96b9f7fb`](https://github.com/Aerox912/shroudforge/commit/96b9f7fb1f36caf4569419ce75487c62dcc23419). The linked development build has not been tested in-game with this ZIP.

## Install

1. Close Enshrouded. If you need ShroudForge, extract its client ZIP into the game folder so `dinput8.dll` and the `shroudforge` folder sit beside `enshrouded.exe`.
2. Open the **Minimap ZIP** and copy the entire `minimap_mod` folder from inside `mods` into your active profile’s mods folder. If you’re upgrading, skip overwriting `extended.mod.json` to keep your settings.
   - **Default profile** uses `<game>/mods/` unless you configured a different folder.
   - **Named profiles** use `<game>/shroudforge/client-profiles/<profile-id>/mods/`.
3. Check that the manifest is at `mods/minimap_mod/mod.json`. Enable **Minimap** in ShroudForge, disable competing minimaps, apply the profile and start the game.

## Controls

| Default key | Action |
| --- | --- |
| F10 | Show or hide the widget |
| F9 / F11 | Decrease or increase its size |
| Minus / equals | Zoom out or in |

To show just the clock, turn off **Show map** and **Show weather** and leave **Show clock** enabled. Configure position, orientation, marker visibility and controls in the mod settings.

## Build the ZIP

On Windows x64, install Visual Studio 2022 with the C++ desktop tools, CMake 3.25 or newer and PowerShell. All Minimap assets are tracked here. No game installation is needed for the build.

Check out [ShroudForge revision `96b9f7fb`](https://github.com/Aerox912/shroudforge/commit/96b9f7fb1f36caf4569419ce75487c62dcc23419) and initialize its submodules. From this repository in PowerShell, adjust the paths to your checkout.

```powershell
.\build-shroudforge.ps1 -ShroudForge C:\src\shroudforge
```

The script writes `build/Enshrouded-Minimap-0.5.18-ShroudForge.zip` and prints its SHA-256. Use `-OutputDirectory` for another destination. Existing archives are preserved. The older `build-release.ps1` and `package-release.ps1` scripts build the legacy mod.

## Offline verification

To test the DLL before packaging, supply the directory containing ShroudForge’s built native Release targets.

```powershell
.\build-shroudforge.ps1 -ShroudForge C:\src\shroudforge -ShroudForgeBuild C:\src\shroudforge\build\native-runtime -OutputDirectory build\tested
```

The four tests exercise drawing, unavailable map data and input isolation against simulated session data. A failed test stops packaging. They do not start Enshrouded.
