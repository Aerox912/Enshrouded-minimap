# Minimap and Weather Clock 0.5.18

An Enshrouded client mod for ShroudForge. Shows terrain, markers, waypoints, fog of war, the in-game clock and weather. Based on [elxokker’s Minimap](https://github.com/elxokker/Enshrouded-minimap), maintained by Aerox912. See [credits](shroudforge/package/CREDITS.md).

## Requirements

Use the Windows x64 ShroudForge 1.9.0 integration with native lifecycle, map v1 and programmable overlay v3. Full map data requires a compatible game profile and the host startup and HUD fixes. A version number alone does not establish support. With an unavailable map service, the short camera fallback can display terrain without providing live markers. Display-only frames cannot activate hotkeys.

## Setup

With the game closed, extract the ZIP into the active ShroudForge client profile. This places the complete `minimap_mod` folder under its `mods` directory. Keep your existing `extended.mod.json` when upgrading. Enable Minimap and remove any competing minimap from the active profile before launching.

| Default key | Action |
| --- | --- |
| F10 | Show or hide the widget |
| F9 / F11 | Decrease or increase its size |
| Minus / equals | Zoom out or in |

To show just the clock, turn off **Show map** and **Show weather** and leave **Show clock** enabled. Configure position, orientation, marker visibility and controls in the mod settings.

## Build the ZIP

On Windows x64, install Visual Studio 2022 with the C++ desktop tools, CMake 3.25 or newer and PowerShell. All Minimap assets are tracked here. No game installation is needed for the build.

Use a ShroudForge source checkout with its submodules initialized. The [tested revision](https://github.com/Aerox912/shroudforge/commit/96b9f7fb1f36caf4569419ce75487c62dcc23419) includes the map startup and HUD fixes from [PR #116](https://github.com/bonsaibauer/shroudforge/pull/116). From this repository in PowerShell, adjust the paths to your checkout.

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
