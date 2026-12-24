# henji-ps-bridge

常驻 Adobe Photoshop 的 `.8li` 自动化桥插件（Mozilla Public License 2.0）。

本仓库是独立程序，只做四件事：

1. 在 Photoshop 主线程执行客户端发来的 ExtendScript
2. 返回脚本结果或错误
3. 转发 Photoshop 事件
4. 通过隐藏导出模块直接从 Photoshop 内存读取合并图像、选区与 ICC 配置

全部业务功能均在外部客户端程序中实现，两侧仅通过本机 Unix 域 socket 通信，不互相链接或复制代码。

## 许可证与 SDK 边界

- 本仓库源码以 **Mozilla Public License 2.0 (MPL-2.0)** 发布，全文见 [LICENSE](LICENSE)。
- 编译依赖 Adobe Photoshop Plug-In SDK；SDK 的任何头文件、示例与工具均不包含在本仓库中，也不上传到公开 CI。构建时请自行获取 Adobe Photoshop SDK，并通过 `PS_SDK_DIR` 指定本机 `pluginsdk` 目录。

## 构建（Windows）

建议使用 Photoshop 2021 SDK 构建，以保证 Photoshop 2021（22.x）及以上版本均可加载：

```pwsh
cmake -S . -B build -A x64 -DPS_SDK_DIR=<Photoshop SDK>/pluginsdk
cmake --build build --config Release
```

`-A ARM64` 构建 Windows ARM64 版本。构建产物为：

- `build/Release/HenjiBridge.8li`：复制到 Photoshop 的 `Plug-ins/` 目录
- `build/Release/fake_host.exe`：替身宿主，不启动 Photoshop 也能验证加载、主线程约束与协议交互

## 通信协议

每个 Photoshop 进程监听 `%LOCALAPPDATA%/HenjiAI/ps-bridge/<pid>.sock`（Unix 域 socket）。同一时间只服务一个客户端，新连接会替换旧连接。

帧格式（小端）：

- `u32 length`：其后全部字节数（至少 5）
- `u8 type`：帧类型
- `u32 id`：请求号（服务端主动推送帧为 `0`）
- `payload`：内容（除 `pixels` 外均为 UTF-8）

| 类型 | 方向 | 内容 |
|---|---|---|
| `1` eval | 客户端 → 桥 | ExtendScript 源码 |
| `2` result | 桥 → 客户端 | 脚本返回的字符串 |
| `3` error | 桥 → 客户端 | 错误信息 |
| `4` busy | 桥 → 客户端 | Photoshop 正在显示对话框或执行其他脚本，可稍后重试 |
| `5` event | 桥 → 客户端 | 事件名（字符串），或带描述符的 JSON（如 `crop` 事件附带 `to`/`angle`/`delete`）；请求号为 `0` |
| `6` hello | 桥 → 客户端 | `{"protocol":1,"version":"0.3.0","pid":N}`；请求号为 `0` |
| `7` pixels | 桥 → 客户端 | 像素块，见下 |

说明：

- 客户端连接后立即收到 `hello` 帧。`protocol` 为协议大版本，`version` 为桥自身的语义化版本；早期原型未带 `version` 字段，客户端遇到缺失或低于最低要求版本的桥应提示用户更新桥插件。
- 执行脚本期间产生的 Photoshop 事件不转发，由客户端在脚本完成后自行刷新状态。
- 在 Photoshop 菜单点击 `Henji AI...` 时：若已有客户端在线，桥发送 `henjiOpen` 事件；否则读取 `%LOCALAPPDATA%/HenjiAI/companion-path.txt` 启动外部程序。
- 当新客户端接入替换旧连接时，旧连接断开前会收到 `henjiReplaced` 事件，便于客户端停止抢连。

## 像素块

脚本执行 `Expr`，`Usng` 的类为 `stringIDToTypeID("com.henjicc.ps-bridge.capture")`（四字符代码无效），桥即直接从 Photoshop 内存读取合并图像和选区，并以 `pixels` 帧发出：请求号与该脚本相同，且先于 `result` 到达。范围为选区外框，没有选区时为整个画布。

导出模块读完像素即返回“用户取消”（`userCanceledErr`），跳过 Photoshop 后续阶段的面板禁用/启用开销；脚本需捕获该取消异常，并以是否收到像素帧判断成败。

像素块内容依次为：

- `i32 left, top, right, bottom`
- `u16 depth`（位深）
- `u8 planes`（颜色平面数：`0`、`3` 或 `4`）
- `u8 mask`（是否有选区：`0` 或 `1`）
- `u32 icc`（ICC 配置字节数）
- 颜色平面数据：R、G、B、[A] 独立平面（16 位取值 `0–32768`）
- 可选 8 位选区平面
- 可选文档 ICC 配置字节（未标记文档为当前工作空间）

不做色彩转换；非 RGB 或 32 位文档的 `planes` 为 `0`，仅包含选区（如有），颜色像素由脚本走导出副本流程获取。
