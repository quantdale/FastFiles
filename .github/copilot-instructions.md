# Copilot instructions for FastFiles

- Read `AGENTS.md` at the repository root — it is the authoritative guide covering the **Product First, Engineering Second** philosophy, architecture, security invariants, build/test presets, and coding style.
- Windows-only C++20 (Win32/COM/Direct2D/NTFS). Build from a Visual Studio developer environment with CMake presets (`debug`, `debug-diagnostic`, `release-test`, `release`, `analyze`, `asan`). Strict `/W4 /WX /permissive- /sdl /guard:cf`.
- Plain C++ CTest executables (`test name == target name`); never rebuild `D:\Documents\tryPython\FastFiles\build\debug` in the canonical checkout.
- Read `openspec/changes/establish-architecture-foundation/design.md` before changing IPC, process boundaries, or the security model.
