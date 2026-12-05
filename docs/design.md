# 设计

面向普通玩家的明日方舟 PC 官方客户端录制器。玩家解压后运行单个 exe，选择保存位置，点「开始录制」和「停止」，得到一个可直接发送的 zip 数据包，用于 OCR 模型改进。

## 已确定的需求

| 项目 | 决定 |
| --- | --- |
| 提交方式 | 只生成本地 zip，不集成 GitHub。 |
| 采样 | 每秒最多 1 帧；与上一保留帧逐像素相同的帧丢弃。WGC 无新帧时同样不保存。 |
| 录制对象 | 只录官方 PC 客户端，不支持模拟器。 |
| 隐私 | 首次录制前显示一次同意说明，像素不做遮挡。 |
| 尺寸记录 | 每帧记录客户区尺寸、外框尺寸和 DPI；manifest 汇总出现过的客户区尺寸。 |

## 游戏窗口判定

窗口标题必须**完全等于** `明日方舟` 或 `Arknights`，窗口类必须为 `UnityWndClass`。使用完全相等是为了排除 `明日方舟：终末地` 等同为 Unity 且标题包含「明日方舟」的窗口。可见、未最小化且客户区非空时才采集。同时存在多个合格窗口时不采集，状态显示「检测到多个游戏窗口」。

WGC 窗口采集只取目标窗口自身内容，不包含遮挡它的其他窗口，因此录制器不做遮挡检测。光标不进入图像。只保存客户区，裁掉标题栏和边框。可执行文件只记录文件名，不记录完整路径，因为完整路径可能包含 Windows 用户名。

## 数据包

包 ID 格式为 `arkocr-<UTC yyyyMMddTHHmmssZ>-<12 位小写十六进制随机数>`，例如 `arkocr-20261204T101500Z-3f9a1c2e7b04`。随机数来自 `BCryptGenRandom`（48 bit）。zip 内所有文件位于同名顶层目录下，所以不同玩家的数据包解压到同一仓库也不会冲突。

```text
arkocr-20261204T101500Z-3f9a1c2e7b04.zip
└── arkocr-20261204T101500Z-3f9a1c2e7b04/
    ├── manifest.json
    └── frames/
        ├── 000001.png
        ├── 000001.json
        └── ...
```

- `NNNNNN.png`：客户区原始像素，RGB8 无损 PNG，不缩放。
- `NNNNNN.json`：`index`、`captured_at_utc`、`source_time_100ns`（十进制字符串）、`client {width,height}`、`window {width,height}`（外框）、`dpi`。
- `manifest.json`：`schema` = `arkocr-package/1`、`package_id`、`recorder_version`、`started_at_utc`、`finished_at_utc`、`recovered`、`frame_count`、`capture` 参数（`interval_ms`、`dedupe`、`format`、`region`、`cursor`）、`os_version`、`game {exe_name,title,class_name}`、`client_sizes [{width,height,frames}]`。

## 写入与崩溃恢复

录制时直接写 `<id>.zip.partial`，避免录制完再打包需要双倍磁盘空间。每帧先在内存中编码 PNG 并算出 CRC32，再以 STORE（不压缩，PNG 已压缩）写入完整的本地文件头和数据，不使用数据描述符。停止时追加 `manifest.json`、中央目录、ZIP64 结束记录，然后改名为 `<id>.zip`。中央目录和结束记录一律写 ZIP64 格式，只保留一条代码路径，并由测试覆盖。

程序启动时扫描保存目录中的 `*.zip.partial`。逐个读取本地文件头，丢弃末尾不完整的条目，再从各帧 json 重建 manifest（`recovered: true`）并完成封包。该过程是幂等的。

磁盘剩余空间低于 1 GiB 时自动停止并封包。

## 结构

```cpp
// 窗口判定（纯函数便于测试）与查找
struct GameWindow { std::uint64_t hwnd; std::uint32_t pid; std::string exe_name, title, class_name;
                    std::int32_t client_width, client_height, window_width, window_height; std::uint32_t dpi; };
bool is_arknights_window(std::string_view title, std::string_view class_name);
enum class WindowSearch { None, One, Many };
struct FindResult { WindowSearch kind; std::optional<GameWindow> window; };
FindResult find_game_window();

// 持续 WGC 会话：一次录制期间只建一次，避免每秒闪烁系统捕获边框
class WgcStream {
public:
    explicit WgcStream(const GameWindow&);
    std::optional<Frame> latest();     // 取出池中最新的新帧并裁剪为客户区；无新帧返回空
    bool size_changed() const;          // 窗口尺寸变化时由调用方重建会话
};

// 数据包
std::string new_package_id(std::chrono::system_clock::time_point, std::span<const std::uint8_t, 6> random);
class StoredZipWriter;                  // 追加写入 STORE 条目，finish() 写 ZIP64 中央目录
class PackageWriter {                   // 拥有 .zip.partial、帧序号、尺寸统计
public:
    static PackageWriter create(const fs::path& output_dir);
    void add_frame(const Frame&, const GameWindow&);
    fs::path finish();                  // 写 manifest，改名为 .zip
};
fs::path recover_partial(const fs::path& partial);   // 幂等

// 录制状态机，在工作线程运行；GUI 只读取快照
enum class RecorderState { Idle, WaitingForGame, Recording, Packaging, Done, Failed };
struct RecorderStatus { RecorderState state; std::uint32_t frames, duplicates; std::uint64_t bytes;
                        std::optional<std::pair<int,int>> client_size; std::string message; fs::path last_package; };
class Recorder { public: void start(const fs::path& output_dir); void request_stop(); RecorderStatus snapshot() const; };
```

GUI 是一个 Win32 窗口，包含保存位置（只读文本框和「浏览…」按钮，使用 `IFileOpenDialog` 选择文件夹）、「开始录制」、「停止」、状态文本以及「打开保存位置」。界面文字为中文，同时附英文。设置（保存位置、是否已同意）保存在 `%LOCALAPPDATA%\ArknightsOcrRecorder\settings.ini`，默认保存位置为 `文档\ArknightsOcrRecorder`。程序用命名互斥体保证单实例运行。

## 发行

使用静态 CRT（`/MT`），玩家无需安装 VC++ 运行库。嵌入的应用清单声明 PerMonitorV2 DPI 感知、Common Controls v6 和 `asInvoker`。`scripts/package.ps1` 重新构建、运行测试，并把 exe 更新到仓库根目录。玩家从 GitHub 下载仓库 ZIP，解压后直接运行根目录中的 `ArknightsOcrRecorder.exe`，不要直接在压缩包内运行。根目录 exe 随源码提交。

## 已知限制

- WGC 对真实游戏窗口的采集尚未实机验证；首次发布前需要实机测试。
- 主界面背景有动画，逐像素去重在这类画面上几乎不起作用。每小时数据量预计为数 GB。
- exe 未签名，Windows SmartScreen 可能拦截首次运行。
