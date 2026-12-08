<div align="center">

# <img src="https://antigravity.google/favicon.ico" width="30" height="30" style="vertical-align: text-bottom;"> Antigravity Wakeup Guard

#### **简体中文** | [English](README_EN.md)

拦截 Antigravity 服务重启后由后台任务恢复机制触发的历史会话自动唤醒，避免静默消耗模型配额。

![C](https://img.shields.io/badge/C-00599C?style=for-the-badge&logo=c&logoColor=white)
![macOS](https://img.shields.io/badge/platform-macOS-blue?style=for-the-badge)
![GitHub stars](https://img.shields.io/github/stars/AHCorn/Antigravity-Wakeup-Guard?style=for-the-badge)
![GitHub issues](https://img.shields.io/github/issues/AHCorn/Antigravity-Wakeup-Guard?style=for-the-badge)

</div>

<br>

## 提示

- 本插件针对 **Antigravity（macOS）** 的 `PreInvocation` Hook 机制编写，目前在 macOS（Apple Silicon）环境下实测通过。
- 本项目主要工作由 AI 辅助完成与验证，建议安装前确认本机已安装 `clang` 与 `make`（Xcode Command Line Tools）。

## 特性

Antigravity 服务重启后会自动向中断过后台任务的旧会话投递 `[Notice] All your background tasks have been stopped due to ...` 并拉起模型，导致静默消耗配额。仅仅在 `PreInvocation` 返回 `terminate` 还不够——未消费的消息仍留在 `pendingAgentMessages` 队列里，会触发外层调度器每秒十余次重拉死循环并卡住后续用户消息。

- **零配额拦截**：在模型调用前的 `PreInvocation` 阶段同步拦截并注入提示，不触发上游 LLM 请求
- **队列清理防死循环**：通过本地 `StreamAgentStateUpdates` 精确匹配 `sender == "system"` 的重启唤醒消息，调用 `DeleteAgentMessage` 从队列删除后再终止，彻底避免 `working` 卡死与发不出消息的问题
- **Fail-open 安全兜底**：若删队列失败或请求异常，直接返回 `{}` 放行，宁可不拦也绝不锁死正常对话
- **纯 C 原生二进制**：零第三方依赖（仅链接系统 `libSystem`），二进制体积约 52 KB；直调快路（`inv != 0` 或 `USER_INPUT`）平均耗时 **< 2 ms**
- **日常零磁盘写入**：正常对话放行路径不发网络请求、不写日志，仅在真正拦截或异常降级时记录诊断日志
- **即插即用**：通过 Antigravity 插件面板启用/禁用即时生效

## 一键安装（推荐）

在终端执行以下命令，脚本会自动拉取仓库、本地编译原生二进制并安装到 `~/.gemini/config/plugins/restart-wakeup-guard`：

```bash
curl -fsSL https://raw.githubusercontent.com/AHCorn/Antigravity-Wakeup-Guard/main/install.sh | sh
```

如果本机尚未安装编译工具链，先执行一次：

```bash
xcode-select --install
```

## 手动安装与构建

如果你想把仓库放在自己的项目目录管理（并通过软链接挂载到 Antigravity 插件目录）：

```bash
git clone https://github.com/AHCorn/Antigravity-Wakeup-Guard.git
cd Antigravity-Wakeup-Guard
sh install.sh --link
```

常用构建与测试命令：

```bash
make        # 编译 scripts/guard 原生二进制
make test   # 运行 8 组单元测试（含 chunked HTTP 与 Connect 首帧模拟）
make clean  # 清理编译产物
```

## 工作原理

1. **快路放行（零网络、零日志）**：`invocationNum != 0`（工具循环内后续调用）或对话 `transcript.jsonl` 末尾已是 `USER_INPUT`（用户主动发言）时，直接输出 `{}` 退出。
2. **精准识别唤醒队列**：读取 `~/.gemini/antigravity/daemon/hub_*.json` 中的本地端口与 CSRF Token，先校验内存末尾步骤非 `CORTEX_STEP_TYPE_USER_INPUT`，再通过 `StreamAgentStateUpdates` 首帧读取 `pendingAgentMessages`。
3. **删除系统唤醒消息并中止**：仅匹配 `sender == "system"` 且同时包含 `All your background tasks have been stopped due to` 与 `Interrupted subagents are being resumed automatically` 的消息，逐条调用 `DeleteAgentMessage` 删除。全部删除成功后输出 `injectSteps`（`errorMessage`）与 `terminationBehavior: "terminate"`；若删除失败则 Fail-open 返回 `{}`。

## 诊断日志

仅在发生实际拦截或异常降级时写入日志：

```text
~/.gemini/antigravity/plugin_data/restart-wakeup-guard/guard.log
```

日志超过 200 KB 时自动轮转为 `guard.log.old`。

## 卸载

```bash
curl -fsSL https://raw.githubusercontent.com/AHCorn/Antigravity-Wakeup-Guard/main/install.sh | sh -s -- --uninstall
```

或者在克隆的仓库目录内直接执行 `sh install.sh --uninstall`。
