# 轻录 LightRec for Windows

像素风的 Windows 录屏工具：**一个 300 KB 的 exe**，双击就能录，不安装、不带运行库、不写注册表。

作者：**etc** ｜ 版本：1.1.1 ｜ 协议：MIT

![界面](docs/screenshot.png)

---

## 为什么它这么小

| 方案 | 体积 | 内存 |
| --- | --- | --- |
| OBS Studio | 200 MB+ | 300~800 MB |
| 常见国产录屏 | 100 MB+ | 200 MB+ |
| **轻录** | **约 300 KB** | **约 40~90 MB** |

没有 Electron、没有 Qt、没有 .NET、没有第三方库。界面是 GDI 手绘的像素风，录制是 DirectX + Media Foundation 的原生调用。

## 功能

- **像素风界面**：自绘窗口，没有原生控件，跟着系统 DPI 缩放
- **一键录制**：`F9` 开始 / 停止，文件自动存到 `视频\轻录`
- **四档画质**：原画 60 帧 / 原画 30 帧 / 1080P / 720P
- **声音**：系统声音（游戏、视频、音乐）＋ 可选麦克风，混成一条音轨
- **暂停 / 继续**：暂停的时间不计入视频，音画不会错位
- **多显示器**：多屏时可以直接选录哪一块屏
- **鼠标指针**：合成进画面，半透明和彩色指针都支持
- **断流自恢复**：中途改分辨率、弹 UAC、锁屏，会自动重连继续录，不会把文件废掉
- **黑屏自动兜底**：桌面复制拿不到画面（虚拟机、远程桌面、部分播放器）时，自动切到 GDI 兼容模式
- **设置记忆**：画质 / 声音 / 屏幕存在同目录的 `lightrec.ini`，下次打开还在
- **录不到自己**：录制时本程序窗口不会出现在画面里（Win10 2004+）
- **内置 x264，不靠系统编码器**：exe 里自带 H.264 软件编码器，系统删了媒体组件、没有独显也不用管，输出体积和正常 H.264 一样小
- **没有 H.264 也能录**：系统缺少 Media Foundation 编码器（Windows N 版、精简版系统）时，自动改用 GDI+ JPEG + AVI 的兼容模式，画面上会标 `MJPEG`
- **自己建输出字节流**：某些系统没注册 `file://` 的字节流处理程序，`MFCreateSinkWriterFromURL` 会直接失败（0xC00D3E85）。v1.1.2 先用 `MFCreateFile` 建好句柄再交给 SinkWriter，绕开 URL 解析，能救回一部分机器的 MP4 录制
- **兼容模式自动降到 30 帧**：JPEG 编码扛不住 1080P60，选中「原画 60」时会自动按 30 帧录，避免掉帧和 CPU 打满
- **一键自检**：`LightRecPC.exe --selftest` 录 3 秒并告诉你结果

## 技术实现

- **画面**：优先 DXGI Desktop Duplication（GPU 内 `CopyResource`，不经过 CPU 拷贝）；不可用时降级 GDI `BitBlt`，两条后端共用一套 NV12 转换与编码
- **编码**：Media Foundation `IMFSinkWriter`，优先显卡硬件 H.264，失败自动回退软件编码
- **声音**：WASAPI loopback 抓系统声音、WASAPI capture 抓麦克风，重采样到 48 kHz 立体声混音，AAC 128 kbps
- **色彩**：BT.601 限定范围（studio swing）转换，白不溢出、黑不抬灰
- **兜底编码**：没有 MF 编码器时用 GDI+ 编 JPEG、自己封装 AVI（固定帧率、带索引、超 1.8 GB 自动分段），任何 Windows 都能出片
- **时长**：画面静止时每 2 秒补一帧，停止时补最后一帧，视频时长等于真实录制时长
- **内存**：全程流式写 MP4，只有一张暂存纹理 + 一个 NV12 缓冲

## 使用

1. 双击 `LightRecPC.exe`
2. 选画质、勾声音、选屏幕
3. 点「开始录制」或按 **F9**
4. 再按 **F9** 停止，文件在 `C:\Users\<你>\Videos\轻录\`

第一次用建议先自检：命令行执行 `LightRecPC.exe --selftest`，成功会提示「3 秒内写入 N 帧」。

## 构建

需要 mingw-w64（**posix 线程模型**，win32 模型编不过）：

```bash
x86_64-w64-mingw32-windres -I src --codepage=65001 -i src/app.rc -o build/app.res -O coff
x86_64-w64-mingw32-g++-posix -std=c++17 -O2 -mwindows -municode -DUNICODE -D_UNICODE -static \
  -o build/LightRecPC.exe src/main.cpp build/app.res \
  -ld3d11 -ldxgi -lmfplat -lmfreadwrite -lmfuuid -lmf -lole32 -loleaut32 -luuid \
  -lshlwapi -lshell32 -lgdi32 -luser32 -s
```

## 两种录制模式

| 模式 | 何时用 | 格式 | 体积（1080P30） |
| --- | --- | --- | --- |
| H.264（默认） | 系统有 Media Foundation 编码器 | MP4 | 约 3.7 Mbps |
| 内置 H.264（默认） | 任何机器 | AVI | 1080P30 桌面静止 30 秒约 190 KB |
| MJPEG 兼容 | x264 也起不来（极罕见） | AVI | 约 13 Mbps |

Windows 10/11 **N 版**或精简版系统会缺 Media Foundation，装一个「媒体功能包」就能恢复 H.264 小体积录制；不装也能录，只是文件大一些。

## 已知限制

- 仅 64 位 Windows 8 / 10 / 11
- **全屏独占（Exclusive Fullscreen）游戏录不到**——这是 Windows 桌面复制本身的限制，把游戏改成「无边框窗口」即可。所有走桌面复制的录屏工具都一样
- **DRM 保护内容**（Netflix、部分正版播放器）会录成黑屏，系统层面禁止抓取，没有录屏软件能绕过
- 一次录一块屏（多屏可在界面上切换，不能同时录两块）
- 1080P60 时 CPU 占用会上升，配置一般的机器建议 30 帧
