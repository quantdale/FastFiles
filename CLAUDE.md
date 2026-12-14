# CLAUDE.md

**`AGENTS.md` is the authoritative repository guide** — read it before working here. It defines the **Product First, Engineering Second** philosophy, architecture, security invariants, build/test commands, and UIA conventions.

## Quick start

- **Workspace rule:** Work in an isolated git worktree under `D:\Documents\tryPython\_AgentWorktrees\FastFiles\<slug>`. Never rebuild or replace `D:\Documents\tryPython\FastFiles\build\debug` (a logon scheduled task runs it).
- **Build & run locally** (Visual Studio developer PowerShell; Windows-only C++20):
  ```powershell
  cmake --preset debug-diagnostic && cmake --build --preset debug-diagnostic
  .\build\debug-diagnostic\src\ui\FastFiles.exe
  ```
  Use `debug-diagnostic` for local runs (`debug` fails closed on placeholder Authenticode pins; degraded mode is the active path).
- **Test:** `cmake --preset debug && cmake --build --preset debug && ctest --preset debug` (or `ctest --test-dir build/debug -R <target> --output-on-failure`).
- **Strict flags:** `/W4 /WX` (warnings are errors).
- **Security boundary:** `FastFilesIndexSvc` runs under LocalSystem as a constrained privileged broker. Read `openspec/changes/establish-architecture-foundation/design.md` before touching IPC, process boundaries, or security invariants.
- **Tracked specs:** `openspec/lifecycle.json` is the current-work authority for existing OpenSpec changes (use OpenSpec for formal hardening/spec-tracked work, not as upfront ceremony for rapid product exploration).
