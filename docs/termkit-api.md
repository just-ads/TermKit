# TermKit 终端 API

[API 总览与桥接示例](api.md) · [SSHKit API](sshkit-api.md)

公开入口为 [termkit/Index.ets](../termkit/Index.ets)。`TerminalView` 是 ArkUI 自定义组件，负责显示终端、处理用户输入和本地命令。它不创建网络连接，不自动执行命令，也不提供用于逐包写入远端输出的 ArkTS 属性。

```ts
import { TerminalView, FileCommandHandler, PathCompleter, LocalCommandResult, TransferReporter } from 'termkit'
```

## TerminalView

将组件放在具有确定宽高的容器中。网格根据可见区域计算，键盘改变可用高度时会通知原生数据源调整行列。当前只支持一个活动终端。

| 参数 | 类型与默认值 | 用法 |
| --- | --- | --- |
| `onReady` | `(context: Object, showKeyboard: () => void) => void`，可选 | XComponent 加载后传出原生端口所在的上下文和唤起键盘的函数。此时不代表 SSH 已就绪。 |
| `onInput` | `(data: string) => void`，可选 | 接收要发往远端的输入。省略时不接入输入法、粘贴与快捷栏，可用于只读展示。 |
| `showShortcuts` | `boolean`，默认 `false` | 为 `true` 且提供了 `onInput` 才显示快捷栏。 |
| `keyboardVisible` | `boolean`，默认 `true` | 由宿主同步系统键盘状态。为 `false` 时清除单次 Ctrl 状态，不负责弹起键盘或隐藏快捷栏。 |
| `vimMode` | `boolean`，默认 `false` | 选择初始 CLI / Vim 布局。用户可手动切换；宿主改变此值会重置手动切换状态和 Ctrl，不向远端发送切换命令。 |
| `onFileCommand` | `FileCommandHandler`，可选 | 在本地命令区提交 `push` 或 `pull` 时调用。未提供则显示命令说明。 |
| `onPathComplete` | `PathCompleter`，可选 | 在本地文件命令行末按 Tab 时请求路径补全，普通命令名补全不需要宿主处理。 |

### 输入和选择

- `onInput` 的 `data` 是需要发送的完整片段，不一定是一个字符。包含回车、控制字符、方向键转义序列或已按当前终端模式编码的粘贴文本。原样发送，不要再追加换行、重复包装粘贴或本地回显。
- 点击终端可唤起键盘。宿主可以将 `showKeyboard` 绑定到独立按钮，让用户在键盘收起后重新打开。不要在终端销毁后继续调用旧函数。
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

不使用 SSHKit 时，宿主可以自行编写 N-API 桥接，从 `onReady` 的 `context.terminalPort` 取得 `napi_external`，校验 `TerminalPort.version === 3` 后在加载回调中调用 `attach(source)`。仅使用与二进制配套的 [TerminalPort.h](../termkit/src/main/cpp/include/TerminalPort.h)，不要在 ArkTS 中构造指针或自行复制结构体布局。

| 原生回调 | 调用约定 |
| --- | --- |
| `start(TerminalSink sink)` | 渲染线程启动数据源。保存借用的 sink，异步接收数据，不要在此阻塞读网络。 |
| `sink.write(sink.context, data, size)` | 将远端原始字节送入 VT。调用同步消费这段内存，长度按字节计，不按 NUL 截断，也不要求分片落在完整字符边界。 |
| `resize(columns, rows)` | 数据源启动后及网格变化时调用，异步排队调整 PTY。不要把宽高像素当作行列数。 |
| `reply(data, size)` | 把 VT 生成的协议应答发回数据源，不能回灌给 `sink.write`。异步发送前复制字节。 |
| `frameBegin()` / `frameEnd()` | 可选帧处理回调，不需要可置空。不是物理屏幕呈现时间。 |
| `stop()` | 解除绑定并等待所有写入者退出。返回后不得再访问 sink 或其上下文。 |

`start` / `stop` 由渲染线程调用，不要直接操作 ArkUI，也不要等待 UI 线程同步执行回调。普通用户按键仍由 `onInput` 交给宿主处理。现成的对接实现见 [Session.cpp](../entry/src/main/cpp/Session.cpp)。
