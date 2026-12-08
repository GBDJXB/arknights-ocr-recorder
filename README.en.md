[中文](README.md) | English

# Arknights OCR Recorder

The recorder works with the official Arknights PC client. It collects full-size screenshots for OCR training. It runs on 64-bit Windows with Windows Graphics Capture support. On the GitHub repository page, click **Code → Download ZIP**, extract the downloaded file, and then double-click `ArknightsOcrRecorder.exe` in the extracted folder. Extract the ZIP first. Do not run the exe from inside the ZIP. You do not need to install the VC++ runtime.

## How to use

1. Open the official Arknights PC client. Keep the game window visible and not minimized. Before you record, set **Settings → UI scale** in the game to 100 and use the default HUD skin. The default Stronghold Protocol (卫戍协议) HUD shows a large green countdown at the top right.
2. In the recorder, click **Browse…** to choose a save folder. The default folder is `%USERPROFILE%\ArknightsOcrRecorder`. If the folder syncs to OneDrive, the recorder warns you that packages will upload and use cloud storage. You can still use that folder.
3. Use the slider to set the capture interval (1–10 seconds, default 3 seconds). The estimated size for 1, 10 and 30 minutes shows below the slider. After recording starts, the estimate uses the average size of the saved frames. For example, at 2560×1440 with one frame every 3 seconds, expect about 30 MB per minute. The recorder counts 1 MB as 1024 × 1024 bytes, so it shows about 26.0 MB per minute. The actual size depends on the screen content and on duplicate frames.
4. Record one package per game. Before the match starts, click **Start recording**. In the dialog, confirm your current UI scale and HUD skin. The first time you record, the recorder also shows a consent notice. The recorder captures only when exactly one eligible game window is open.
5. When the settlement screen appears, click **Stop**. Wait until the status shows **Package saved**. Click **Open folder** to find `arkocr-<UTC time>-<random string>.zip`. The package name is the same as the top-level folder inside the ZIP.

## Recording consent

> The recorder saves JPEG screenshots of the game client area and recording metadata. Screenshots may show account details such as your nickname and UID. Packages are written to the folder you choose and may sync if cloud sync is enabled. Do you agree to start recording?

Each screenshot is a JPEG at quality 95 with 4:4:4 chroma, at the original size of the game client area. Each screenshot has a JSON file with the same name. The JSON records the capture time, the window and client area sizes, and the DPI. The `manifest.json` file in the package records the recorder version, the Windows version, the game window title and class, the game executable file name, the frame count, and other details. Screenshots do not include the mouse pointer. The metadata records only the file name of the game executable, not its full path. Before you share a package, you can extract it and check the screenshots.

A package also records the following information:

- `player_settings` records the UI scale and HUD skin that you confirmed when recording started, and the time you confirmed them. The recorder cannot check these settings itself. A UI scale other than 100, or a skin other than the default, makes the samples much less useful for OCR.
- `since_previous` in each frame's JSON counts what happened since the previous saved frame: duplicate frames, ticks with no new frame, ticks with no usable game window, frames discarded because the window or its size changed, and capture session restarts. For the first frame, the counts start when recording starts.
- `gap_totals` holds the totals for the whole package. `after_last_frame` records what happened after the last saved frame. If the recorder exits unexpectedly, the recovered package totals only the complete frames it kept, and `after_last_frame` is `null`. If the recovered package has no player settings record, `player_settings` is also `null`.

## Known limitations

- The window class must be `UnityWndClass`, and the title must be exactly 「明日方舟」 or "Arknights". Emulators are not supported. If more than one eligible window is open, the recorder pauses capture.
- On animated screens the pixels keep changing, and the recorder drops only frames that are exactly identical. When less than 1 GiB of disk space is free, the recorder stops and saves the package.
- An unexpected exit can leave a `.zip.partial` file. At the next start, the recorder scans the current save folder, keeps the complete frames, and finishes the package. A recovered package has `"recovered": true` in its manifest.
- Windows can show a capture border around the game window. The program is not signed, so Windows SmartScreen can block it the first time you run it.

## Developers

You need the Visual Studio MSVC v143 x64 toolset, Windows SDK 10.0.26100.0 and Windows PowerShell 5.1. Run these commands from the repository root:

```powershell
.\scripts\build.ps1 -Test
.\scripts\package.ps1
```

The offline tests use synthetic frames and check the packages with .NET ZipFile and `tar.exe`. `.\scripts\package.ps1` rebuilds, runs the tests, and updates `ArknightsOcrRecorder.exe` in the repository root. Commit the exe in the same commit as the source change it was built from.
