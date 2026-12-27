# Copilot instructions for FastFiles

- `AGENTS.md` at the repository root is the authoritative repo guide — read it before proposing changes; it documents the architecture, security invariants, build commands, and coding style. See `CODE_INDEX.md` for the target/header map and `openspec/lifecycle.json` for active vs historical OpenSpec changes.
- FastFiles is Windows-only C++20 (Win32/COM/Direct2D/NTFS, no cross-platform layer). In a plain PowerShell (`pwsh`) shell, `cmake`, `ninja`, and `cl` are not on `PATH` — prefer `.\dev.ps1` (`help`, `doctor`, `check`, `build -Preset <preset>`), which auto-discovers Visual Studio's MSVC/CMake/Ninja toolchain (or invoke CMake presets directly from a VS x64 developer shell).
- Configure presets (`CMakePresets.json`): `debug`, `debug-diagnostic` (Debug-only disposable local UI/degraded validation seam), `release-test` (optimized unsigned artifact), `release` (production-signed; fails closed without authorized pins), `analyze` (Debug + `/analyze`), and `asan` (Debug + AddressSanitizer).
- Compiler flags are strict: `/W4 /WX` (warnings are errors), `/permissive-`, `/sdl`, `/guard:cf` — new code must be warning-clean.
- Run `.\dev.ps1 test` (Tier 1 fast inner-loop suite) during iterative development loops, and `.\dev.ps1 test-smoke` (Tier 2 milestone smoke) + `.\dev.ps1 build` + `.\dev.ps1 check` for milestone sign-off.
- Three-process privileged/unprivileged architecture (service / engine / UI): read `openspec/changes/establish-architecture-foundation/design.md` before touching IPC, process boundaries, or the security model.
