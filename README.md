<h1 align="center">
  <img src="AppScope/resources/base/media/app_icon.svg" width="72" alt=""><br>
  TermKit 与 SSHKit
</h1>

<p align="center">
  面向 HarmonyOS NEXT 的原生终端与 SSH 库<br>
  在同一个 SSH 会话里执行命令、上传和下载文件，传输时也能继续操作终端。
</p>

<p align="center">
  <a href="docs/screenshots/terminal.jpg"><img src="docs/screenshots/terminal.jpg" width="300" alt="真机界面：上方为多标签 SSH 终端，下方为 TermKit 本地命令行、上传下载结果和快捷栏"></a>
</p>

## 安装

三个库尚未发布到 OHPM 公共仓库。请[从源码构建](#从源码构建)并[配置本地 HAR](docs/api.md#构建和依赖)。

发布后，在应用模块目录按需安装：

```sh
# 直接使用 SSH 终端组件（自动引入两个底层库）
ohpm install @just-ads/ssh-terminal

# 或仅安装所需的底层库
ohpm install @just-ads/termkit
ohpm install @just-ads/sshkit
```

## 选用模块

**TermKit** 把字节流解析成可交互的终端画面，**SSHKit** 在一条 SSH 连接上提供交互式终端通道和文件传输。两者分别打包为 HAR，互不依赖。

| 需求 | 使用的库 | 接口文档 |
| --- | --- | --- |
| 显示自有字节流，支持滚动、输入、选择和复制 | `@just-ads/termkit` | [TerminalView 与原生数据源](docs/termkit-api.md) |
| 建立 SSH 连接、操作 PTY、列目录或传输文件 | `@just-ads/sshkit` | [连接、认证与文件 API](docs/sshkit-api.md) |
| 在应用中嵌入交互式 SSH 终端 | `@just-ads/ssh-terminal` | [单终端](sshterminal/README.md#单会话页面)、[多个独立终端](sshterminal/README.md#同页多个独立终端)、[多标签双窗](sshterminal/README.md#多标签与双窗分屏)、[组件 API](docs/api.md#ssh-终端组件-api) |

支持 HarmonyOS API 12 及以上、`arm64-v8a`。多个 SSH 会话可并行运行，切换标签不中断连接或文件传输。示例应用按标签保存登录信息，启动时只自动连接上次选中的标签。点击 `⋯` 可分屏、移动标签或合并窗口。

## 终端文件传输

点击快捷栏的 **TermKit**，在本地命令行输入 `push` 或 `pull`。命令在本机解析，服务器无需安装工具。传输期间可切回 SSH。

| `push` 上传到服务器 | `pull` 下载到手机 |
| :---: | :---: |
| ![真机上传进度 34%，显示速度、剩余时间和取消按钮](docs/screenshots/push.jpg) | ![真机下载进度 21%，显示速度、剩余时间和取消按钮](docs/screenshots/pull.jpg) |

**真机实测**：将 12 MiB 的 `termkit-demo.bin` 上传到远端 `/tmp/`，再下载回手机。两次传输都在同一个 SSH 会话中完成。

**上传**：输入 `push` 并回车，选择本地文件。在自动填入的临时文件引用后补上远端目录并回车，例如 `push tk://a8f31234/项目备份.zip /tmp/`。

**下载**：输入 `pull /tmp/项目备份.zip` 并回车，在系统文件选择器中指定本机保存位置。

按 `Tab` 补全远端路径。传输时显示进度和速度，文件大小已知时显示预计剩余时间。点击「取消」中止传输。

## TermKit：终端架构

TermKit 使用 **libghostty-vt** 维护字符网格、光标、样式、主屏幕、备用屏幕和滚动历史。ArkUI 负责交互，原生渲染线程通过 OH_Drawing 将画面绘制到 XComponent。历史行不会逐行创建 ArkUI 组件。

宿主为每次连接创建一个 `TerminalSession`，通过必填的 `session` 传给 `TerminalView`。后台会话继续解析输出并应答，但不绘制；重新挂载同一实例可恢复画面、历史、阅读行和最后的网格尺寸。每块画布只绘制一个活动会话，不同画布各自拥有绘制线程和绘制目标。[同一窗口的多个标签可共用固定画布](docs/termkit-api.md#多标签共用画布)，切换时复用绘制资源。连接结束时须调用 `dispose()`，SSH 断开由宿主另行处理。见[接入示例](docs/api.md#接入交互式-ssh)。

```mermaid
flowchart LR
  source[原生数据源] -->|原始字节| vt[libghostty-vt]
  vt -->|可见区域快照| render[渲染线程]
  render -->|OH_Drawing| surface[XComponent]
  scroll[ArkUI Scroll] -->|像素偏移| render
  input[输入法与快捷键] -->|onInput| source
  vt -->|协议应答| source
  render -->|网格行列数| source
```

### 解析与绘制如何协作

- **输入字节流**：数据源通过 `TerminalSink.write` 提交原始字节。VT 解析跨分片的 UTF-8 和控制序列，无需先转成 ArkTS 字符串。用户按键走独立的 `onInput` 回调，不在本地模拟远端回显。
- **生成快照**：渲染线程在锁内同步终端状态，锁外整理绘制数据。普通更新只重建发生变化的行；纯滚动且内容、网格及历史范围不变时，按历史行位置复用相邻视口的重叠部分。
- **绘制文字与光标**：同行同样式的连续 ASCII 合并绘制，非 ASCII 按字素排版。文字和光标分别绘制，但共用一份快照、滚动偏移和裁剪范围，在同一帧提交，避免移动时错位。行缓存减少的是解析和排版工作，不代表 GPU 只重画变化的像素。
- **处理滚动和键盘**：ArkUI `Scroll` 处理拖动与惯性，原生画布按像素偏移绘制，停止后对齐整行。键盘开合主要改变可见区域和终端行数，不随每次高度变化重建绘制目标。网格变化经 `resize(columns, rows)` 通知数据源。

持续输出按 VSync 合并更新；间隔至少 20 ms、大小不超过 256 字节且无积压的小块输出可直接触发绘制。空闲时渲染线程休眠。API 16 起优先使用 GPU；绘制目标失败时重建并重试一次，仍失败则当前 Surface 改用 CPU。API 12–15 直接使用 CPU。

### TermKit 性能

**多窗口切换**：在 API 26 真机上，使用两块可见画布和四条受控 SSH 会话，连续 100 次热切换均提交了对应会话的首帧，每次只记录到一次首帧提交。切换请求到目标首帧提交返回的 P95 为 **30 ms**。测试使用独立测试页，不包含长按菜单、首次连接或屏幕实际呈现耗时。

**单窗口持续输出基线**：在 API 26、`arm64-v8a` 真机上使用 GPU，固定 **48 列 × 47 行**。本地测试源每轮在 60 秒内输入 600 MB 合成 ASCII / ANSI 日志，共三轮。测试不经过 SSH，衡量的是终端处理持续输出时的绘制提交耗时。

| 轮次 | 提交帧数 | 提交速率 | P50 | P95 | P99 |
| --- | ---: | ---: | ---: | ---: | ---: |
| 1 | 3576 | 59.6 次/秒 | 10.153 ms | 12.677 ms | 15.580 ms |
| 2 | 3584 | 59.7 次/秒 | 10.083 ms | 12.670 ms | 15.302 ms |
| 3 | 3584 | 59.7 次/秒 | 10.035 ms | 12.410 ms | 15.286 ms |

计时从开始获取 VT 快照到绘制提交返回。以第一轮为例，约 99% 的帧在 15.580 ms 内完成提交。**提交返回并不意味着屏幕已经显示这一帧**，提交速率不能当作实际显示帧率。这组数据也不代表 CPU 绘制、密集中文或 Emoji 场景。

另一次滚动测试对同一份 400 行 ANSI 日志执行三次相同的滑动，只比较视口跨行的帧：

| 指标 | 未复用重叠行 | 复用重叠行 |
| --- | ---: | ---: |
| 每帧重建行数中位数 | 48 行 | 1 行 |
| 快照耗时中位数 | 2.05 ms | 0.24 ms |
| 快照到绘制提交 P95 | 8.28 ms | 6.34 ms |

## SSHKit：连接与传输架构

SSHKit 基于 **libssh2 和 OpenSSL**。各实例共享 libssh2 初始化，每个实例独立管理一条连接和一个原生工作线程。下图展示单个实例：交互式 PTY 和文件操作使用不同通道。文件内容不会写入终端，也无需占用交互式 Shell 执行传输命令。

```mermaid
flowchart LR
  host[宿主应用] -->|连接与信任决策| worker[SSH 工作线程]
  terminal[原生终端端口] <--> pty[PTY 通道]
  fd[本机文件描述符] <--> files[SFTP 或非 PTY Exec]
  pty <--> worker
  files <--> worker
  worker <-->|同一条 SSH 连接| server[服务器]
```

### 会话与通道

- **认证**：支持密码和私钥。先核验服务器主机指纹，再发起用户认证。`SshConnection` 管理主机信任，默认不读写已保存登录；传入 `profileId` 可保存和恢复对应登录，`'default'` 沿用旧记录。使用 `createClient()` 创建底层客户端时，信任决策和凭据管理由调用方负责。两种方式的凭据读取时机与限制见 [SSHKit API](docs/sshkit-api.md)。
- **交互**：`session.write(data)` 或 `client.write(data)` 将用户输入加入该实例的有界队列，工作线程向 PTY 写入；远端输出经 `SshPort.bind` 注册的原生回调交付。与 TermKit 组合时，输出直接送入 VT，不逐包经过 ArkTS。网格调整和终端协议应答也走原生接口。
- **传输**：`SshFiles` 提供 `list`、`upload`、`download`。默认仅使用 SFTP；显式选择 `allowExec` 后，才会在确认服务器缺少 SFTP 时改用独立的非 PTY Exec 通道。网络故障或权限拒绝不会触发切换。也可显式指定 `exec`。
- **文件安全**：上传先写远端临时文件，默认不覆盖同名目标，显式授权后仅替换普通文件。下载要求空的、可写且非追加模式的普通文件描述符。调用方负责本地文件授权、最终覆盖策略与失败后的清理。

### SSHKit 性能

SSHKit 对交互延迟和批量传输采用不同的调度方式。同一实例的通道相互独立，但共享同一条 TCP 连接、带宽和工作线程，不能保证大文件传输对交互完全没有影响。不同连接可并行传输。

**并发验证**：API 26 真机同时连接 8 路受控 SSH 会话，逐路检查 PTY 收发。三条连接并行下载时，取消其中一路，另外两路各完成 8 MiB SFTP 下载并通过逐字节校验。这验证了任务隔离，不是并发吞吐量基准或连接数上限。

| 环节 | 当前实现 | 对调用方的影响 |
| --- | --- | --- |
| 小包输入 | 尝试启用 `TCP_NODELAY`；输入队列上限 1 MiB | 减少短输入等待。`write` 返回 `true` 只代表入队，不代表远端已执行 |
| 文件读写 | SFTP 使用 30 KiB 缓冲块，Exec 使用 16 KiB 数据块；按偏移读写本机 fd | 无需把整个文件载入 ArkTS 内存。块大小不是网络包大小或速率上限 |
| 通道调度 | 每条连接同时运行一个文件任务，在协议允许的等待点和数据块之间处理 PTY | 传输中仍可交互；已有任务时新任务返回 `BUSY`，取消需等待通道清理 |
| 进度通知 | 间隔至少 100 ms，最终以 `task.result` 为准 | 避免逐块刷新 UI；总量未知时不能计算百分比或剩余时间 |

**输入回显实测**：在 API 26 真机的安静 SSH 会话中，对齐 9 次可以一一对应的软键盘输入、SSH 写入、读取和终端提交事件。下表是不同时间段各自的中位数，不可直接相加。

| 时间段 | 中位数 | 包含的工作 |
| --- | ---: | --- |
| SSH 写出 → 下一次读取 | 13.46 ms | 传输、远端处理与本机调度，不是纯网络 RTT |
| 读取回显 → 终端提交 | 3.55 ms | SSHKit 交付、TermKit 解析与绘制提交 |
| 手指松开 → 回显帧提交 | 26.76 ms | 输入法、应用调度、SSH 往返及终端绘制，不含实际屏幕呈现 |

**文件传输**：SFTP 和 Exec 均在受控服务上完成过 1.5 MiB 二进制文件往返及逐字节比对。这是正确性验证，尚无可比较的上传、下载吞吐量基准。部分 BusyBox 实现执行 `wc -c` 时会预读文件，可能推迟 Exec 下载的首次进度通知。上面的 600 MB 测试只针对 TermKit，不能用来推算 SSH 传输速度。

## 已知问题

### 示例应用长按标签可能无法打开分屏菜单

在 API 26 真机上，长按标签可能被识别为单击。请选中目标标签，点击标签栏的 `⋯` 展开窗口操作。已在真机上通过此入口验证分屏、跨窗移动和合并。

### 部分 OpenWrt 设备的远端 Shell 无法用 Tab 补全中文路径

在使用 BusyBox 1.36.1 `ash` 的 OpenWrt 设备上已复现：输入文件名的第一个汉字后按 `Tab`，Shell 不补全文件名；英文路径可以正常补全，输入完整中文路径后 `ls` 也能找到文件。

SSH 终端中的 `Tab` 由远端 Shell 处理。未启用 Unicode 支持的 BusyBox 构建会在生成补全候选时过滤含非 ASCII 字节的文件名。可暂时输入或粘贴完整路径。TermKit 本地命令模式的路径补全通过 `onPathComplete` 查询候选，不依赖远端 Shell 的 `Tab` 补全。

## 从源码构建

以下命令以 macOS、DevEco Studio SDK 26 和 Python 3 为例。将 `ohpm`、`hvigorw` 加入 `PATH`。如 SDK 不在默认位置，用 `OHOS_NDK_HOME` 指向 `openharmony/native`。首次构建需要联网获取依赖。

首次检出时，若根目录没有 `build-profile.json5`，将 `build-profile.example.json5` 复制为 `build-profile.json5`。已有工程请对照模板补上 `sshterminal` 模块，保留原签名配置。然后在仓库根目录执行 `ohpm install`。两个底层库可分别构建。

### 构建 TermKit

需要 Zig `0.17.1`，可用 `ZIG` 指定可执行文件；Apple Silicon 上脚本也可自动获取该版本。

```sh
python3 scripts/build-vt.py
hvigorw --mode module -p module=termkit@default -p product=default assembleHar --no-daemon
```

产物：`termkit/build/default/outputs/default/termkit.har`。

### 构建 SSHKit

```sh
bash scripts/build-ssh.sh
hvigorw --mode module -p module=sshkit@default -p product=default assembleHar --no-daemon
```

产物：`sshkit/build/default/outputs/default/sshkit.har`。宿主使用 SSH 时需要声明 `ohos.permission.INTERNET`。两个库的依赖配置、原生头文件和桥接方式见 [API 总览](docs/api.md)。

### 构建 SSH 终端组件

先准备两个底层库，再执行：

```sh
hvigorw --mode module -p module=sshterminal@default -p product=default assembleHar --no-daemon
```

产物：`sshterminal/build/default/outputs/default/sshterminal.har`。示例应用只直接依赖组合库，使用 `SshWorkspace` 管理标签和分屏。其他业务也可从组合库导入 SSHKit 和 TermKit 接口，创建独立实例。

## 开源协议

Copyright 2026 just-ads

本仓库的自有代码采用 [Apache License 2.0](LICENSE)（`Apache-2.0`）。libghostty-vt、libssh2、OpenSSL 等第三方依赖遵循各自的许可协议。
