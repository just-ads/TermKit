# TermKit 终端 API

[API 总览与桥接示例](api.md) · [SSHKit API](sshkit-api.md)

公开入口为 [termkit/Index.ets](../termkit/Index.ets)。`TerminalView` 是 ArkUI 自定义组件，负责显示终端、处理用户输入和本地命令。它不创建网络连接，不自动执行命令，也不提供用于逐包写入远端输出的 ArkTS 属性。

```ts
import { TerminalSession, TerminalView, FileCommandHandler, PathCompleter, LocalCommandResult, TransferReporter } from '@just-ads/termkit'
```

## TerminalSession

宿主为每个连接代次创建并持有一个 `new TerminalSession()`，不要在每次构建视图时重新创建。

- **首次挂载**：创建原生 VT。只在第一次 `onReady` 中绑定数据源，参见[SSH 接入示例](api.md#接入交互式-ssh)。
- **卸载与重挂**：卸载仅停止绘制，会话继续接收和解析字节并发送协议应答。重挂同一实例保留画面、滚动历史、阅读行、最后的网格尺寸和本地命令状态（含草稿、历史、传输进度和取消操作），再按可用区域调整。选区、输入法、未确认粘贴和未完成的路径补全不保留。
- **连接结束或安全清理**：调用 `session.dispose()` 释放数据源和 VT。此操作幂等且永久，不会断开 SSH。新连接必须使用新实例。

## TerminalViewController

每个窗口创建一个 `TerminalViewController`。它维护有序会话列表和一个活动会话，提供该窗口专用的 `surface`。宿主绘制标签栏，管理 SSH 连接和会话的最终释放。

```ts
import { TerminalSession, TerminalViewController } from '@just-ads/termkit'

const windowA = new TerminalViewController()
const first = new TerminalSession()
const second = new TerminalSession()
windowA.addSession(first)   // 空窗口自动显示第一个会话
windowA.addSession(second)  // 仍然显示 first
windowA.activate(second)
windowA.removeSession(second) // 回到 first，second 仍可使用
```

| 接口 | 行为 |
| --- | --- |
| `new TerminalViewController(onChange?: () => void)` | 列表或活动项实际改变后同步通知一次。宿主可在回调中更新 ArkUI 状态，初始创建不通知。 |
| `sessions`、`activeSession` | 分别返回列表副本和活动会话；空窗口的活动项是 `undefined`。 |
| `addSession(session)` | 追加会话。已释放、已归属任一窗口或仍挂载在独立视图上的会话不能加入。 |
| `activate(session)` | 仅允许激活本窗口成员。重复激活当前项无操作。 |
| `moveSession(session, target)` | 将成员移到另一 `TerminalViewController` 的列表末尾，在目标窗口显示并聚焦。源窗口移出活动项时按右邻、左邻补位。 |
| `focus()`、`hasFocus` | 让本窗口取得终端输入焦点、读取当前焦点状态。空窗口或已释放的控制器不能聚焦。聚焦本身不弹出键盘。 |
| `removeSession(session): boolean` | 移出成功返回 `true`。移出活动项优先显示右邻，没有右邻则显示左邻；移出非活动项不改变显示。 |
| `dispose()` | 清空列表并解除绑定，可重复调用。之后不能再加入或激活会话。 |

按[多标签共用画布](#多标签共用画布)放置固定画布，底层 `TerminalSurface.controller` 和上层 `TerminalView.surface` 均传入 `windowA.surface`。用活动会话的稳定标识作为上层视图的键，活动项为空时移除上层视图。控制器已自动准备目标画面，无须手动调用 `prepare()`。

`removeSession()` 和控制器的 `dispose()` 都不会销毁 VT 或断开 SSH。反过来，直接调用 `session.dispose()` 会将该会话从窗口移出，并按相同规则选择相邻项。

### 跨窗口移动与输入焦点

```ts
const windowB = new TerminalViewController()
windowA.moveSession(first, windowB) // 移动已有会话，不再创建或绑定 SSH 数据源
```

移动前检查两个窗口均未释放、目标不是源窗口、会话属于源窗口。校验失败会抛出异常，不改变归属。移动后，两个窗口的 `onChange` 各触发一次，此时列表和焦点已更新。宿主回调抛错不会回滚移动。请按会话而不是窗口保存连接、传输任务和本地命令回调。重挂时仅更新键盘回调，不重复绑定数据源。

`activate()` 只切换本窗口显示的标签，`focus()` 只切换输入目标；单独改变焦点不触发 `onChange`。同一 ArkTS 运行时内，触摸终端会取得焦点，失焦的窗口仍可绘制。失焦会清除单次 Ctrl、撤销旧输入法和未确认的粘贴。宿主的键盘按钮应先对目标窗口调用 `focus()`，再调用当前视图 `onReady` 提供的 `showKeyboard()`，未聚焦的受管窗口不会响应旧键盘回调。

## TerminalView

将组件放在具有确定宽高的容器中。网格根据可见区域计算，键盘改变可用高度时会通知原生数据源调整行列。需要同时显示不同会话时，各自使用独立画布；不要把同一个 `TerminalSession` 同时交给两个视图。

| 参数 | 类型与默认值 | 用法 |
| --- | --- | --- |
| `session` | `TerminalSession`，必填 | 挂载期间不可原位替换。多标签可按会话创建不同的视图，共享下方的固定画布。 |
| `surface` | `TerminalSurfaceController`，可选 | 不传时视图自带画布。传入时将终端绘制到同一布局下的 `TerminalSurface`。 |
| `onReady` | `(context: Object, showKeyboard: () => void) => void`，可选 | 每次成功挂载时传出带 `terminalPort` 的会话原生包装对象（不是 XComponent 上下文）和当前视图的键盘回调。重挂只更新键盘回调。此时不代表 SSH 已就绪。 |
| `onSessionError` | `() => void`，可选 | 会话挂载失败时通知宿主。此时可重新挂载视图，不需要断开 SSH。 |
| `onInput` | `(data: string) => void`，可选 | 接收要发往远端的输入。省略时不接入输入法、粘贴与快捷栏，可用于只读展示。 |
| `showShortcuts` | `boolean`，默认 `false` | 为 `true` 且提供了 `onInput` 才显示快捷栏。 |
| `keyboardVisible` | `boolean`，默认 `true` | 由宿主同步系统键盘状态。为 `false` 时清除单次 Ctrl 状态，不负责弹起键盘或隐藏快捷栏。 |
| `vimMode` | `boolean`，默认 `false` | 选择初始 CLI / Vim 布局。用户可手动切换；宿主改变此值会重置手动切换状态和 Ctrl，不向远端发送切换命令。 |
| `onFileCommand` | `FileCommandHandler`，可选 | 在本地命令区提交 `push` 或 `pull` 时调用。未提供则显示命令说明。 |
| `onPathComplete` | `PathCompleter`，可选 | 在本地文件命令行末按 Tab 时请求路径补全，普通命令名补全不需要宿主处理。 |

### 多标签共用画布

宿主创建一个 `TerminalSurfaceController`，在 `Stack({ alignContent: Alignment.TopStart })` 底层放置固定的 `TerminalSurface({ controller: this.surface })`。上层只显示选中标签的 `TerminalView`，传入 `surface: this.surface` 和该标签自己的 `session`。两个组件的终端区域须左上对齐、同宽，覆盖画布的容器背景须透明。示例见 [SshWorkspace.ets](../sshterminal/src/main/ets/SshWorkspace.ets) 和 [ConnectionPane.ets](../sshterminal/src/main/ets/ConnectionPane.ets)。

按标签标识替换上层视图，不替换画布或控制器。同一次界面更新中，旧视图先销毁或后销毁均不会释放新会话的预绑定。物理窗口不变时复用绘制线程和 GPU 上下文，每帧单独申请并提交窗口缓冲区。选区、手势、输入和视口通知仍按视图区分。一个 `TerminalSurfaceController` 只对应一块画布，不跨窗口共用。

可选加速：切换选中项时同步调用 `this.surface.prepare(session)`，并在同一次更新中挂载该会话的视图。仅传入已经绑定数据源的目标会话，切到未连接标签时传 `undefined` 取消准备。目标有匹配的视口高度时立即开始绘制，不等输入层重新布局；其他情况按正常挂载流程处理。不要为未选中的后台会话调用此方法。

### 输入和选择

- `onInput` 的 `data` 是需要发送的完整片段，不一定是一个字符。包含回车、控制字符、方向键转义序列或已按当前终端模式编码的粘贴文本。原样发送，不要再追加换行、重复包装粘贴或本地回显。
- 点击终端可唤起键盘。宿主可以将 `showKeyboard` 绑定到独立按钮，让用户在键盘收起后重新打开。每次挂载都要替换旧回调。卸载时立即停止接收按键并丢弃未确认的粘贴；系统输入法的解绑和下次绑定按顺序执行，不需要等待解绑完成才挂载下一会话。
- 长按进入选择，拖动手柄可跨屏扩选。选择期间远端仍能输出，滑动不会自动退出选择。轻点终端或成功复制可退出；复制写入本机剪贴板，不向远端发送中断信号。
- 远端粘贴通过系统粘贴按钮读取纯文本；多行先确认，危险控制字符不发送。收起键盘不会退出本地命令模式。`exit` 在本地模式只切回远端，不能用来关闭 SSH 会话。

## 本地命令回调

```ts
interface LocalCommandResult {
  message: string
  input?: string
}

interface TransferReporter {
  start: (upload: boolean, name: string, cancel: () => boolean) => void
  progress: (done: number, total: number) => void
}

type FileCommandHandler = (command: string, reporter: TransferReporter) => Promise<LocalCommandResult>
type PathCompleter = (command: string, current: () => boolean) => Promise<LocalCommandResult>
```

### 执行文件命令

`command` 是原始单行文本，可能含空格、中文、路径和上传引用。不要按空格直接拆开文件名，不要把命令交给远端 Shell。`help`、`clear`、`exit` 和命令历史由组件处理。历史最多 50 条，本地输出最多 100 行，键入内容上限为 4096 个 UTF-16 代码单元。

| 返回值 | 本地命令区的行为 |
| --- | --- |
| `{ message: '上传完成。' }` | 追加结果，不自动输入下一条命令。 |
| `{ message: '', input: 'push tk://a8f31234/项目 备份.zip ' }` | 回填完整命令并将光标移到末尾。示例引用须由宿主先登记，末尾空格供继续输入目标。 |
| `{ message: '' }` | 不追加提示，不改变现有草稿。 |

文件命令执行中禁止重复提交。异步返回时，若用户已输入新内容，组件把建议回填的内容作为一行输出，不覆盖新草稿。回调抛错时组件只显示通用失败提示；可以预期的错误建议返回明确的 `message`。

### 进度与取消

1. 创建任务后调用 `reporter.start(upload, name, cancel)`。上传传 `true`，下载传 `false`。只展示文件名，不传本机授权 URI。只打开文件选择器、没有创建任务时不必调用。
2. `start` 后才能调用 `reporter.progress(done, total)`，单位为字节。总量未知时传 `-1`；总量大于零时组件显示百分比，并根据速度估算剩余时间。重新开始一次传输需要再次调用 `start`。
3. 点击取消后调用 `cancel()`。返回 `true` 只代表已接受请求，返回 `false` 表示当前无法取消。两种情况都要等任务实际结束再让 `onFileCommand` 返回结果；不要提前关闭文件或把取消请求当作取消成功。

切回 SSH 只隐藏本地进度，不取消正在运行的文件任务。视图销毁后组件会忽略过期回调，但宿主仍应管理任务、关闭文件并释放临时资源。

### 路径补全

`current()` 表示此次请求是否仍对应当前输入。异步查询后再检查一次；用户继续输入、移动光标、离开本地模式或视图销毁时旧请求会失效。它不能替代宿主的 SSH 会话代次检查。

补全返回的 `input` 是**完整命令行**而不是新增后缀。省略该字段可只展示候选项；没有匹配时返回 `{ message: '' }`。不要发送 Tab 到远端，也不要用补全结果自动执行命令。

## 自定义原生数据源

不使用 SSHKit 时，宿主可以自行编写 N-API 桥接，在首次 `onReady` 中从 `context.terminalPort` 取得 `napi_external`，校验 `port->version == 4` 后调用 `port->attach(port, source)`。端口只在回调期间借用，不得保存。每个会话只绑定一个源；成功后所有权转给会话，失败时由宿主清理。仅使用与二进制配套的 [TerminalPort.h](../termkit/src/main/cpp/include/TerminalPort.h)，不要在 ArkTS 中构造指针或自行复制结构体布局。

| 原生回调 | 调用约定 |
| --- | --- |
| `start(TerminalSink sink)` | 有可用网格后才启动。保存借用的 sink，异步接收数据，不要在此阻塞读网络。 |
| `sink.write(sink.context, data, size)` | 将远端原始字节送入 VT。调用同步消费这段内存，长度按字节计，不按 NUL 截断，也不要求分片落在完整字符边界。 |
| `resize(columns, rows)` | 可能早于 `start`。异步排队调整 PTY，不要把宽高像素当作行列数。 |
| `reply(data, size)` | 在 `sink.write` 内同步调用。把 VT 生成的协议应答发回数据源，不能回灌给 `sink.write`。异步发送前复制字节。 |
| `stop()` | 仅在会话释放时调用一次，即使未执行过 `start`。解除绑定并排空所有写入后再释放源上下文。返回后不得再访问 sink 或其上下文。 |

数据源回调首参为 `source.context`（表中省略）。不要直接操作 ArkUI，也不要等待 UI 线程同步执行回调。普通用户按键仍由 `onInput` 交给宿主处理。现成的对接实现见 [Session.cpp](../sshterminal/src/main/cpp/Session.cpp)。
