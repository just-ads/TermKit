# TermKit API 总览

[使用与构建](../README.md) · [终端 API](termkit-api.md) · [SSH 与文件传输 API](sshkit-api.md)

## 选用模块

| 你的需求 | 引入 | 宿主还要提供什么 |
| --- | --- | --- |
| 把自己的字节流显示为交互式终端 | `termkit` | 原生 `TerminalSource` 和用户输入处理函数 |
| SSH 认证、PTY 或传输文件 | `sshkit` | 网络权限、信任决策、凭据来源；交互式 PTY 还需要原生输出接收器 |
| 在应用中嵌入 SSH 终端 | 两个 HAR | 原生桥接、会话生命周期、键盘入口；按需提供本地文件命令 |
| 直接使用完整客户端 | 仓库中的 `entry` | 配置签名并[构建应用](../README.md#从源码构建) |

两个 HAR 不互相导入。`termkit` 不建立 SSH 连接，`sshkit` 不提供 ArkUI 界面。每条并行 SSH 连接使用独立的 `SshConnection` 或 `createClient()` 返回的客户端，各自独占绑定一个 `TerminalSession`。同一会话不能同时挂载到多个视图。

示例应用为每个窗口创建一个 `TerminalViewController` 和一块固定画布。双窗布局竖屏上下排列，横屏左右排列，分隔条可拖动。移动后目标窗口显示该标签并取得焦点；原窗口没有剩余标签时显示新建连接页。重启以单窗恢复全部标签，分屏比例不持久化。分屏、移动和合并使用宿主的长按菜单，[部分真机上该菜单无法打开](../README.md#示例应用长按标签可能无法打开分屏菜单)。

**同步标签栏和页面**：控制器激活会话不会自动刷新宿主的 ArkUI 标签栏。示例在恢复、切换、增删或跨窗移动完成后，为有变化的窗口更新 `@State` 快照 `PaneTabs`。标签高亮和内容都读取同一份 `activeId`；以标签 ID 为键替换 `ConnectionPane`，不要重建固定画布，也不要只修改普通对象中的选中项。

多标签接入见 [Index.ets](../entry/src/main/ets/pages/Index.ets) 和 [SshTab.ets](../entry/src/main/ets/SshTab.ets)。每个标签使用独立、稳定的 `profileId`，标签顺序和选中项不含凭据。首次升级沿用 `default` 保存的登录。启动仅自动连接上次选中的标签，切换时通过 `setSelected()` 让未连接的标签按需恢复；手动断开后需主动连接。切换不调用 `background()`，也不销毁原会话。确认关闭才断开并清除该标签的登录记录，主机指纹保留。

需要按窗口管理多个标签时，为每个窗口创建一个 [TerminalViewController](termkit-api.md#terminalviewcontroller)。控制器管理会话归属和激活状态，不接管连接生命周期。

## 构建和依赖

先按 README 初始化根构建配置、安装依赖并构建对应原生库。只构建 `termkit` 需要 `build-vt.py`，只构建 `sshkit` 需要 `build-ssh.sh`。在仓库根目录执行所需命令：

```sh
hvigorw --mode module -p module=termkit@default -p product=default assembleHar --no-daemon
hvigorw --mode module -p module=sshkit@default -p product=default assembleHar --no-daemon
```

产物分别是 `termkit/build/default/outputs/default/termkit.har` 和 `sshkit/build/default/outputs/default/sshkit.har`。当前原生目标为 `arm64-v8a`，最低 API 12。不要将它们当作纯 ArkTS 包在其他 ABI 上使用。

仓库内的 [entry/oh-package.json5](../entry/oh-package.json5) 直接引用源码模块。跨工程时，可把两个 HAR 放入宿主模块的 `libs/`，在该模块 `oh-package.json5` 中合并以下依赖，并执行 `ohpm install`：

```json5
{
  "dependencies": {
    "termkit": "file:./libs/termkit.har",
    "sshkit": "file:./libs/sshkit.har"
  }
}
```

使用 SSH 的宿主还需要在 `module.json5` 的 `requestPermissions` 中声明 `ohos.permission.INTERNET`。使用原生桥接时，**仅安装 HAR 不会生成 `libsession.so`**。

## 接入交互式 SSH

### 1. 编译宿主桥接

参考 [Session.cpp](../entry/src/main/cpp/Session.cpp)、[CMakeLists.txt](../entry/src/main/cpp/CMakeLists.txt) 和 [类型声明](../entry/src/main/cpp/types/libsession/Index.d.ts)。`attachSsh` 是示例宿主的函数，不从两个 HAR 导出。

1. 将示例的 `Session.cpp`、`types/libsession/` 接入宿主原生模块。使用与 HAR **同一源码版本**的 [TerminalPort.h](../termkit/src/main/cpp/include/TerminalPort.h) 和 [SshPort.h](../sshkit/src/main/cpp/include/SshPort.h)。
2. 在 CMake 中构建 `session` 共享库，调整头文件路径，启用 C++17，链接 `libace_napi.z.so` 和 `libhilog_ndk.z.so`。在宿主 `build-profile.json5` 配置 `externalNativeOptions`，参见 [entry 构建配置](../entry/build-profile.json5)。
3. 在宿主模块依赖中增加 `"libsession.so": "file:./src/main/cpp/types/libsession"`。桥接只读取两个端口的函数表，不要再链接第二份 SSH 或 VT 引擎。

### 2. 等待连接就绪再显示终端

先按 [SSHKit 连接流程](sshkit-api.md) 处理认证。以下代码是一个 ArkUI 页面中的最小接线片段，`this.session` 为页面持有的 `SshConnection`。父容器应提供确定的可用宽高，`id` 使用创建该终端时捕获的 `session.generation`。

```ts
import { TerminalSession, TerminalView } from 'termkit'
import { attachSsh } from 'libsession.so'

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

在 `build()` 中仅当 `this.session.phase === 'ready'` 时调用 `this.terminal(this.session.generation, this.readyTerminal())`。暂时卸载视图时只清除 `showKeyboard` 引用；每次重挂都会触发 `onReady`，更新键盘回调即可。连接结束（包括出错退出）或安全清理时调用 `releaseTerminal()`。新连接须先卸载旧视图，再用新实例挂载，不能原位替换 `session`。写入异常和键盘处理见 [ConnectionPane.ets](../entry/src/main/ets/pages/ConnectionPane.ets)。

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

`onFileCommand` 和 `onPathComplete` 是可选回调。`push` / `pull` 的文件选择、`tk://` 临时引用、目标覆盖和路径缓存由示例应用的 [FileCommands.ets](../entry/src/main/ets/FileCommands.ets) 与 [PathCompletion.ets](../entry/src/main/ets/PathCompletion.ets) 实现，不是服务器命令，也不是 HAR 自动提供的文件管理器。

要复用该行为，为每次就绪的连接创建一份 `FileCommands`；把 `execute(command, reporter)` 和 `complete(command, current)` 分别接到上述回调，连接结束后丢弃该实例。每次选择器或确认框返回后复核连接代次。对系统选择器授权的非空下载目标，先下载到空缓存文件，校验成功后再写回，不要直接把非空 fd 传给 `download`。
