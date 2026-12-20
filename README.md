# Kibo Tracing (奇波家族追踪)

Third-party [Cabbird](https://github.com/CabbirdAP/Cabbird) plugin for *Azur Promilia* (`ap`).

## Features

- **Multi-family native tracking**: Select one or more Kibo families simultaneously and track **all of their growth stages** using the game's native tracking markers (3D world screen guides, minimap, and big map), with balanced distance-prioritized allocation across tracked families.
- **Search & element filtering**: Filter Kibo families by name/stage keyword search and element type (`TDElementType`).
- **Final-stage pixel art view**: Displays each Kibo family's final-stage pixel sprite in the browse/search list while annotating the remaining growth stages and world spawns by count.
- **Nearby scan marking**: Optional toggle that automatically marks nearby catchable Kibos whenever you use the in-game Scan skill.
- **Field boss cutscene auto-skip**: Optional toggle that automatically skips open-world field boss battle-start cutscenes without interfering with normal story quests or NPC dialogs.

## Build (GitHub Actions)

This repository builds automatically on Windows x64 via `.github/workflows/plugin.yml` against the published Cabbird SDK (`v1.6.0`). Tagging a release (`v1.1.0`, matching `plugins/KiboTracing/manifest.json`) publishes both the validated plugin zip and `pluginmaster.json`.

## License

AGPL-3.0-only
