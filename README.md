# Restart Wakeup Guard

拦截 Antigravity Language Server 重启或崩溃恢复时自动向历史会话注入的后台任务唤醒请求（`All your background tasks have been stopped due to ...`），在模型调用前通过 `PreInvocation` Hook 零配额中止，并调用 `DeleteAgentMessage` 清理队列中残留的唤醒消息以防止重复重拉死循环。

## 工作机制

1. **快路放行（零网络、零日志写入）**：`invocationNum != 0` 或对话末尾已是 `USER_INPUT` 时直接输出 `{}` 退出。
2. **精准识别与清理**：查询本地 `StreamAgentStateUpdates` 首帧中的 `pendingAgentMessages`，仅匹配 `sender == "system"` 且包含重启通知文案的消息，调用 `DeleteAgentMessage` 从队列删除后再返回 `terminationBehavior: "terminate"` 与提示消息。
3. **Fail-open 安全兜底**：若删队列失败或发生异常，直接返回 `{}` 放行，避免队列非空时进入重试死循环。

## 构建与测试

使用纯 C 实现（[scripts/guard.c](scripts/guard.c)），无第三方依赖，仅链接系统 `libSystem`：

```bash
make        # 编译 scripts/guard
make test   # 运行 8 组单元测试（含 chunked HTTP 与 Connect 首帧模拟）
```

## 其他说明

- 插件页面禁用或启用即时生效。
- 仅拦截或异常降级时记录日志，日志路径为 `~/.gemini/antigravity/plugin_data/restart-wakeup-guard/guard.log`（超过 200 KB 自动轮转为 `.old`）。
