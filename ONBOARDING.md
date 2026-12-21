# Fresh-machine onboarding

This is the canonical bootstrap entry point for a new workstation or a fresh coding-agent environment. Complete this document before implementation work. The objective is a reproducible machine that can build, test, inspect, and operate this repository without rediscovering tooling mid-campaign.

## 1. Preflight rule

1. Clone the repository and enter its root.
2. Confirm the intended repository/branch and fetch current `origin/main`.
3. Read the repository control-plane documents before changing code: `AGENTS.md`, `README.md`, `CODE_INDEX.md`, and `openspec/lifecycle.json`.
4. Install/verify the machine prerequisites below.
5. Enable the committed agent integrations and repository-local skills.
6. Restore dependencies from lockfiles/pins; do not casually upgrade them during bootstrap.
7. Run the baseline validation commands.
8. Only then begin a development campaign. If a prerequisite cannot be satisfied, record it as an environment blocker rather than weakening a gate.

Credentials, API keys, signing material, account logins, licensed models/assets, and other secrets are machine/user responsibilities. Never commit them.

## 2. Supported host and prerequisites

**Primary host:** Windows 10 1809+ / Windows 11; native C++20/Win32 application.

**Required machine tools**
- Git
- Visual Studio 2022+ Build Tools/IDE with the **Desktop development with C++** workload (MSVC C++20, Windows SDK, CMake tools for Windows, and Ninja)
- PowerShell 7+ (`pwsh`) — required by `.\dev.ps1`, the verification harness, and pwsh-gated CTest suites
- Node.js/npm for repository-local MCP/OpenSpec tooling
- Python for the committed fetch MCP

**Task-dependent / optional tools**
- `clangd` on `PATH` (optional if using Visual Studio or another C++ IDE)
- Windows service/elevation capability for privileged-index integration tests
- signing material only for real production release qualification


## 3. Agent setup

- Load repository instructions before acting. Prefer committed repository state over chat history.
- Repository-local skills: `.agents/skills/` (`goal` and `openspec-*`).
- Agent adapter/config directories present in this repository should be discovered and used in-place; do not duplicate them globally unless the harness cannot load repository-local configuration.
- Relevant committed agent surfaces: `AGENTS.md`, `.agents/rules/`, `.agents/skills/`, `.github/copilot-instructions.md`.
- MCP policy: Use committed `.mcp.json`: Playwright MCP, Context7, GitHub MCP (`GITHUB_PERSONAL_ACCESS_TOKEN` from environment only), and Python `mcp_server_fetch`. Do not commit PATs or broaden MCP authority.
- Keep MCP/plugin authority narrow. Documentation/diagnostic MCPs are not permission to change architecture, bypass tests, or publish.
- Authentication for GitHub and coding-agent CLIs is configured separately on the machine. Never write tokens into tracked files.

## 4. Bootstrap

In a plain PowerShell (`pwsh`) shell, `cmake`, `ctest`, `ninja`, and `cl` are **not** on `PATH`. Lead with `.\dev.ps1`, which auto-discovers Visual Studio's MSVC/CMake/Ninja/CTest toolchain via `vswhere` (`FASTFILES_NINJA_EXE` is honored by `verify/core/Toolchain.psm1` when set), or enter a Visual Studio x64 Developer PowerShell first:

```powershell
.\dev.ps1 help                                # command reference (no VS init)
.\dev.ps1 doctor                              # verify VS/MSVC, Windows SDK, CMake, Ninja, CTest, pwsh, git & core.hooksPath
.\dev.ps1 check                               # fast standalone policy & doc-drift checks (~2-3s, no VS init)
.\dev.ps1 build                               # configure (if needed) and build Debug (build/debug)
.\dev.ps1 test-fast -Target ffprotocol_tests  # build & run one focused C++ test target
.\dev.ps1 test -Preset debug                  # build + full parallel CTest
```

Inside a loaded Visual Studio x64 Developer PowerShell, direct `cmake --preset debug` / `cmake --build --preset debug` / `ctest --preset debug` commands also work.

FastFiles has privileged/unprivileged process boundaries. Never bypass the service/engine/UI architecture or release signature checks just to make a new machine convenient.

To run the desktop application locally (no admin, no service, no certificate):

```powershell
.\dev.ps1 run                                 # configures & builds debug-diagnostic, launches build\debug-diagnostic\src\ui\FastFiles.exe
.\dev.ps1 stop                                # stops only repository-built FastFiles processes
```

Use `debug-diagnostic` for local runs: a plain `debug` UI fails closed when launching its unsigned engine while the Authenticode pins remain placeholders. `README.md` ("Building", "Running FastFiles") is the detailed build/run/troubleshooting guide.


## 5. Editor/LSP baseline

All CMake presets inherit `base` with `CMAKE_EXPORT_COMPILE_COMMANDS=ON`, generating `build/<preset>/compile_commands.json` automatically for `.clangd` (configured for `build/debug`). Prefer Visual Studio's C++ language service or `clangd` configured against those compile commands (`clangd` on `PATH` is optional if using Visual Studio or another C++ IDE). CMake diagnostics and MSVC `/W4 /WX` are authoritative; keep Windows SDK symbols available.

The editor is optional; diagnostics/type information before editing non-trivial code are strongly recommended.

## 6. Baseline verification

```powershell
.\dev.ps1 check                               # fast standalone source-marker, diagnostic-policy & doc-drift checks
.\dev.ps1 test -Preset debug                  # build + full parallel Debug CTest suite (-j default up to 8)
.\dev.ps1 test-fast -Filter '^ffdoc_drift_tests$' # CTest-only PowerShell check without C++ rebuild
# Use release-test for optimized unsigned regression/performance work:
.\dev.ps1 test -Preset release-test
```

OpenSpec navigation: `openspec/changes/` retains historical directories in-tree alongside active work. Always filter active vs completed/superseded/external-evidence-only changes through `openspec/lifecycle.json` (or `pwsh ./verify/verify.ps1 status`) before starting implementation.

A fresh machine is considered **development-ready** only when the applicable non-external gates above pass. Hardware/device/signing/account gates may remain explicitly blocked if the repository already classifies them that way.

## 7. Fresh-agent instruction

Use this exact operating rule when handing the repository to a new agent:

> Read `ONBOARDING.md` first. Set up every applicable prerequisite, repository-local skill, MCP/plugin, dependency, browser/device/runtime tool, and validation gate described there. Then read the repository's durable agent state and only start implementation after preflight is green or a genuine environment blocker is recorded. Do not replace pinned tooling, skip gates, or invent work to compensate for a missing machine capability.
