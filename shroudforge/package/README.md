# Minimap and Weather Clock 0.5.18

An Enshrouded client mod for ShroudForge. Shows terrain, markers, waypoints, fog of war, the in-game clock and weather. Based on [elxokker’s Minimap](https://github.com/elxokker/Enshrouded-minimap), maintained by Aerox912. See [credits](CREDITS.md).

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
