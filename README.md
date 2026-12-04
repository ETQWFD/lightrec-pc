# 轻录 LightRec for Windows

极简的 Windows 录屏工具：**263 KB 单文件**，双击即用，不需要安装、不带运行库、不写注册表。

作者：**etc** ｜ 版本：1.0.1 ｜ 协议：MIT

![界面](docs/screenshot.png)

---

## 为什么它小

| 方案 | 体积 | 内存 |
| --- | --- | --- |
| OBS Studio | 200 MB+ | 300~800 MB |
| 各类国产录屏 | 100 MB+ | 200 MB+ |
| **轻录** | **263 KB** | **约 40~80 MB** |

没有 Electron、没有 Qt、没有 .NET 运行时、没有任何第三方库。整个程序就是 Win32 + DirectX + Media Foundation 的原生调用。

## 功能

- 一键录制（快捷键 **F9** 开始 / 停止），录完自动存到 `视频\轻录`
- 画质四档：原画 60 帧 / 原画 30 帧 / 1080P 30 帧 / 720P 30 帧
- 声音：系统声音（游戏、视频、音乐）＋ 可选麦克风，混成一条音轨
- 暂停 / 继续，暂停的时间不会算进视频
- 鼠标指针合成进画面（含半透明、彩色指针）
- 录制时本程序窗口不会出现在画面里（Win10 2004+）
- 采集线程异常（切分辨率、UAC 弹窗、驱动重置）会自动收尾并保存已录部分

## 技术实现

- **画面**：DXGI Desktop Duplication（`IDXGIOutputDuplication`）直接拿到桌面帧，GPU 内 `CopyResource` 到暂存纹理，再转 NV12
- **编码**：Media Foundation `IMFSinkWriter`，优先调用显卡硬件 H.264 编码器，失败自动回退软件编码
- **声音**：WASAPI loopback 抓系统声音、WASAPI capture 抓麦克风，重采样到 48 kHz 立体声后混音，AAC 128 kbps
- **内存**：全程流式写入 MP4，不缓存整段视频，画面只有一张暂存纹理

## 使用

1. 双击 `LightRecPC.exe`
2. 选画质、勾选要不要录声音
3. 点「开始」或按 **F9**
4. 再按 **F9** 停止，文件在 `C:\Users\<你>\Videos\轻录\`

程序设置会记在进程里，每次启动默认「原画 30 帧 + 系统声音」。

## 构建

需要 mingw-w64（posix 线程模型）：

```bash
x86_64-w64-mingw32-windres -I src --codepage=65001 -i src/app.rc -o build/app.res -O coff
x86_64-w64-mingw32-g++-posix -std=c++17 -O2 -municode -DUNICODE -D_UNICODE -static \
  -o build/LightRecPC.exe src/main.cpp build/app.res \
  -ld3d11 -ldxgi -lmfplat -lmfreadwrite -lmfuuid -lmf -lole32 -loleaut32 -luuid \
  -lshlwapi -lshell32 -lgdi32 -luser32 -s
```

## 已知限制

- 仅 64 位 Windows 8 / 10 / 11；虚拟机、远程桌面可能不支持桌面复制
- 只录主显示器（多屏请拖动窗口到你想录的屏幕后重启程序，仍以主屏为准）
- 被系统「受保护内容」标记的窗口（部分播放器、DRM 视频）会录成黑屏，这是系统限制
