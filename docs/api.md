# TermKit API 总览

[使用与构建](../README.md) · [终端 API](termkit-api.md) · [SSH 与文件传输 API](sshkit-api.md)

## 选用模块

| 你的需求 | 引入 | 宿主还要提供什么 |
| --- | --- | --- |
| 把自己的字节流显示为交互式终端 | `termkit` | 原生 `TerminalSource` 和用户输入处理函数 |
| SSH 认证、PTY 或传输文件 | `sshkit` | 网络权限、信任决策、凭据来源；交互式 PTY 还需要原生输出接收器 |
| 在应用中嵌入 SSH 终端 | 两个 HAR | 原生桥接、会话生命周期、键盘入口；按需提供本地文件命令 |
| 直接使用完整客户端 | 仓库中的 `entry` | 配置签名并[构建应用](../README.md#从源码构建) |

两个 HAR 不互相导入。`termkit` 不建立 SSH 连接，`sshkit` 不提供 ArkUI 界面。当前实现面向**单个活动终端、单条 SSH 连接**，不要同时挂载多个 `TerminalView` 或以多个 `SshConnection` 实例实现多会话。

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
import { TerminalView } from 'termkit'
import { port, write } from 'sshkit'
import { attachSsh } from 'libsession.so'

// 以下成员放在页面 struct 内。
private showKeyboard?: () => void

@Builder
private terminal(id: number) {
  TerminalView({
    showShortcuts: true,
    onReady: (context: Object, show: () => void) => {
      if (id !== this.session.generation || this.session.phase !== 'ready') return
      try {
        attachSsh(context, port())
        this.showKeyboard = show
      } catch {
        this.session.stop('无法绑定终端')
      }
    },
    onInput: (data: string) => {
      if (id !== this.session.generation || this.session.phase !== 'ready') return
      if (!write(data)) {
        this.getUIContext().getPromptAction().showToast({ message: '输入未发送，请检查连接' })
      }
    }
  })
}
```

在 `build()` 中仅当 `this.session.phase === 'ready'` 时调用 `this.terminal(this.session.generation)`。关闭会话或卸载视图时清除 `showKeyboard` 引用。实际页面还应处理写入抛错、键盘可见性和过期回调，见 [Index.ets](../entry/src/main/ets/pages/Index.ets)。

### 3. 理解数据方向与生命周期

| 数据 | 路径 |
| --- | --- |
| 远端输出 | `SshPort.bind` 注册的原生回调 → `TerminalSink.write` → VT 解析和绘制 |
| 触屏按键、输入法、粘贴 | `TerminalView.onInput` → `sshkit.write` → PTY |
| 终端协议应答 | `TerminalSource.reply` → `SshPort.write`，无需 ArkTS 再发一次 |
| 网格变化 | `TerminalSource.resize(columns, rows)` → `SshPort.resize`，单位为列、行，不是像素 |
| 文件数据 | `SshFiles` → 独立传输通道，不经过 PTY |

`attachSsh(context, port())` 需要当前 XComponent 的加载上下文和原生 SSH 端口，不能用 Ability 上下文或普通对象代替。示例校验 `TerminalPort.version === 3`。`SshPort` 没有对应的版本字段，因此两个头文件与二进制必须配套。

销毁 Surface 会停止渲染线程、解绑输出并释放当前 VT 状态。解绑不等于主动断开 SSH，重新挂载也不等于恢复历史屏幕。若切换页面需要保留原画面，应保留终端实例和 Surface，并验证宿主导航行为；应用锁定、切换账号等需要清理的场景应显式结束会话并移除旧终端。不要记录终端输入、输出、凭据或带授权信息的本地 URI。

### 4. 按需接入本地文件命令

`onFileCommand` 和 `onPathComplete` 是可选回调。`push` / `pull` 的文件选择、`tk://` 临时引用、目标覆盖和路径缓存由示例应用的 [FileCommands.ets](../entry/src/main/ets/FileCommands.ets) 与 [PathCompletion.ets](../entry/src/main/ets/PathCompletion.ets) 实现，不是服务器命令，也不是 HAR 自动提供的文件管理器。

要复用该行为，为每次就绪的连接创建一份 `FileCommands`；把 `execute(command, reporter)` 和 `complete(command, current)` 分别接到上述回调，连接结束后丢弃该实例。每次选择器或确认框返回后复核连接代次。对系统选择器授权的非空下载目标，先下载到空缓存文件，校验成功后再写回，不要直接把非空 fd 传给 `download`。
