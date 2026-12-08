<div align="center">

# <img src="https://antigravity.google/favicon.ico" width="30" height="30" style="vertical-align: text-bottom;"> Antigravity Wakeup Guard

#### [简体中文](README.md) | **English**

Intercept Antigravity post-restart background-task wakeups on old conversations before model invocation to prevent silent quota drain.

![C](https://img.shields.io/badge/C-00599C?style=for-the-badge&logo=c&logoColor=white)
![macOS](https://img.shields.io/badge/platform-macOS-blue?style=for-the-badge)
![GitHub stars](https://img.shields.io/github/stars/AHCorn/Antigravity-Wakeup-Guard?style=for-the-badge)
![GitHub issues](https://img.shields.io/github/issues/AHCorn/Antigravity-Wakeup-Guard?style=for-the-badge)

</div>

<br>

## Note

- Built for **Antigravity (macOS)** using the `PreInvocation` lifecycle hook, tested on macOS (Apple Silicon).
- Requires `clang` and `make` (Xcode Command Line Tools) to build from source.

## Features

When Antigravity restarts, it automatically pushes a `[Notice] All your background tasks have been stopped due to ...` message into historical conversations that had active background tasks, waking up the model and silently consuming quota. Simply returning `terminate` from `PreInvocation` is not enough — the unconsumed message remains in `pendingAgentMessages`, causing the outer executor loop to retry ~12 times/second and block subsequent user messages.

- **Zero-Quota Interception**: Stops automatic wakeups synchronously in `PreInvocation` before any upstream LLM call is made.
- **Queue Cleanup (No Retry Loop)**: Inspects `pendingAgentMessages` via `StreamAgentStateUpdates`, matches `sender == "system"` restart notices, and removes them via `DeleteAgentMessage` before terminating so conversations immediately return to `IDLE`.
- **Fail-Open Safety**: If deleting from the queue fails or an unexpected error occurs, returns `{}` instead of `terminate` so normal conversations are never bricked.
- **Pure C Native Binary**: Zero third-party dependencies (links only `libSystem`, ~52 KB binary); fast-path execution (`inv != 0` or `USER_INPUT`) averages **< 2 ms** directly.
- **Zero Disk Writes on Normal Chat**: Normal user turns perform no network calls and write no logs.

## Quick Install (Recommended)

Run in terminal to clone, compile the native C binary, and install into `~/.gemini/config/plugins/restart-wakeup-guard`:

```bash
curl -fsSL https://raw.githubusercontent.com/AHCorn/Antigravity-Wakeup-Guard/main/install.sh | sh
```

If Xcode Command Line Tools are not installed yet:

```bash
xcode-select --install
```

## Manual Build & Symlink Install

To keep the repository in your own workspace directory and symlink it into Antigravity's plugins folder:

```bash
git clone https://github.com/AHCorn/Antigravity-Wakeup-Guard.git
cd Antigravity-Wakeup-Guard
sh install.sh --link
```

Build and test commands:

```bash
make        # Compile scripts/guard native binary
make test   # Run 8 unit/integration tests (including chunked HTTP & Connect frames)
make clean  # Remove compiled binary
```

## How It Works

1. **Fast Allow Path**: If `invocationNum != 0` or the last record in `transcript.jsonl` is `USER_INPUT`, immediately prints `{}` and exits with zero network or log I/O.
2. **Queue Inspection**: Reads the local port and CSRF token from `~/.gemini/antigravity/daemon/hub_*.json`, confirms the latest trajectory step is not `CORTEX_STEP_TYPE_USER_INPUT`, and reads the first frame of `StreamAgentStateUpdates` (`pendingAgentMessages`).
3. **Delete & Terminate**: Deletes matching `sender == "system"` restart notice messages via `DeleteAgentMessage`. Only when all matched wakeup messages are deleted does it inject an `errorMessage` and return `terminationBehavior: "terminate"`.

## Diagnostic Logs

Logs are written only when a wakeup is intercepted or a fail-open fallback occurs:

```text
~/.gemini/antigravity/plugin_data/restart-wakeup-guard/guard.log
```

Rotates automatically to `guard.log.old` when exceeding 200 KB.

## Uninstall

```bash
curl -fsSL https://raw.githubusercontent.com/AHCorn/Antigravity-Wakeup-Guard/main/install.sh | sh -s -- --uninstall
```

Or run `sh install.sh --uninstall` from inside the cloned repository.
