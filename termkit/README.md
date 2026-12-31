# @just-ads/termkit

HarmonyOS ArkUI 终端组件，提供 VT 解析、画面渲染、滚动历史和键盘输入。不包含 Shell 或 SSH 客户端。

**尚未发布到 OHPM。** 当前支持 HarmonyOS API 12 及以上、`arm64-v8a`。按[构建与接入指南](https://github.com/just-ads/TermKit/blob/main/docs/api.md)构建 `termkit.har`，复制到宿主模块的 `libs/`，在该模块 `oh-package.json5` 的 `dependencies` 中添加：

```json5
"@just-ads/termkit": "file:./libs/termkit.har"
```

在宿主模块执行 `ohpm install`。以下组件仅挂载终端画面：

```ts
import { TerminalSession, TerminalView } from '@just-ads/termkit'

@Component
struct TerminalPane {
  private session: TerminalSession = new TerminalSession()

  build() {
    TerminalView({ session: this.session })
  }

  aboutToDisappear() {
    this.session.dispose()
  }
}
```

要显示输出，需在首次 `onReady` 中通过原生桥接绑定数据源。上例中会话随组件销毁；若需跨视图保留历史，由宿主持有会话，仅在会话结束时调用 `dispose()`。

[TermKit API 与自定义数据源](https://github.com/just-ads/TermKit/blob/main/docs/termkit-api.md) · 许可证：Apache-2.0
