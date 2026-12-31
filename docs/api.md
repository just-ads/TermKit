# TermKit API 总览

[使用与构建](../README.md) · [终端 API](termkit-api.md) · [SSH 与文件传输 API](sshkit-api.md)

## 选用模块

| 你的需求 | 引入 | 宿主还要提供什么 |
| --- | --- | --- |
| 把自己的字节流显示为交互式终端 | `@just-ads/termkit` | 原生 `TerminalSource` 和用户输入处理函数 |
| SSH 认证、PTY 或传输文件 | `@just-ads/sshkit` | 网络权限、信任决策、凭据来源；交互式 PTY 还需要原生输出接收器 |
| 在应用中嵌入 SSH 终端 | [@just-ads/ssh-terminal](../sshterminal/README.md) | 提供连接参数和网络权限；组件内置桥接、指纹确认与文件命令 |
| 直接使用完整客户端 | 仓库中的 `entry` | 配置签名并[构建应用](../README.md#从源码构建) |

两个 HAR 不互相导入。`termkit` 不建立 SSH 连接，`sshkit` 不提供 ArkUI 界面。每条并行 SSH 连接使用独立的 `SshConnection` 或 `createClient()` 返回的客户端，各自独占绑定一个 `TerminalSession`。同一会话不能同时挂载到多个视图。

`SshWorkspace` 每个窗口使用一个 `TerminalViewController` 和一块固定画布。点击 `⋯` 管理分屏。默认竖屏上下排列，横屏左右排列，分隔条可拖动。示例重启后以单窗恢复标签，不保存分屏比例。

**同步标签栏和页面**：控制器激活会话不会自动刷新宿主的 ArkUI 标签栏。示例在恢复、切换、增删或跨窗移动完成后，为有变化的窗口更新 `@State` 快照 `PaneTabs`。标签高亮和内容都读取同一份 `activeId`；以标签 ID 为键替换 `ConnectionPane`，不要重建固定画布，也不要只修改普通对象中的选中项。

[示例应用](../entry/src/main/ets/pages/Index.ets) 开启 `persist`，按[标签](../sshterminal/src/main/ets/SshTab.ets)分配独立的 `profileId`。布局不含凭据。首次升级沿用 `default` 登录记录。启动时只自动连接上次选中的标签，其余按需恢复；手动断开后需主动重连。

需要按窗口管理多个标签时，为每个窗口创建一个 [TerminalViewController](termkit-api.md#terminalviewcontroller)。控制器管理会话归属和激活状态，不接管连接生命周期。

## 构建和依赖

先按 README 初始化根构建配置、安装依赖并构建对应原生库。只构建 `termkit` 需要 `build-vt.py`，只构建 `sshkit` 需要 `build-ssh.sh`。在仓库根目录执行所需命令：

```sh
hvigorw --mode module -p module=termkit@default -p product=default assembleHar --no-daemon
hvigorw --mode module -p module=sshkit@default -p product=default assembleHar --no-daemon
```

产物分别是 `termkit/build/default/outputs/default/termkit.har` 和 `sshkit/build/default/outputs/default/sshkit.har`。当前原生目标为 `arm64-v8a`，最低 API 12。不要将它们当作纯 ArkTS 包在其他 ABI 上使用。

仓库内的 [entry/oh-package.json5](../entry/oh-package.json5) 只声明组合库。跨工程使用组合库时请按[本地安装](../sshterminal/README.md#本地安装)配置三个 HAR，所有接口都从 `@just-ads/ssh-terminal` 导入。**仅在不使用组合库时**，才按需把底层 HAR 放入宿主模块的 `libs/`，在该模块 `oh-package.json5` 中合并以下依赖，并执行 `ohpm install`：

```json5
{
  "dependencies": {
    "@just-ads/termkit": "file:./libs/termkit.har",
    "@just-ads/sshkit": "file:./libs/sshkit.har"
  }
}
```

使用 SSH 时，在 `module.json5` 的 `requestPermissions` 中声明 `ohos.permission.INTERNET`。

## SSH 终端组件 API

组件、控制器和类型均从 `@just-ads/ssh-terminal` 导入。组件负责创建会话并绑定原生桥接。

| 场景 | 用法 |
| --- | --- |
| 页面中的一个 SSH 终端 | [单会话页面](../sshterminal/README.md#单会话页面)，可由按钮或 `onAppear` 发起连接 |
| 宿主自行布局，多个终端同时可见 | [同页多个独立终端](../sshterminal/README.md#同页多个独立终端)，每个组件各用一个 `SshController` |
| 标签切换不断线、双窗分屏 | [多标签与双窗分屏](../sshterminal/README.md#多标签与双窗分屏)，一个 `SshWorkspaceController` 管理整个工作区 |

### 组件参数

| 参数 | `SshTerminal` | `SshWorkspace` |
| --- | --- | --- |
| `controller`（必填） | `SshController` | `SshWorkspaceController` |
| `showShortcuts` 快捷栏 | `true` | `true` |
| `enableFileTransfer` 文件命令 | `false` | `true` |
| `showTabs` 内置标签栏 | 不适用 | `true` |
| `enableSplit` 双窗分屏 | 不适用 | `true`，关闭时合并双窗 |
| `persist` 保存登录与标签布局 | 不适用 | `false`，创建组件时设置 |

同一控制器不能同时绑定多个组件。请给组件分配确定的宽高。卸载会释放会话；需要保留后台连接时，使用工作区切换标签，不要用 `if` 销毁再重建单会话组件。

### SshController

`SshConnectOptions` 包含 `host: string`、`username: string`、`password: string` 及可选的 `port: number`（默认 `22`）。由宿主提供凭据，不要在源码或日志中保存密码。

| 方法 | 说明 |
| --- | --- |
| `connect(options: SshConnectOptions): boolean` | 在 `SshTerminal.onAppear` 或之后调用。可替换现有连接。`true` 仅表示开始连接，首次连接仍需核对主机指纹。 |
| `write(data: string): boolean` | 已连接后发送输入，例如 `write('pwd\n')`。返回是否入队，不是命令执行结果。 |
| `disconnect(): void` | 取消连接或断开会话，组件仍可再次连接。 |

### SshWorkspaceController

`SshTabOptions` 继承 `SshConnectOptions`，增加 `title?: string`。将 `openPair` 放入[工作区页面](../sshterminal/README.md#多标签与双窗分屏)的 `Index`，挂载后调用。启用 `persist` 时，等首次 `onTabsChange` 通知后再创建标签。

```ts
// 在页面顶部从 @just-ads/ssh-terminal 额外导入 SshTabOptions。
private openPair(left: SshTabOptions, right: SshTabOptions): void {
  const first = this.controller.open(left)
  if (!first) {
    this.getUIContext().getPromptAction().showToast({ message: '左侧连接未启动' })
    return
  }
  const second = this.controller.open(right)
  if (!second) {
    this.getUIContext().getPromptAction().showToast({ message: '右侧连接未启动，已保留左侧标签' })
    return
  }
  if (!this.controller.split(second, 'right')) {
    this.getUIContext().getPromptAction().showToast({ message: '未分屏，可通过标签栏切换' })
  }
}
```

以下 `id` 均为 `open()` 返回的字符串或 `tabs()` 中的标签 ID，不是数组下标。`SshWindowId` 为 `'first'` 或 `'second'`，`SshSplitDirection` 为 `'right'` 或 `'bottom'`。

| 方法 | 返回值与行为 |
| --- | --- |
| `open(options: SshTabOptions): string` | 在焦点窗口新建标签并发起连接。未启动返回空串，非空 ID 不代表认证成功。 |
| `connect(id, options: SshConnectOptions): boolean` | 在已有空闲标签发起连接，不替换在线连接。 |
| `disconnect(id): boolean` | 断开并保留标签与登录记录。 |
| `write(id, data: string): boolean` | 向指定标签发送输入，返回是否入队。 |
| `activate(id): boolean` / `focus(windowId): boolean` | 切换到指定标签，或聚焦指定窗口。 |
| `split(id, direction): boolean` | 将标签移到右侧或下方的新窗口；已分屏时返回 `false`。 |
| `move(id, windowId): boolean` | 在已有双窗间移动标签。移走最后一个标签时，原窗口补一个登录页。 |
| `merge(): boolean` | 合并为单窗，保留焦点标签。 |
| `tabs(): SshTabSnapshot[]` | 当前快照；未挂载时返回空数组。 |
| `close(id): Promise<boolean>` / `closeAll(): Promise<boolean>` | 关闭并释放指定标签或全部标签。批量关闭失败时已关闭的标签不会恢复。 |
| `foreground(): void` / `background(): void` | 在宿主 `onPageShow` / `onPageHide` 中转发，切换标签时不用调用。 |
| `back(): boolean` | 在 `onBackPress` 中返回此值；`true` 表示工作区已处理返回操作。 |

**持久化模式下，程序调用 `close` 或 `closeAll` 不弹确认框，并会删除对应登录记录，保留主机指纹。** 仅希望暂时断开时请用 `disconnect(id)`，不要在页面隐藏时调用 `closeAll()`。

自定义标签栏时设置 `showTabs: false`，在挂载前为 `controller.onTabsChange` 赋值，签名为 `(tabs: SshTabSnapshot[]) => void`。每项包含 `id`、`title`、`windowId`、`active`。`active` 仅表示焦点窗口的选中标签，不表示 SSH 已就绪。点击自定义标签时调用 `activate(id)`。

## 接入交互式 SSH

本节仅适用于自行管理 SSH 会话和终端视图的宿主。

### 1. 复用组合库的桥接

多标签等自定义界面可从组合库导入 `attachSsh`。它通过 [Session.cpp](../sshterminal/src/main/cpp/Session.cpp) 读取 [TerminalPort.h](../termkit/src/main/cpp/include/TerminalPort.h) 和 [SshPort.h](../sshkit/src/main/cpp/include/SshPort.h) 的函数表。宿主不要重复编译 `libsession.so`，也不要再链接第二份 SSH 或 VT 引擎。

### 2. 等待连接就绪再显示终端

先按 [SSHKit 连接流程](sshkit-api.md) 处理认证。以下代码是一个 ArkUI 页面中的最小接线片段，`this.session` 为页面持有的 `SshConnection`。父容器应提供确定的可用宽高，`id` 使用创建该终端时捕获的 `session.generation`。

```ts
import { TerminalSession, TerminalView, attachSsh } from '@just-ads/ssh-terminal'

// 以下成员放在页面 struct 内。
private terminalSession?: TerminalSession
private attached: boolean = false
private showKeyboard?: () => void

private readyTerminal(): TerminalSession {
  if (!this.terminalSession) this.terminalSession = new TerminalSession()
  return this.terminalSession
}

private releaseTerminal(): void {
  const terminal = this.terminalSession
  this.terminalSession = undefined
  this.attached = false
  this.showKeyboard = undefined
  terminal?.dispose()
}

@Builder
private terminal(id: number, terminal: TerminalSession) {
  TerminalView({
    session: terminal,
    showShortcuts: true,
    onReady: (context: Object, show: () => void) => {
      if (terminal !== this.terminalSession || id !== this.session.generation || this.session.phase !== 'ready') return
      try {
        if (!this.attached) {
          attachSsh(context, this.session.port())
          this.attached = true
        }
        this.showKeyboard = show
      } catch {
        this.getUIContext().getPromptAction().showToast({ message: '无法绑定终端，请重新挂载视图' })
      }
    },
    onSessionError: () => {
      if (terminal !== this.terminalSession || id !== this.session.generation || this.session.phase !== 'ready') return
      this.getUIContext().getPromptAction().showToast({ message: '终端挂载失败，请重试' })
    },
    onInput: (data: string) => {
      if (terminal !== this.terminalSession || id !== this.session.generation || this.session.phase !== 'ready') return
      if (!this.session.write(data)) {
        this.getUIContext().getPromptAction().showToast({ message: '输入未发送，请检查连接' })
      }
    }
  })
}
```

在 `build()` 中仅当 `this.session.phase === 'ready'` 时调用 `this.terminal(this.session.generation, this.readyTerminal())`。暂时卸载视图时只清除 `showKeyboard` 引用；每次重挂都会触发 `onReady`，更新键盘回调即可。连接结束（包括出错退出）或安全清理时调用 `releaseTerminal()`。新连接须先卸载旧视图，再用新实例挂载，不能原位替换 `session`。写入异常和键盘处理见 [ConnectionPane.ets](../sshterminal/src/main/ets/ConnectionPane.ets)。

### 3. 理解数据方向与生命周期

| 数据 | 路径 |
| --- | --- |
| 远端输出 | `SshPort.bind` 注册的原生回调 → `TerminalSink.write` → VT 解析和绘制 |
| 触屏按键、输入法、粘贴 | `TerminalView.onInput` → `session.write(data)` → PTY |
| 终端协议应答 | `TerminalSource.reply` → `SshPort.write`，无需 ArkTS 再发一次 |
| 网格变化 | `TerminalSource.resize(columns, rows)` → `SshPort.resize`，单位为列、行，不是像素 |
| 文件数据 | `SshFiles` → 独立传输通道，不经过 PTY |

每个 `TerminalSession` 只在第一次 `onReady` 中调用 `attachSsh(context, session.port())`。`context` 是带 `terminalPort` 的会话原生包装对象，不是 XComponent 或 Ability 上下文。仅在 SSH `ready` 时获取当次连接的 SSH 端口。

原生桥接须校验 `TerminalPort.version === 4` 和 `SshPort.version === 3`，头文件与二进制必须配套。`TerminalPort` 仅在 `onReady` 期间借用。`SshPort` 的函数均以 `const SshPort *self` 为首参，传入该端口自身。

1. 先调用 `self->retain(self)`，再调用返回 `bool` 的 `self->claim(self)`。连接已有归属、端口失效或端口已领取过时，桥接释放本次引用并抛出 `SSH_PORT_UNAVAILABLE`，不解绑原绑定。只有领取成功的端口才能调用 `resize`、`bind` 和 `write`。
2. 领取成功后调用 `terminal->attach`。失败时桥接回滚本次领取、释放引用并抛出 `TERMINAL_UNAVAILABLE`；成功后由终端会话接管[数据源](termkit-api.md#自定义原生数据源)。首次确定网格后先 `resize`，再在 `start` 中 `bind` 输出回调。
3. 隐藏视图不解绑。`TerminalSession.dispose()` 时，即使尚未 `start`，数据源的 `stop` 也要先调用 `self->unbind(self)`，等在途输出回调结束，再调用 `self->release(self)`。只有持有绑定的端口能解绑；解绑后不能再次领取同一端口，须通过 `session.port()` 获取新端口。重连时用新端口和新 `TerminalSession` 重新配对。

首次挂载创建原生 VT。销毁 Surface 后不再绘制，但数据源继续向 VT 写入输出并接收协议应答。重挂同一会话保留画面、历史、阅读行和最后的网格尺寸，不保留选区和输入法状态。`TerminalSession.dispose()` 幂等且永久，不等于断开 SSH；应用锁定、切换账号等需要清理的场景须分别释放终端和关闭连接。不要记录终端输入、输出、凭据或带授权信息的本地 URI。

### 4. 按需接入本地文件命令

`onFileCommand` 和 `onPathComplete` 是可选回调。组合库的 [FileCommands.ets](../sshterminal/src/main/ets/FileCommands.ets) 与 [PathCompletion.ets](../sshterminal/src/main/ets/PathCompletion.ets) 处理 `push` / `pull` 的文件选择、`tk://` 临时引用、目标覆盖和路径缓存。示例应用与单会话组件共用这套实现。

要复用该行为，为每次就绪的连接创建一份 `FileCommands`；把 `execute(command, reporter)` 和 `complete(command, current)` 分别接到上述回调，连接结束后丢弃该实例。每次选择器或确认框返回后复核连接代次。对系统选择器授权的非空下载目标，先下载到空缓存文件，校验成功后再写回，不要直接把非空 fd 传给 `download`。
