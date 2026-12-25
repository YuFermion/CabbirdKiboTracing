# Kibo Tracing (奇波家族追踪)

Third-party [Cabbird](https://github.com/CabbirdAP/Cabbird) plugin for *Azur Promilia* (`ap`).

## 功能

- **多家族原生追踪**：可同时选择一个或多个 Kibo 家族，并使用游戏原生的追踪标记（3D 世界屏幕指引、小地图和大 地图）追踪**它们的全部成长阶段**，同时在已追踪的家族之间按距离优先进行均衡分配。
- **搜索与元素筛选**：可按名称/阶段关键词搜索，并按元素类型（`TDElementType`）筛选 Kibo 家族。
- **最终阶段像素图视图**：在浏览/搜索列表中显示每个 Kibo 家族的最终阶段像素精灵图，同时按数量标注其余成长阶段和世界生成点。
- **附近扫描标记**：可选开关，使用游戏内扫描技能时自动标记附近可捕捉的 Kibo。
- **野外首领过场动画自动跳过**：可选开关，自动跳过开放世界野外首领战斗开始时的过场动画，且不会干扰正常的故事任务或 NPC 对话。

## Build (GitHub Actions)

This repository builds automatically on Windows x64 via `.github/workflows/plugin.yml` against the published Cabbird SDK (`v1.6.0`). Tagging a release (`v1.1.0`, matching `plugins/KiboTracing/manifest.json`) publishes both the validated plugin zip and `pluginmaster.json`.

## License

AGPL-3.0-only
