# SSHKit API

[API 总览](api.md)

从 `@just-ads/sshkit` 导入。**每条并行连接使用一个独立实例**，各实例共享 libssh2 初始化，但连接和工作线程相互独立。按需选择：

- 需要主机指纹确认流程和前后台管理：使用 `SshConnection`，按需指定登录记录。
- 宿主自行管理凭据、信任记录和生命周期：调用 `createClient()` 创建客户端，最终调用 `client.dispose()` 释放。仅断开连接用 `client.disconnect()`，之后仍可 `connect()`。

不再导出全局会话操作函数。高层使用 `session.write(data)`、`session.port()` 和 `session.files`，最终销毁时调用 `session.dispose()`。宿主需声明 `ohos.permission.INTERNET`。不要记录密码、私钥、口令或终端输入。

## SshConnection：管理连接

```ts
new SshConnection(context, onClosed, onWarning, backgroundSeconds, profileId)
```

| 参数 | 约定 |
| --- | --- |
| `context: () => common.UIAbilityContext` | 返回当前 Ability 上下文，用于读写主机指纹。 |
| `onClosed: () => void` | 非空闲会话停止时同步调用，包括连接失败和主动断开。此时尚未调用底层断开，也尚未回到 `idle`；用于清理关联状态，不要在此重连或抛错。 |
| `onWarning: (message: string) => void` | 保存登录或记录私钥自动重试暂停状态失败时通知。保存失败不代表连接失败。 |
| `backgroundSeconds?: number` | 默认 `600` 秒；`0` 立即停止，`-1` 不设保留期限。其他值须为 `1` 至 `2147483` 的整数，否则抛出 `RangeError`。不保证系统会让进程常驻。 |
| `profileId?: string` | 省略即临时会话，不读写已保存登录。显式传 `'default'` 沿用原有单登录记录；其他 ID 各自保存独立记录。若沿用默认后台时限，第 4 项传 `undefined`。 |

### 表单与连接流程

`SshConnection` 使用 `@Observed`。页面首次可见时调用 `foreground()`；若要预填自有表单并阻止自动恢复，先设 `edited = true`。用户编辑连接字段时也要设置此标志。除表单字段和 `edited` 外，将下列状态视为只读。

1. 在 `phase === 'idle'` 且 `!busy && !saving && !blocked` 时填写 `host`（主机名或 IP，不带协议、端口和路径）、`portText`（默认 `'22'`，1–65535）和 `user`。
2. 默认密码模式，填写非空 `password`。切换用 `selectAuth(useKey: boolean): void`，不要直接修改 `useKey`。切换会清空密码、已选私钥和口令。
3. 私钥模式先 `await importPrivateKey(uri)`，再填写 `passphrase`（无口令则留空）。导入会清空旧输入；提供有读取权限的文件 URI，文件须为不超过 8192 字节的 OpenSSH 或 PEM 文本私钥，不接受公钥。检查 `keySelected` 和 `message`，导入成功不代表能解锁或通过认证。
4. 调用 `submit(): void`，观察 `phase` 和 `message`，不要把方法返回当作已连接。`connecting` 表示正在建立连接；`verify` 时展示 `fingerprint`，**打开确认框时**保存 `generation`，通过独立可信渠道核对后调用 `await trust(保存的代次)`。拒绝用 `stop('')`。不要在用户点击时重新取代次，以免确认另一条连接。
5. 仅 `ready` 表示可交互，此时可用 `files: SshFiles`。停止后回到 `idle`；若 `blocked` 为真，按 `message` 提示处理，不要强制复位。

### 登录记录与信任边界

