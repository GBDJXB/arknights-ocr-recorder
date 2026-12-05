
# 明日方舟 OCR 录制器

录制器面向《明日方舟》官方 PC 客户端，用于收集 OCR 训练所需的原始截图。支持运行 Windows Graphics Capture 的 64 位 Windows。在 GitHub 仓库页面点「Code」→「Download ZIP」，解压下载的文件，然后在解压后的文件夹中双击 `ArknightsOcrRecorder.exe`。请先解压，不要直接在 ZIP 内运行。无需另外安装 VC++ 运行库。

## 使用方法

1. 打开《明日方舟》官方 PC 客户端，保持游戏窗口可见、未最小化。
2. 在录制器中点「浏览…」选择保存位置。默认位置是 Windows「文档」下的 `ArknightsOcrRecorder`。
3. 点「开始录制」。首次录制前会显示同意说明。只有一个合格游戏窗口时才采集，每秒最多保存一帧。
4. 点「停止」，等状态显示「数据包已保存」。点「打开保存位置」即可找到 `arkocr-<UTC 时间>-<随机串>.zip`。包名和 ZIP 内的顶层目录相同。

## 录制同意说明

> 录制器只保存游戏客户区的原始截图和录制元数据。截图可能显示昵称、UID 等账号信息，不会遮挡。数据包保存在本机，由你决定是否分享。是否同意并开始录制？

每张截图是原始尺寸的 RGB8 PNG，带同名 JSON，记录采集时间、窗口和客户区尺寸及 DPI。包内 `manifest.json` 记录录制器版本、Windows 版本、游戏窗口标题与类名、游戏可执行文件名及帧数等信息。截图不包含光标，元数据只记录游戏可执行文件的文件名。分享前可先解压检查截图。

## 已知限制

- 窗口类必须为 `UnityWndClass`，标题必须为「明日方舟」或「Arknights」。模拟器不受支持。发现多个合格窗口时，录制器会暂停采集。
- 动画界面上的像素持续变化，完全相同的帧才会去重。预计每小时可产生数 GB 数据。剩余空间低于 1 GiB 时，录制器会自动停止并封包。
- 异常退出可能留下 `.zip.partial`。下次启动时会扫描当前保存位置，保留完整的帧并恢复封包。恢复包的 manifest 中 `recovered` 为 `true`。
- 系统可能显示捕获边框。程序未签名，Windows SmartScreen 可能在首次运行时拦截。
- WGC 对真实游戏窗口的采集尚未实机验证。

## 开发者

需要 Visual Studio 的 MSVC v143 x64 工具集、Windows SDK 10.0.26100.0 和 Windows PowerShell 5.1。在仓库根目录运行。

```powershell
.\scripts\build.ps1 -Test
.\scripts\package.ps1
```

离线测试使用合成帧，并用 .NET ZipFile 和 `tar.exe` 验证录制数据包。`.\scripts\package.ps1` 会重新构建、运行测试并更新仓库根目录的 `ArknightsOcrRecorder.exe`；提交 exe 时需与生成它的源码修改放在同一次提交中。
