# DashReplay

Zero-overhead background completion recorder + determinism verifier + offline high-quality video exporter for Geometry Dash (macOS Apple Silicon & Geode v6).

## Features
- **Silent Zero-Overhead Recording**: Automatically records your inputs (including CBF sub-step fractions), Random Trigger branch outcomes + RNG seed, and physics anchor checkpoints on every attempt, auto-saving your last legitimate completion per level.
- **Pre-Run Determinism Scanner**: Scans level objects for Random / Advanced Random / Sequence triggers, Dual/2P modes, and dynamic collision blocks before you start.
- **Dry-Run Verification**: Test your last Practice or Normal attempt in fast-forward without rendering video to verify exact coordinate drift (`0.000 px`).
- **One-Click Offline Video Export**: Export your last completion directly from the Level Info page or Level Complete popup via OpenGL FBO + FMOD DSP + `eclipse.ffmpeg-api` with Desync Guard.