- `profileId` 限 1–32 位英文字母、数字、下划线或连字符。同一 ArkTS 运行时内，一个 ID 只能由一个未 `dispose()` 的实例占用，重复构造会抛错。并行连接同一主机可用不同 ID 或临时会话。不要跨运行时并发管理同一登录记录或主机信任。
- 仅指定 `profileId` 时，才会恢复已保存登录，并在 `ready` 后自动尝试保存新登录或更新口令。Asset Store 中的记录包含连接信息、认证材料和对应指纹，限设备解锁时访问、不同步。新记录保存失败时旧记录可能仍在。包括临时会话在内，主机指纹按主机和端口共享，不按登录记录隔离。
- 读取登录记录、打开指纹库和持久化指纹是异步操作。`stop('')` 后，迟到的读取结果不会启动连接，已发起的指纹保存可能完成，但不会继续认证。宿主的文件选择器等异步回调应同时核对原连接实例、`generation` 和所需阶段，不能只看代次数字。
- `hasLogin`、`hasSavedKey` 和 `canUseSaved` 用于表单提示。密码留空或未另选私钥时，`submit()` 可尝试复用同模式记录；仍会核对主机、端口文本、用户名和指纹。导入失败不会退回已保存私钥。私钥认证失败后 `keyRejected` 为真，暂停自动尝试；手动重试时重新填写口令或更换私钥，不会自动改用密码。
- 指纹按规范化主机和端口保存在 Preferences 中，同一目标的用户共享信任。`trust(id: number): Promise<void>` 仅接受当前待确认代次，先持久化指纹再允许认证。已知指纹变化时断开，不提供直接覆盖入口。
- `forget(): Promise<boolean>` 仅在空闲且不忙时执行，只删除当前 `profileId` 对应的登录记录，**保留主机指纹**。清理完成（含记录已不存在）返回 `true`，失败或跳过（含未指定 `profileId`）返回 `false`。关闭需清理登录的标签时，先 `stop('')`，待 `!busy` 后检查 `await forget()` 的结果，再决定是否销毁实例。

### 生命周期

多标签宿主在首次 `foreground()` 前对非活动标签调用 `setSelected(false)`。应用进出前后台时对所有标签调用 `foreground()` / `background()`，切换标签时只更新选中状态。

自动恢复要求应用在前台、标签已选中、连接空闲且 `!busy && !saving && !blocked`，并且未暂停、未编辑。已失效的保存私钥不会自动重试。自动读取登录或指纹完成时若标签未选中或应用在后台，不会启动原生连接。此时若已进入 `connecting` 等待读取指纹，直接回到 `idle`，不调用 `onClosed`。

| 方法 | 行为 |
| --- | --- |
| `setSelected(selected: boolean): void` | 默认选中。仅从未选中变为选中时尝试自动恢复。切出不启动后台计时，不中止已启动的连接、手动连接、指纹确认或传输。 |
| `foreground(): void` | 回前台时尝试自动恢复。若连接仍为 `ready`，触发探测；随后 30 秒内就绪会话收到 `error` 时仅在选中且符合自动恢复条件时重试，正常 `closed` 不触发此重试。 |
| `background(): void` | 非空闲连接按构造参数计时，到期停止；回前台也会检查是否过期。超时停止不等于禁止下次自动恢复。 |
| `stop(reason: string): void` | 空闲且不忙时无操作。主动断开传 `''`，清除输入并暂停自动恢复，也可使尚未完成的登录读取或私钥导入失效；非空原因用于显示消息，不会因此设置暂停。不会删除保存的登录。 |
| `dispose(): void` | 最终销毁时清理计时和输入、停止会话。不要复用该实例，也不要用它代替临时退后台。 |

## 底层会话与终端 I/O

```ts
import { createClient, SshClient } from '@just-ads/sshkit'

const client: SshClient = createClient()
```

**指纹核验后才向服务器认证，不等于核验后才从本机读取密码。** `client.connect` 要求启动时提供 `secret`，`client.confirm()` 不接收新凭据。如果宿主规定核验通过前连本地凭据都不能读取，当前接口不能满足该要求。原生连接还会发送 SSH 心跳，公开 API 不能单独关闭心跳；`backgroundSeconds` 控制会话保留时间，不是心跳开关。

