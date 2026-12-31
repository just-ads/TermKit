# @just-ads/sshkit

HarmonyOS SSH 客户端库，支持密码和私钥认证、交互式 PTY、目录查询和文件传输。可独立使用，不包含终端界面。

**尚未发布到 OHPM。** 当前支持 HarmonyOS API 12 及以上、`arm64-v8a`。按[构建与接入指南](https://github.com/just-ads/TermKit/blob/main/docs/api.md)构建 `sshkit.har`，复制到宿主模块的 `libs/`，在该模块 `oh-package.json5` 的 `dependencies` 中添加：

```json5
"@just-ads/sshkit": "file:./libs/sshkit.har"
```

在宿主模块执行 `ohpm install`，并在 `module.json5` 的 `module.requestPermissions` 中声明 `ohos.permission.INTERNET`。

使用已完成主机指纹核验和用户认证的连接列出远端根目录：

```ts
import { SshConnection, FileEntry, FileResult } from '@just-ads/sshkit'

async function listRoot(connection: SshConnection): Promise<FileEntry[]> {
  const result: FileResult = await connection.files.list('/').result
  return result.entries
}
```

首次连接时先核对服务器指纹再确认信任。交互式终端输出需通过原生桥接接收；不再使用连接时调用 `connection.dispose()`。

[SSHKit API 与连接流程](https://github.com/just-ads/TermKit/blob/main/docs/sshkit-api.md) · 许可证：Apache-2.0
