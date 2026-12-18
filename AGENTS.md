
# Arknights OCR Recorder

修改窗口判定、WGC 采样、录制状态或 ZIP 格式前，读取 [docs/design.md](docs/design.md)。采集端只处理符合设计窗口筛选条件的客户区，保持系统 WGC 捕获边框策略。

在仓库根目录使用 Windows PowerShell 5.1。构建需要 MSVC v143 x64 和 Windows SDK 10.0.26100.0。

```powershell
.\scripts\build.ps1 -Test
.\scripts\package.ps1
```

构建验证以两个 Release|x64 项目成功编译、原生测试通过、.NET ZipFile 和 `tar.exe` 校验通过为准。测试使用合成帧。`.\scripts\package.ps1` 会重新构建、运行测试并更新仓库根目录的 `ArknightsOcrRecorder.exe`；提交 exe 时需与生成它的源码修改放在同一次提交中。任何修改 `src/`、`include/` 或 `.vcxproj` 文件的提交，都必须同时包含由 `scripts\package.ps1` 重新构建的根目录 exe。版本定义在 `include/version.h`。

`.claude/settings.json` 的 hook 运行 `scripts/spn-watch.ps1`，在 Stronghold-Protocol-Next 的 `origin/main` 改动其数据包读取器或 AOR 采集代码来源时报告变化。监视的文件和已审阅的基线提交在 `scripts/spn-watch.json` 中。审阅后用 `-Mode accept -Commit <sha>` 前移基线。