`client.connect` 的方法签名：

```ts
connect(host: string, port: number, user: string, secret: string,
  knownFingerprint: string, notify: (state: string, detail: string) => void,
  privateKey?: string): void
```

启动新连接只取消同一客户端之前的会话。参数或启动错误可同步抛出；后续状态异步通知。`port` 为 1–65535 的整数；按 UTF-8 字节计，主机和用户名各 1–1024，`secret` 最多 65536，指纹最多 256。密码认证只传前六项，`secret` 为密码；私钥认证第七项传私钥**内容**（1–8192 字节），`secret` 为口令或空串。不要显式传 `undefined` 作为第七项。

| `state` | `detail` 与处理方式 |
| --- | --- |
| `verify` | `knownFingerprint` 为空时返回服务器的 `SHA256:` 指纹。认证前最多等待 120 秒，核对并按宿主策略保存后调用 `client.confirm()`，拒绝则调用 `client.disconnect()`。 |
| `changed` | 返回与已知值不符的服务器指纹；本次连接终止，不可用 `client.confirm()` 放行。 |
| `ready` | 已建立交互会话。通知不是终端输出流。 |
| `keyRejected` | 私钥读取、解锁、签名兼容性或公钥认证失败，`detail` 为说明；本次连接已终止。 |
| `error` / `closed` | 连接出错或关闭。错误说明用于展示，不要解析文案判断状态。 |

`client.confirm()` 和 `client.disconnect()` 操作的是**该客户端的当前会话**，不接收连接 ID。宿主要为回调和确认框保留对应客户端和连接代次，取消或切换时立即作废旧代次，不要依赖收到关闭通知才清理。

- `client.write(data: string): boolean`：将输入加入当前会话队列。未就绪或超过队列剩余容量（总计 1 MiB）会返回 `false`；`true` 不表示远端已执行。
- `client.port(): Object`：与 `session.port()` 一样，仅在 `ready` 时获取当次连接的原生 `SshPort` v3，不是 TCP 端口号。每条连接同时只能由一个端口独占绑定。原生侧先 `retain` 再 `claim`，成功后才能 `resize`、`bind` 或 `write`。只有持有绑定的端口能解绑，解绑后须重新调用 `client.port()` 或 `session.port()` 获取新端口。重连时将新端口与新 `TerminalSession` 配对。详见[桥接说明](api.md)。
- `client.probe()` 探测当前连接。`client.disconnect()` 断开后可再次连接；`client.dispose()` 永久释放客户端，不可复用。

## SshFiles：目录与文件传输

高层使用 `session.files`；底层使用同一客户端的 `client.startFile` 和 `client.cancelFile`。文件操作复用 SSH 会话，不另行登录。**每条连接同时只允许一个文件任务**，并发提交不会排队；不同连接可并行执行文件任务。

```ts
import { SshConnection, FileEntry, FileProgress, FileResult, FileTask } from '@just-ads/sshkit'

async function listRoot(connection: SshConnection): Promise<FileEntry[]> {
  const result: FileResult = await connection.files.list('/').result
  return result.entries
}

function startUpload(connection: SshConnection, remotePath: string, sourceFd: number,
  update: (progress: FileProgress) => void): FileTask {
  return connection.files.upload(remotePath, sourceFd, { onProgress: update })
}
```

保留 `startUpload` 返回的 `task` 供取消按钮调用 `task.cancel()`；在调用方用 `try/catch` 等待 `await task.result`，在 `finally` 中关闭自己打开的文件。不要直接 `await task`。

