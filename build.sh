#!/usr/bin/env bash
# 跨平台构建：在 Linux 上用 mingw-w64 生成 Windows 单文件 exe
set -e
mkdir -p build
x86_64-w64-mingw32-windres -I src --codepage=65001 -i src/app.rc -o build/app.res -O coff
x86_64-w64-mingw32-g++-posix -std=c++17 -O2 -mwindows -municode -DUNICODE -D_UNICODE -static \
  -I/tmp/x264-master -o build/LightRecPC.exe src/main.cpp build/app.res \
  /tmp/x264-master/libx264.a \
  -ld3d11 -ldxgi -lmfplat -lmfreadwrite -lmfuuid -lmf -lole32 -loleaut32 -luuid \
  -lshlwapi -lshell32 -lgdi32 -luser32 -lgdiplus -lws2_32 -s
ls -lh build/LightRecPC.exe
