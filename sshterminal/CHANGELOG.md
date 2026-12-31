# 变更记录

## 1.0.0（未发布）

### 新增

- 提供单会话 `SshTerminal` 组件和 `SshController`，内置 SSH 与终端之间的原生桥接。
- 新增 `SshWorkspace` 和 `SshWorkspaceController`，支持多标签、双窗分屏、移动和合并。
- 重新导出 SSHKit 和 TermKit 的公开接口，宿主无需另行声明两个底层依赖。
- 支持主机指纹确认、终端输入、文件上传下载与远端路径补全。