| 方法（均返回 `FileTask`） | 参数要求 |
| --- | --- |
| `list(path: string, options?: FileOptions)` | 列出一级目录，不含 `.`、`..`，最多 10000 项。 |
| `upload(path: string, fd: number, options?: UploadOptions)` | `path` 为远端目标文件，`fd` 为本地可读普通文件，从偏移 0 读取。传输期间不要修改源文件。 |
| `download(path: string, fd: number, options?: FileOptions)` | `path` 为远端源文件，`fd` 为本地可写、非追加、长度为 0 的普通文件。建议新建临时文件，成功后再交付；失败或取消可能留下部分内容。 |

远端路径必须是绝对路径，UTF-8 总长不超过 4095 字节，每段不超过 255 字节；不含 NUL、内部空段、`.` 或 `..`。仅列目录允许根路径和末尾 `/`。本地 `fd` 由调用方授权、打开和关闭。库在方法返回前复制 `fd`，在该连接的工作线程检查文件类型、权限和长度，检查通过后才发起远端文件请求。请通过 `task.result` 处理失败，取消后也要等待任务结束再清理目标文件。

### 传输策略与覆盖

`FileOptions` 接受 `mode?: FileMode` 和 `onProgress?: (progress: FileProgress) => void`。`FileMode` 有三种：

- `'sftp'`（默认）：只用 SFTP。
- `'allowExec'`：仅 SFTP 返回 `UNAVAILABLE` 时回退到 SSH exec，不因文件权限、路径或普通传输错误回退。
- `'exec'`：直接在远端执行 shell 命令，依赖远端工具。仅在宿主允许执行命令时启用后两种模式。

`UploadOptions` 另有 `overwrite?: boolean`，默认 `false`。已有普通文件返回 `EXISTS`；经用户确认后重新提交并设为 `true`，只允许替换普通文件，不允许覆盖目录或符号链接。先写远端临时文件并核对长度，再提交；不是内容哈希校验。SFTP 替换要求服务端支持 POSIX rename 扩展，exec 替换要求 `mv -fT`，不支持时不会先删除旧文件。提交期间断线应先核对远端结果再重试。

### 进度、取消与失败

- `FileProgress`：`backend: string` 是实际使用的 `sftp` 或 `exec`；`done: number`、`total: number` 按字节计，`total === -1` 表示未知。仅在 `total > 0` 时计算比例。回调会限频、合并，可能没有最后一次通知；字节传完不代表提交成功。
- `FileTask.result: Promise<FileResult>`：成功结果含上述进度字段和 `entries: FileEntry[]`。目录项有 `name: string`、`type: string`（`file`、`directory`、`link`、`other`）、`size: number`（字节，未知为 `-1`，exec 列目录不提供大小）。
- `FileTask.cancel(): boolean`：`true` 表示已接受取消请求，仍须等待 `result`；已进入提交、已取消或已结束时可能返回 `false`。取消不是回滚。
- 启动失败、传输失败和取消均通过 `result` 拒绝。按错误的 `code` 分支并保留未知错误处理。`FileError` 继承 `Error`，有只读 `code: string`；原生启动错误也可能是带 `code` 的普通 `Error`，不要只用 `instanceof FileError` 判断。

| `code` | 含义或处理 |
| --- | --- |
| `NOT_READY` / `BUSY` | 会话未就绪或任务无法启动 / 已有文件任务。 |
| `INVALID_ARGUMENT` / `INVALID_PATH` | 检查参数、模式或远端路径。 |
| `NOT_FOUND` / `DENIED` | 找不到目标 / 访问或通道请求被拒。 |
| `EXISTS` / `NOT_REGULAR` | 目标已存在（下载时也可能是本地文件非空）/ 目标不是普通文件。 |
| `UNAVAILABLE` / `UNSUPPORTED` | 后端不可用 / 缺少所需能力或不支持该操作。 |
| `LOCAL_IO` / `REMOTE_IO` | 本地文件描述符、读写或长度异常 / 远端操作失败。 |
| `LIMIT` / `PROTOCOL` | 条目、名称或大小超限等 / 协议或响应格式异常。 |
| `DISCONNECTED` / `CANCELLED` | 连接中断 / 任务已取消。 |
