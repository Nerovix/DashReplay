# DashReplay

面向 **Geometry Dash 2.2091 (Geode v6 · macOS Apple Silicon)** 的**无感自动通关回放记录 + 确定性校验 + 离线高清视频导出**模组。

游玩时可以放心地开启 macOS「游戏模式（Game Mode）」与 CBF，全程不跑任何录屏软件（零性能开销）；通关后在关卡页或结算界面一键离线逐帧渲染，导出 **0 掉帧、0 音频断层、无刘海黑边** 的高清视频。

## 核心特性

1. **无感后台自动记录**：每次尝试自动在内存中记录按键（支持 **CBF 子帧时间片 `subFrac`**）、锁定 **`GameToolbox::fast_srand` 随机种子**、记录每次 **`RandTriggerGameObject::getRandomGroupID()`** 实际抽中的分支、以及轻量物理状态锚点；Normal Mode 通关自动保存为该关卡的「最后一次通关记录」。
2. **三重防翻车保障**：
   - **静态体检徽章**：关卡详情页按钮显示 `SAFE / CHECK / RISKY` 状态，点击弹出完整触发器扫描报告（Random / Advanced Random / Sequence / Dual / 2P / Collision / Area）。
   - **开打前 Dry-Run 极速校验**：游玩 ≥ 8% 后即可在关卡页点击「Dry-Run Verify」，不编码视频直接 4x 高速回放并报告精确最大坐标偏差（px）与随机分支命中数。
   - **导出时 Desync Guard（仅用于离线导出已合法通关录像）**：若浮点微误差超过 `0.5 px`，自动纠偏回真实通关物理锚点，防止渲染到半路意外死亡，并在导出完成弹窗里如实报告纠偏次数。
3. **一键离线视频渲染**：在 `LevelInfoLayer`（关卡详情页）与 `EndLevelLayer`（通关结算页）提供一键导出按钮，通过离屏 OpenGL FBO + FMOD DSP 无损同步音轨 + `eclipse.ffmpeg-api` 导出高质量 `.mp4`（默认 `2560×1440 @ 60fps 35Mbps`，可在 Geode 模组设置中自由改为 3K / 1080p / 120fps）。

## 依赖模组

- `geode.node-ids` (>= 1.24.0)
- `eclipse.ffmpeg-api` (>= 2.0.0)

## macOS 编译与安装

```bash
export GEODE_SDK="$HOME/geode-sdk"
cmake -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

编译产物 `build/nerovix.dashreplay.geode` 可直接复制到 `Geometry Dash.app/Contents/geode/mods/`。
