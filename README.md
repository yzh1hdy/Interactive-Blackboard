# iBoard

一个面向课堂教学与桌面批注场景的 Windows 原生白板工具。使用 **C++20 + Win32 + Direct2D / DirectComposition** 重构自早期的 C# + HTML/WebView 版本，主打高跟手书写、低延迟笔迹预测、PPT 放映批注、视频展台以及跨设备热点协同白板。

> 平台要求：Windows 10 / Windows 11（64 位）
> 开发环境：Visual Studio 2026（v145 工具集，支持 C++20）或兼容的 MSVC 工具链 + Windows 10 SDK
> DPI 模式：Per-Monitor DPI Awareness V2

---

## 目录

- [功能特性](#功能特性)
- [快速开始（一键编译部署）](#快速开始一键编译部署)
- [为什么需要代码签名和 Program Files？（UIAccess）](#为什么需要代码签名和-program-filesuiaccess)
- [在 Visual Studio 中调试（F5）注意事项](#在-visual-studio-中调试f5注意事项)
- [使用说明](#使用说明)
- [跨设备热点协同与远程控制](#跨设备热点协同与远程控制)
- [项目结构与模块说明](#项目结构与模块说明)


---

## 功能特性

### 核心书写与画布
- **原生硬件加速书写**：基于 Direct2D 矢量笔迹与 DirectComposition 合成渲染，自动匹配显示器当前刷新率进行渲染调度。
- **手写低延迟优化**：融合 Raw Input（HID 原始触控/手写笔报告）与 Pointer 消息；带速度自适应的笔迹预测（限制预测点数、慢写距离阈值保护），书写过程直接从首点连接，保证笔迹与屏幕刷新对齐。
- **丰富的笔与橡皮**：普通画笔（颜色/粗细设置）、橡皮擦、超大橡皮擦（支持多点同时触发、擦除后自动缩减覆盖半径，其余区域仍可继续书写）、撤回（包括“拖动画布后清空页面”也可撤回）。
- **画布交互**：支持鼠标/触摸框选、多指书写、无限范围拖动画布（按需加载/绘制对应区域内容）、清空页面自动回到默认位置。
- **普通画布分页**：多页管理、翻页按钮（无边框纯箭头样式）；翻页后执行非清空式刷新，避免画布外笔迹残留或丢失。
- **统一视觉规范**：全局使用 HarmonyOS Sans SC Medium 字体；工具栏与菜单还原原版完整连续渐变高光、实时模糊提亮、边缘圆角弯曲渐隐高光与柔和扩散阴影；菜单在对应按钮上方展开，关闭时原地快速渐变消失。

### 教学模式与扩展工具
- **透明模式（桌面批注）**：直接在下层软件上方书写。透明模式下仅在选中“鼠标工具”时启用点击穿透；选中笔/橡皮等其他工具时不穿透。工具栏与菜单采用接近白色的纯色灰底与蓝色主题色。
- **PPT 模式**：自动检测 PowerPoint / WPS 放映窗口并适配；通过 COM 接口（`View.Next()` 等）直接控制 PPT 翻页以保证元素动画正常播放，同时支持 WPS 与 PowerPoint 共存场景。支持收起工具栏后在屏幕底部中央生成“展开工具栏”小按钮（仅按钮区域豁免点击穿透），并支持页码变化自动展开工具栏。退出放映后自动退出透明并收起批注窗口。
- **Seewo（希沃白板）适配**：检测到希沃白板窗口时自动打开批注层，仅保留“抽学号”按钮（空余区域点击穿透、按钮区域豁免）。
- **课堂小工具**：抽学号、计时器（纯黑背景、`#719EFF` 微发光文本、支持分钟/秒快捷选择菜单）、关于弹窗（内置重启程序按钮，函数绘图器通过系统默认浏览器打开 Desmos 中文计算器）。
- **视频展台模式**：支持摄像头实时画面旋转、缩放、拍照相册（照片存于程序目录下的 `album` 文件夹，支持预览、滚动与一键清空），笔迹采用矢量绘制，缩放/平移后仍保持正确位置与清晰度。支持命令行参数 `--video`（或 `/video`）直接进入；已有实例运行时再次以 `--video` 启动会将打开指令异步转发给现有实例。
- **视频展台协同**：开启设备热点后，其他设备连接热点并通过浏览器扫码访问页面，即可远程查看画面并控制白板书写、多端同步。画面传输链路为 **D3D11 纹理采集 → H.264 硬件编码 → RTP/SRTP 媒体通道**，接收端使用浏览器 `RTCPeerConnection` 硬解播放。
- **系统与窗口特性**：
  - **UIAccess 超级置顶**：开启后位于所有 `TOPMOST` 窗口之上，配合完整物理屏幕尺寸（`rcMonitor` 而非扣除任务栏的 `rcWork`）覆盖系统任务栏与 MyDockFinder 等第三方 Dock 边界。
  - 启动默认收起，仅显示左下角“展开”按钮（展开/收起动画同步，展开按钮滑入/滑出屏幕左边缘）；支持退出视频展台自动切回笔工具等交互细节。
  - 系统托盘图标（复用原版资源）、重复运行检测、重启程序无需密码、退出程序需键盘密码验证（弹出右下角密码面板，点击输入密码确认退出）。

---

## 快速开始（一键编译部署）

为了让 UIAccess 真正生效，编译产物**必须**完成代码签名并部署到 `C:\Program Files\iBoard\` 下运行。仓库根目录提供的一键脚本 `.Build-Release.bat`（注意文件名前有一个点 `.`）会自动完成 **编译 → 结束旧进程 → 自签证书签名 → 复制到 Program Files → 创建桌面快捷方式** 的全部流程。

### 前置条件
1. 安装 Visual Studio（含“使用 C++ 的桌面开发”工作负载、MSBuild、v145 工具集与 Windows 10 SDK）。
2. 管理员权限（首次安装本地自签根证书、写入 `Program Files` 时脚本会自动弹出 UAC 提权请求）。
3. 确保代码签名策略未被组策略强制禁用自签证书；`powershell.exe` 脚本执行策略由脚本内的 `-ExecutionPolicy Bypass` 临时绕过，无需手动修改系统策略。

### 使用一键脚本
双击运行或在终端执行：

```bat
cd /d "你的仓库路径"
.Build-Release.bat
```

脚本执行内容（`.Build-Release.bat`）：
1. 通过 `vswhere.exe` 定位最新安装的 MSBuild。
2. 执行 `MSBuild iBoard.vcxproj /t:Build /p:Configuration=Release /p:Platform=x64`。
3. `taskkill /F /IM iBoard.exe` 关闭正在运行的旧实例，释放文件锁及旧进程持有的系统全局状态。
4. 调用 `Setup-UIAccess.ps1 -SourceExe <产物路径>`（自动 UAC 提权）：
   - 在 `CurrentUser\My` 创建或复用代码签名证书（主题 `CN=iBoard Local UIAccess Code Signing`）。
   - 导出公钥证书 `iBoard-UIAccess.cer`，并导入 `LocalMachine\Root`（受信任的根证书颁发机构）和 `LocalMachine\TrustedPublisher`（受信任的发布者）。
   - 使用 `Sign-UIAccess.ps1` 对源 exe 和部署目录下的 exe 进行签名。
   - 复制 `iBoard.exe` 与 `resources` 资源目录到 `C:\Program Files\iBoard\`。
   - 在桌面创建快捷方式 **`iBoard (UIAccess)`**。

完成后，请从 **`C:\Program Files\iBoard\iBoard.exe`** 或桌面快捷方式 **`iBoard (UIAccess)`** 启动。

### 手动脚本说明

| 脚本 | 作用 |
|---|---|
| `.Build-Release.bat` | 一键编译 `Release\|x64`、关闭旧进程并调用 `Setup-UIAccess.ps1` 部署 |
| `Setup-UIAccess.ps1` | 生成/信任自签代码签名证书、签名并部署到 `C:\Program Files\iBoard`、创建桌面快捷方式 |
| `Sign-UIAccess.ps1` | 单独为指定目标文件执行代码签名（VS 工程的 `PostBuildEvent` 也会在每次编译后自动调用它） |
| `Deploy-UIAccess-Auto.ps1` | 自动部署辅助脚本 |
| `iBoard-UIAccess.cer` | 导出的本地自签公钥证书（不含私钥） |

> 在**其他普通 PC 上部署**时：需要同时分发已签名的 `iBoard.exe`、`resources` 目录以及公钥证书 `iBoard-UIAccess.cer`。在目标机器上以管理员权限将 `.cer` 证书导入“受信任的根证书颁发机构”和“受信任的发布者”（`certlm.msc` 或 `Import-Certificate`），然后将程序放到 `C:\Program Files\` 下的目录运行，即可免装开发环境获得 UIAccess 超级置顶。

---

## 为什么需要代码签名和 Program Files？（UIAccess）

本项目依赖 Windows 的 **UIAccess（用户界面访问权限）** 来实现超越普通 `HWND_TOPMOST` 的超级置顶与窗口层级控制。微软对 `uiAccess="true"` 强制要求**三个条件同时满足**，缺一不可：

1. **清单声明**：链接器生成清单包含 `uiAccess="true"`，权限级别为 `asInvoker`（本工程由 `iBoard.vcxproj` 中所有配置的 `<UACUIAccess>true</UACUIAccess>` 自动写入链接器清单片段，`app.manifest` 不重复声明以免冲突）。
2. **受信任的代码签名**：exe 必须使用受信任根证书颁发机构签发的代码签名证书签名（本项目使用本机自签证书并导入系统受信任存储）。
3. **安全目录运行**：程序必须位于 `C:\Program Files\...`、`C:\Program Files (x86)\...` 或 `%windir%\System32\...` 目录下启动。直接双击工程输出目录 `x64\Release\iBoard.exe` 运行时，Windows 不会授予 `TokenUIAccess`。

> 验证当前 exe 签名与令牌状态：
> - PowerShell 查看签名：`Get-AuthenticodeSignature "C:\Program Files\iBoard\iBoard.exe"`（`Status` 应为 `Valid`）。
> - 可使用 Sysinternals 的 `Process Explorer` 查看进程 Token 中的 `UI Access` 是否被启用。

---

## 在 Visual Studio 中调试（F5）注意事项

由于 `iBoard.vcxproj` 开启了 `<UACUIAccess>true</UACUIAccess>`，直接双击生成的 `x64\Release\iBoard.exe` 或按 **F5 调试工程目录下的 exe**，VS 会报错提示无法启动（`uiAccess="true"` 程序必须从安全目录启动）。

**正确调试方式（二选一）**：
- **推荐方式**：先在 VS 中编译一次（`PostBuildEvent` 会自动签名），然后运行一次 `Setup-UIAccess.ps1` 将签名后的 exe 部署到 `C:\Program Files\iBoard\`。之后在 VS 中选择 **调试 → 附加到进程（Attach to Process...）**，附加已运行的 `iBoard.exe` 进行断点调试。
- **部署后再 F5**：将 VS 调试的 `Command` 指向 `C:\Program Files\iBoard\iBoard.exe`（或在项目调试属性中设置部署目录）。不要在调试配置里把 `UACUIAccess` 改成 `false`，否则超级置顶功能本身无法验证。

---

## 使用说明

### 启动与收起
- 程序启动后默认**收起**主白板窗口，仅显示左下角的**展开按钮**；点击展开按钮（鼠标或触屏均可）展开白板。
- 程序支持**单实例运行检测**：重复启动普通实例不会开启多个白板；如果以 `--video`（或 `/video`）参数再次运行，则通知已运行的实例打开视频展台模式（或直接进入视频模式）。

### 命令行参数

| 参数 | 作用 |
|---|---|
| `--video` 或 `/video` | 启动时直接进入视频展台模式；若已有实例运行，则将“打开视频展台”指令转发给现有实例 |

### 退出程序（密码验证）
- **重启程序**：在“关于”弹窗中点击重启按钮，直接重启，无需密码验证。
- **退出程序**：触发退出操作后，屏幕右下角会显示 `keyboard.png` 数字键盘面板（密码输入文字居中、`#38393c` 颜色）。
  - 默认密码：**`0721`**（在 `iBoard.cpp` 顶部的 `kExitCode` 常量中定义，可自行修改）。
  - 输入正确并确认：正常退出程序。
  - 输入错误：关闭密码弹窗，并弹出系统通知提醒。

### 数据与文件位置
- 运行资源（字体、图片、音效、`keyboard.png` 等）：exe 同目录下的 `resources` 文件夹（部署脚本会自动复制）。
- 视频展台照片：exe 同目录下的 `album` 文件夹。

---

## 跨设备热点协同与远程控制

1. 在白板主界面打开**“关于”菜单**，点击热点协同相关入口按钮进入二级菜单。
2. 开启协同后，程序会开启 Windows 移动热点（非普通局域网）或在当前网络环境下启动服务，并在窗口中显示**访问地址的二维码**。
3. 其他设备（平板、手机、其他电脑）连接到该热点，用浏览器打开二维码对应的网址：
   - 服务监听地址形如 `http://<热点IP>:<端口>/`。
   - 端口自动在 **`8080`–`8089`** 之间选择第一个可用端口；程序会尝试自动配置 Windows 防火墙入站规则。
4. 网页端白板比例与主机窗口保持一致，支持网页端书写、多端操作实时同步以及远程视频画面预览/控制。

---

## 项目结构与模块说明

```text
iBoard/
├── iBoard.cpp / iBoard.h          # 主程序入口、主窗口 WndProc、业务状态机、Pointer/Raw Input 书写、模式切换、UI 交互与绘制调度
├── Board.cpp / Board.h            # 白板画布核心数据结构与笔迹模型
├── Ui.cpp / Ui.h                  # 工具栏、菜单、弹窗、关于页、密码键盘等 UI 布局、命中测试与交互逻辑
├── Renderer.cpp / Renderer.h      # Direct2D / DirectComposition 渲染器、交换链与 DComp 透明度呈现
├── DCompWindow.cpp / DCompWindow.h# DirectComposition 窗口封装与 ZOrderManager（置顶维护、覆盖任务栏/MyDockFinder）
├── GraphicsResources.cpp / .h     # D2D 画刷、位图、字体格式等图形资源管理
├── FrameScheduler.cpp / .h        # 帧率匹配与脏帧调度器（按显示器刷新率节流与按需渲染）
├── Apng.cpp / Apng.h              # APNG 动画解码与帧播放（展开按钮动效、图标渐隐等）
├── CameraCapture.cpp / .h         # 摄像头视频采集、帧旋转与方向处理
├── RemoteBoard.cpp / RemoteBoard.h# 热点协同：HTTP/Web 服务、WebRTC/H.264 实时推流、远端指令同步与二维码地址生成
├── QrCode.cpp / QrCode.h          # 二维码生成（供浏览器扫码连接热点页面）
├── Diagnostics.cpp / Diagnostics.h# 诊断与运行辅助信息
├── app.manifest                   # PerMonitorV2 DPI 感知、Common Controls v6、系统兼容清单
├── iBoard.rc / Resource.h         # Win32 原生资源（图标 iBoard.ico、small.ico 等）
├── resources/                     # 运行时图片、字体、动画、声音等资源目录
└── *.ps1 / .Build-Release.bat     # 代码签名、证书信任、Release 构建与 Program Files 部署脚本
```

> 注：早期仓库（Floating-Blackboard仓库）仅作为样式和交互参考，不属于本仓库编译内容。

