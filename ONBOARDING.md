# Fresh-machine onboarding

Practical bootstrap guide for setting up a new Windows workstation or coding-agent environment so you can build, launch, and iterate on FastFiles quickly. For development philosophy, architecture, and security invariants, read `AGENTS.md`.

## 1. Quick bootstrap

1. Use the canonical repo or an isolated worktree under `D:\Documents\tryPython\_AgentWorktrees\FastFiles\<slug>` (never rebuild `D:\Documents\tryPython\FastFiles\build\debug` — a logon scheduled task runs it).
2. Confirm the branch and fetch `origin/main`.
3. Read `AGENTS.md` (and `README.md` if you need detailed troubleshooting).
4. Verify the machine prerequisites below, restore pinned dependencies, and build `debug-diagnostic` so you can run and experience the app immediately.

Credentials, API keys, signing material, account logins, licensed models/assets, and other secrets are machine/user responsibilities. Never commit them.

## 2. Supported host and prerequisites

**Primary host:** Windows 10 1809+ / Windows 11; native C++20/Win32 application.

**Required machine tools**
- Git
- Visual Studio 2022 Build Tools/IDE with MSVC C++20 and Windows SDK
- CMake + a supported generator (Ninja or Visual Studio)
- PowerShell
- Node.js/npm for repository-local MCP/OpenSpec tooling
- Python for the committed fetch MCP

**Task-dependent / optional tools**
- Windows service/elevation capability for privileged-index integration tests
- signing material only for real production release qualification


## 3. Agent setup

- Load repository instructions before acting. Prefer committed repository state over chat history.
- Repository-local skills: `goal`.
- Agent adapter/config directories present in this repository should be discovered and used in-place; do not duplicate them globally unless the harness cannot load repository-local configuration.
- Relevant committed agent surfaces: `.agent/`, `.agents/`, `.claude/`, `.cline/`, `.codex/`, `.cursor/`, `.gemini/`, `.kilocode/`, `.kimi*/`, `.opencode/`.
- MCP policy: Use committed `.mcp.json`: Playwright MCP, Context7, GitHub MCP (`GITHUB_PERSONAL_ACCESS_TOKEN` from environment only), and Python `mcp_server_fetch`. Do not commit PATs or broaden MCP authority.
- Keep MCP/plugin authority narrow. Documentation/diagnostic MCPs are not permission to change architecture, bypass tests, or publish.
- Authentication for GitHub and coding-agent CLIs is configured separately on the machine. Never write tokens into tracked files.

## 4. Bootstrap

Run the repository's pinned bootstrap, not an improvised dependency upgrade:

```powershell
cmake --version
ninja --version
cl
npm --version
cmake --preset debug
cmake --build --preset debug
```

FastFiles has privileged/unprivileged process boundaries. Never bypass the service/engine/UI architecture or release signature checks just to make a new machine convenient.

To run the desktop application locally (no admin, no service, no certificate):

```powershell
cmake --preset debug-diagnostic
cmake --build --preset debug-diagnostic
.\build\debug-diagnostic\src\ui\FastFiles.exe
```

Use `debug-diagnostic` for local runs: a plain `debug` UI fails closed when launching its unsigned engine while the Authenticode pins remain placeholders. `README.md` ("Building", "Running FastFiles") is the detailed build/run/troubleshooting guide.


## 5. Editor/LSP baseline

Prefer Visual Studio's C++ language service or clangd configured against CMake compile commands. CMake diagnostics and MSVC `/W4 /WX` are authoritative; keep Windows SDK symbols available.

The editor is optional; the language servers are not. Agents should have diagnostics/type information available before editing non-trivial code.

## 6. Baseline verification

```powershell
cmake --preset debug
cmake --build --preset debug
ctest --preset debug
# Use release-test for optimized unsigned regression/performance work:
cmake --preset release-test
cmake --build --preset release-test
ctest --preset release-test
```

A fresh machine is considered **development-ready** only when the applicable non-external gates above pass. Hardware/device/signing/account gates may remain explicitly blocked if the repository already classifies them that way.

## 7. Fresh-agent instruction

> Read `AGENTS.md` first for the **Product First, Engineering Second** philosophy and technical invariants. Use `ONBOARDING.md` to verify prerequisites and get `FastFiles.exe` building and running locally. Distinguish rapid product exploration from production hardening, and never bypass security invariants or weaken release gates.
