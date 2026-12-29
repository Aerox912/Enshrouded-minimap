# ESM Minimap and Weather Clock 0.5.18

An Enshrouded client mod for ShroudForge. Shows terrain, markers, waypoints, fog of war, the in-game clock and weather. Based on [elxokker’s Minimap](https://github.com/elxokker/Enshrouded-minimap), maintained by Aerox912. See [credits](shroudforge/package/CREDITS.md).

## Requirements

Use the Windows x64 ShroudForge 1.9.0 integration with native lifecycle, map v1 and programmable overlay v3. Full map data requires a compatible game profile and the host startup and HUD fixes. A version number alone does not establish support. With an unavailable map service, the short camera fallback can display terrain without providing live markers. Display-only frames cannot activate hotkeys.

## Setup

With the game closed, place the complete `minimap_mod` folder under the active ShroudForge client profile’s `mods` directory. Keep your existing `extended.mod.json` when upgrading. Enable ESM Minimap and remove any competing minimap from the active profile before launching.

| Default key | Action |
| --- | --- |
| F10 | Show or hide the widget |
| F9 / F11 | Decrease or increase its size |
| Minus / equals | Zoom out or in |

To show just the clock, turn off **Show map** and **Show weather** and leave **Show clock** enabled. Configure position, orientation, marker visibility and controls in the mod settings.

## Build from source

Use Visual Studio 2022 with the C++ x64 tools and CMake 3.25 or newer. Point `SF` to a [ShroudForge checkout at 45110729](https://github.com/bonsaibauer/shroudforge/commit/451107295a01c0a0a7965a62dbc92c8778844729) with submodules initialized. This is the SDK revision used for the offline build.

The reference client also defers loading map packages until after game image inspection and separates display visibility from permission to consume gameplay input. Those host changes are separate from the SDK revision below. Without them the widget can be missing or show only terrain.

From the repository root in PowerShell, using your own local paths

```powershell
cmake -S shroudforge -B build/sf -G "Visual Studio 17 2022" -A x64 -DSF=C:/src/shroudforge
cmake --build build/sf --config Release
```

The installable folder is `build/sf/mods/minimap_mod`. Use the full folder.

## Verification

For the offline tests, build ShroudForge’s native Release targets first. Set `SF_BUILD` to its native build directory if it differs from `<SF>/build/native-runtime`.

```powershell
cmake -S shroudforge -B build/sf -DBUILD_TESTING=ON
cmake --build build/sf --config Release
ctest --test-dir build/sf -C Release --output-on-failure
```

The four offline tests load the built DLL with the ShroudForge registry and simulated session inputs. They cover normal rendering, unavailable map data and input isolation. They do not start Enshrouded.

[Earlier Minimap builds](README-legacy.md) use the old loader and packaging scripts. The source for this version lives in [shroudforge/](shroudforge/).
