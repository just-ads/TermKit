# @just-ads/ssh-terminal

在 ArkUI 页面中嵌入单会话 `SshTerminal` 或多标签双窗 `SshWorkspace`。组件负责连接、主机指纹确认、键盘输入和文件传输。每个组件使用独立的控制器。支持 HarmonyOS API 12 及以上、`arm64-v8a`。

## 本地安装

尚未发布到 OHPM。按[构建说明](https://github.com/just-ads/TermKit#从源码构建)生成三个 HAR。将 `sshterminal.har`、`termkit.har` 和 `sshkit.har` 一起放入宿主工程的 `entry/libs/`。

在应用模块 `entry/oh-package.json5` 的 `dependencies` 中添加：

```json5
"@just-ads/ssh-terminal": "file:./libs/sshterminal.har"
```

在**工程根目录**的 `oh-package.json5` 中合并以下配置，让组件的两个版本依赖指向本地文件：

```json5
{
  "overrides": {
    "@just-ads/termkit": "file:./entry/libs/termkit.har",
    "@just-ads/sshkit": "file:./entry/libs/sshkit.har"
  }
}
```

在工程根目录执行 `ohpm install`。在应用模块 `module.json5` 的 `module.requestPermissions` 中添加 `{ "name": "ohos.permission.INTERNET" }`。无需配置 CMake 或单独安装 `libsession.so`。

## 在其他业务中复用底层库

宿主模块只声明 `@just-ads/ssh-terminal`。组合包直接导出两个底层包的公开 API，不内嵌第二套 SSH 或终端引擎。发布前仍需按上文提供三个本地 HAR。独立编译的其他模块也要声明自己导入的包，不能依赖 `entry` 的导入可见性。

```ts
import { createClient, TerminalSession } from '@just-ads/ssh-terminal'

const client = createClient()
const terminal = new TerminalSession()
// 两个对象互相独立，不会自动接入工作区。业务结束后分别释放：
client.dispose()
terminal.dispose()
```

`client.disconnect()` 仅断开连接，之后仍可 `connect()`；`client.dispose()` 最终释放实例，不可重用。自行创建的 `SshConnection`、`TerminalSession` 和 `TerminalViewController` 也由创建方调用 `dispose()`。工作区内部实例则随标签关闭或组件卸载释放。

## 多标签与双窗分屏

把工作区放进有确定宽高的容器。宿主负责窗口级设置（例如 `KeyboardAvoidMode.RESIZE`），并将页面显示、隐藏和返回事件传给控制器：

```ts
import { SshWorkspace, SshWorkspaceController } from '@just-ads/ssh-terminal'

@Entry
@Component
struct Index {
  private controller: SshWorkspaceController = new SshWorkspaceController()

  onPageShow(): void { this.controller.foreground() }
  onPageHide(): void { this.controller.background() }
  onBackPress(): boolean { return this.controller.back() }

  build() {
    Column() {
      SshWorkspace({ controller: this.controller, showTabs: true, enableSplit: true })
    }.width('100%').height('100%')
  }
}
```

分屏只在应用内创建双窗。切换、移动和合并标签时保留连接与终端历史。

`persist` 默认关闭。设为 `true` 可保存登录并恢复标签。同一份记录不能同时用于多个工作区。

### 工作区控制器

挂载后调用。持久化工作区要等布局恢复完成，可在挂载前设置 `controller.onTabsChange` 接收首批标签。

| 接口 | 行为 |
| --- | --- |
| `open({ title?, host, port?, username, password })` | 新建标签并发起连接，返回标签 ID；未能开始时返回空串。返回 ID 不代表认证成功。 |
| `disconnect(id)` / `connect(id, options)` | 断开但保留标签和登录记录，或在空闲标签上发起连接。 |
| `activate(id)` / `focus(windowId)` | 选中指定标签，或将焦点交给 `'first'`、`'second'` 窗口。 |
| `split(id, 'right' 或 'bottom')` / `merge()` | 将标签移到新窗口，或合回单窗。只有一个标签时，原窗口补一个登录页。 |
| `move(id, windowId)` | 在已有的两个窗口之间移动标签。 |
| `write(id, data)` | 向指定标签写入，返回是否入队。 |
| `close(id)` / `closeAll()` | 返回 `Promise<boolean>`。直接关闭，不弹确认框。持久化模式下也会删除对应登录记录，保留主机指纹；批量关闭失败时可能已有部分标签关闭。 |

自定义标签栏时传 `showTabs: false`，用 `tabs()` 获取 `SshTabSnapshot[]`，再通过 `onTabsChange` 更新界面。快照包含 `id`、`title`、`windowId` 和 `active`，其中 `active` 表示焦点窗口的选中标签。`enableSplit: false` 禁用分屏，`showShortcuts` 和 `enableFileTransfer` 分别控制快捷栏与文件传输。

## 单会话页面

```ts
import { SshController, SshTerminal } from '@just-ads/ssh-terminal'

@Entry
@Component
struct Index {
  private controller: SshController = new SshController()
  @State private password: string = ''

  build() {
    Column() {
      Row() {
        TextInput({ placeholder: 'SSH 密码', text: this.password })
          .type(InputType.Password)
          .layoutWeight(1)
          .onChange((value: string) => { this.password = value })
        Button('连接').onClick(() => {
          this.controller.connect({
            host: 'server.example.com', port: 22,
            username: 'alice', password: this.password
          })
          this.password = ''
        })
        Button('断开').onClick(() => { this.controller.disconnect() })
      }
      SshTerminal({
        controller: this.controller,
        showShortcuts: true,
        enableFileTransfer: true
      }).layoutWeight(1).width('100%')
    }.width('100%').height('100%')
  }
}
```

替换示例主机和用户名。首次连接时，通过独立可信渠道核对主机指纹后再确认。建议将宿主窗口的键盘避让模式设为 `KeyboardAvoidMode.RESIZE`。

- `connect(options): boolean`：在组件的 `onAppear` 或之后调用。端口默认 `22`。返回 `true` 仅表示开始连接，不代表认证成功。重新连接会替换现有会话。
- `write(data): boolean`：连接就绪后调用，例如 `this.controller.write('pwd\n')`。返回值表示输入是否已入队，不代表命令执行结果。
- `disconnect(): void`：取消连接或断开会话。卸载组件也会释放会话。不要将同一个控制器同时绑定到多个组件。

### 传入连接参数并在 `onAppear` 自动连接

宿主向 `SshPane` 传入控制器和连接参数：

```ts
import { SshConnectOptions, SshController, SshTerminal } from '@just-ads/ssh-terminal'

@Component
export struct SshPane {
  @Require controller: SshController
  @Require options: SshConnectOptions

  build() {
    SshTerminal({ controller: this.controller })
      .width('100%').height('100%')
      .onAppear(() => {
        // 必须在 SshTerminal 挂载后调用；返回 true 仅表示开始连接
        this.controller.connect(this.options)
      })
  }
}

@Entry
@Component
struct HostPage {
  private controller: SshController = new SshController()
  // 实际项目中从密码输入框或安全存储读取，不要硬编码或提交到仓库
  private options: SshConnectOptions = {
    host: 'server.example.com', port: 22,
    username: 'alice', password: '从安全来源获取'
  }

  build() {
    Column() {
      SshPane({ controller: this.controller, options: this.options })
    }.width('100%').height('100%')
  }
}
```

### 同页多个独立终端

复用 `SshPane`，为左右终端分别绑定控制器。两者共享底层库，连接互不影响。

```ts
@Entry
@Component
struct MultiPage {
  private left: SshController = new SshController()
  private right: SshController = new SshController()
  private leftOptions: SshConnectOptions = {
    host: 'left.example.com', username: 'alice', password: '从安全来源获取'
  }
  private rightOptions: SshConnectOptions = {
    host: 'right.example.com', username: 'bob', password: '从安全来源获取'
  }

  build() {
    Column() {
      Row() {
        SshPane({ controller: this.left, options: this.leftOptions })
          .layoutWeight(1).height('100%')
        SshPane({ controller: this.right, options: this.rightOptions })
          .layoutWeight(1).height('100%')
      }.width('100%').layoutWeight(1)

      Row({ space: 8 }) {
        Button('左端执行 pwd').onClick(() => { this.left.write('pwd\n') })
        Button('右端执行 whoami').onClick(() => { this.right.write('whoami\n') })
        Button('断开左端').onClick(() => { this.left.disconnect() })
        Button('断开右端').onClick(() => { this.right.disconnect() })
      }.width('100%').padding(8)
    }.width('100%').height('100%')
  }
}
```

为每个终端指定宽高，避免放入高度不受限的 `Scroll`。密码从输入框或安全存储获取，不写入源码或日志。

## 上传与下载

`SshTerminal` 需设置 `enableFileTransfer: true`，`SshWorkspace` 默认开启。快捷栏入口要求 `showShortcuts: true`。

点击快捷栏的 **TermKit** 进入本地命令行。输入 `push` 并回车，选定文件后补上远端目录，例如 `/tmp/`。输入 `pull /tmp/demo.txt` 并回车，选择本机保存位置。可用 `Tab` 补全远端路径。点击 **SSH** 返回远端 Shell。

本库采用 Apache-2.0 许可证。
