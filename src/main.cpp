// 轻录 for Windows - 像素风极简录屏
// 作者：etc
// 技术：Desktop Duplication (DXGI 1.2) / GDI 双后端 + Media Foundation 硬件编码 (H.264/AAC)
// 零第三方依赖，成品几百 KB，内存占用低。

#define WIN32_LEAN_AND_MEAN
#define WINVER 0x0A00
#define _WIN32_WINNT 0x0A00
#define NOMINMAX
#include <windows.h>
#include <windowsx.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <mmdeviceapi.h>
#include <mmreg.h>
#include <mmsystem.h>
#include <audioclient.h>
#include <shellapi.h>
#include <shlobj.h>
#include <gdiplus.h>

#include <atomic>
#include <mutex>
#include <string>
#include <vector>
#include <thread>
#include <cstdio>
#include <cmath>
#include <cstdarg>

// Media Foundation 属性键（mingw 头文件里缺失）
static const GUID MF_READWRITE_ENABLE_HW_TRANSFORMS_L =
        {0xa634a91c, 0x822b, 0x41b9, {0xa4, 0x94, 0xbd, 0x4d, 0xe4, 0x64, 0x36, 0x12}};
static const GUID MF_SINK_WRITER_DISABLE_THROTTLING_L =
        {0x08b845d8, 0x2b74, 0x4afe, {0x9d, 0x53, 0xbe, 0x16, 0xd2, 0xd5, 0xae, 0x4f}};

// MMDeviceEnumerator 的 CLSID
static const CLSID CLSID_MMDeviceEnumerator_L =
        {0xbcde0395, 0xe52f, 0x467c, {0x8e, 0x3d, 0xc4, 0x57, 0x92, 0x91, 0x69, 0x2e}};

// ------------------------------------------------------------------ 常量

static const wchar_t* APP_NAME = L"轻录";
static const wchar_t* APP_VER = L"1.2.0";
static const wchar_t* APP_AUTHOR = L"etc";

// 像素风调色板
#define C_BG        RGB(16, 14, 25)
#define C_BG_DOT    RGB(25, 22, 40)
#define C_PANEL     RGB(33, 30, 53)
#define C_PANEL_2   RGB(42, 38, 67)
#define C_HI        RGB(70, 64, 104)
#define C_LO        RGB(8, 7, 14)
#define C_TEXT      RGB(235, 233, 248)
#define C_DIM       RGB(140, 135, 178)
#define C_RED       RGB(224, 56, 78)
#define C_RED_HI    RGB(255, 110, 128)
#define C_RED_LO    RGB(140, 28, 44)
#define C_MINT      RGB(76, 226, 194)
#define C_MINT_HI   RGB(140, 255, 226)
#define C_MINT_LO   RGB(26, 116, 100)
#define C_YELLOW    RGB(255, 209, 102)
#define C_BLUE      RGB(116, 132, 255)

// 画质档位：宽, 高(0=原画), 帧率
struct QualityPreset {
    const wchar_t* name;
    int w, h, fps;
};
static const QualityPreset kQualities[] = {
        {L"原画 60", 0, 0, 60},
        {L"原画 30", 0, 0, 30},
        {L"1080P", 1920, 1080, 30},
        {L"720P", 1280, 720, 30},
};
static const int kQualityCount = 4;

// 档位 → CRF（数越小越清晰、文件越大）
static int CrfForQuality(int q) {
    switch (q) {
        case 0: return 24;   // 原画 60：最清晰，体积最大
        case 1: return 28;   // 原画 30：默认，画质中等、体积小
        case 2: return 30;   // 1080P：更省
        default: return 32;  // 720P：最省
    }
}

// ------------------------------------------------------------------ 基础工具

static std::wstring ExeDir() {
    wchar_t buf[MAX_PATH];
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    wchar_t* p = wcsrchr(buf, L'\\');
    if (p) *p = 0;
    return std::wstring(buf);
}

static void Log(const wchar_t* fmt, ...) {
    static std::mutex m;
    std::lock_guard<std::mutex> lock(m);
    std::wstring path = ExeDir() + L"\\lightrec.log";
    FILE* f = _wfopen(path.c_str(), L"a, ccs=UTF-8");
    if (!f) return;
    va_list ap;
    va_start(ap, fmt);
    vfwprintf(f, fmt, ap);
    va_end(ap);
    fwprintf(f, L"\n");
    fclose(f);
}

static std::wstring HrText(HRESULT hr) {
    wchar_t buf[64];
    swprintf(buf, 64, L"0x%08X", (unsigned) hr);
    return buf;
}

static int g_dpi = 96;
static int S(int v) { return MulDiv(v, g_dpi, 96); }

// ------------------------------------------------------------------ BGRA -> NV12

static inline int Clamp255(int v) { return v < 0 ? 0 : (v > 255 ? 255 : v); }

static void BgraToNv12(const BYTE* src, int srcPitch, int sw, int sh,
                       BYTE* dst, int dw, int dh) {
    if (dw <= 0 || dh <= 0 || sw <= 0 || sh <= 0) return;
    BYTE* yPlane = dst;
    BYTE* uvPlane = dst + (size_t) dw * dh;

    if (sw == dw && sh == dh) {
        for (int y = 0; y < dh; y++) {
            const BYTE* s = src + (size_t) y * srcPitch;
            BYTE* d = yPlane + (size_t) y * dw;
            for (int x = 0; x < dw; x++, s += 4) {
                int b = s[0], g = s[1], r = s[2];
                d[x] = (BYTE) (((66 * r + 129 * g + 25 * b + 128) >> 8) + 16);
            }
        }
        for (int y = 0; y < dh; y += 2) {
            const BYTE* s0 = src + (size_t) y * srcPitch;
            const BYTE* s1 = s0 + ((y + 1 < sh) ? srcPitch : 0);
            BYTE* d = uvPlane + (size_t) (y / 2) * dw;
            for (int x = 0; x < dw; x += 2) {
                const BYTE* p0 = s0 + (size_t) x * 4;
                const BYTE* p1 = s0 + (size_t) ((x + 1 < sw) ? x + 1 : x) * 4;
                const BYTE* p2 = s1 + (size_t) x * 4;
                const BYTE* p3 = s1 + (size_t) ((x + 1 < sw) ? x + 1 : x) * 4;
                int r = (p0[2] + p1[2] + p2[2] + p3[2]) >> 2;
                int g = (p0[1] + p1[1] + p2[1] + p3[1]) >> 2;
                int b = (p0[0] + p1[0] + p2[0] + p3[0]) >> 2;
                int u = ((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128;
                int v = ((112 * r - 94 * g - 18 * b + 128) >> 8) + 128;
                d[x] = (BYTE) Clamp255(u);
                d[x + 1] = (BYTE) Clamp255(v);
            }
        }
        return;
    }

    for (int y = 0; y < dh; y++) {
        int sy = (int) ((long long) y * sh / dh);
        const BYTE* s = src + (size_t) sy * srcPitch;
        BYTE* d = yPlane + (size_t) y * dw;
        for (int x = 0; x < dw; x++) {
            int sx = (int) ((long long) x * sw / dw);
            const BYTE* p = s + (size_t) sx * 4;
            d[x] = (BYTE) (((66 * p[2] + 129 * p[1] + 25 * p[0] + 128) >> 8) + 16);
        }
    }
    for (int y = 0; y < dh; y += 2) {
        int sy = (int) ((long long) y * sh / dh);
        const BYTE* s0 = src + (size_t) sy * srcPitch;
        BYTE* d = uvPlane + (size_t) (y / 2) * dw;
        for (int x = 0; x < dw; x += 2) {
            int sx = (int) ((long long) x * sw / dw);
            const BYTE* p = s0 + (size_t) sx * 4;
            int b = p[0], g = p[1], r = p[2];
            int u = ((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128;
            int v = ((112 * r - 94 * g - 18 * b + 128) >> 8) + 128;
            d[x] = (BYTE) Clamp255(u);
            d[x + 1] = (BYTE) Clamp255(v);
        }
    }
}

// ------------------------------------------------------------------ 显示器枚举

struct MonitorInfo {
    RECT rc;
    std::wstring name;
    bool primary;
};

static BOOL CALLBACK MonitorEnumProc(HMONITOR hm, HDC, LPRECT, LPARAM param) {
    std::vector<MonitorInfo>* out = (std::vector<MonitorInfo>*) param;
    MONITORINFOEXW mi = {};
    mi.cbSize = sizeof(mi);
    if (GetMonitorInfoW(hm, &mi)) {
        MonitorInfo info;
        info.rc = mi.rcMonitor;
        info.primary = (mi.dwFlags & MONITORINFOF_PRIMARY) != 0;
        wchar_t buf[128];
        int w = mi.rcMonitor.right - mi.rcMonitor.left;
        int h = mi.rcMonitor.bottom - mi.rcMonitor.top;
        swprintf(buf, 128, L"屏幕 %d · %dx%d", (int) out->size() + 1, w, h);
        info.name = buf;
        out->push_back(info);
    }
    return TRUE;
}

static std::vector<MonitorInfo> EnumMonitors() {
    std::vector<MonitorInfo> list;
    EnumDisplayMonitors(nullptr, nullptr, MonitorEnumProc, (LPARAM) &list);
    if (list.empty()) {
        MonitorInfo info;
        info.rc.left = 0;
        info.rc.top = 0;
        info.rc.right = GetSystemMetrics(SM_CXSCREEN);
        info.rc.bottom = GetSystemMetrics(SM_CYSCREEN);
        info.name = L"主屏幕";
        info.primary = true;
        list.push_back(info);
    }
    // 主屏排前面
    for (size_t i = 0; i < list.size(); i++) {
        if (list[i].primary && i != 0) {
            std::swap(list[0], list[i]);
            break;
        }
    }
    return list;
}

// ------------------------------------------------------------------ 录音（WASAPI）

struct SampleFmt {
    int channels = 0;
    int rate = 0;
    int bits = 0;
    bool isFloat = false;
    bool valid = false;
};

static SampleFmt ParseFormat(const WAVEFORMATEX* wf) {
    SampleFmt f;
    if (!wf) return f;
    f.channels = wf->nChannels;
    f.rate = wf->nSamplesPerSec;
    f.bits = wf->wBitsPerSample;
    if (wf->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) {
        f.isFloat = true;
    } else if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
        const WAVEFORMATEXTENSIBLE* ext = (const WAVEFORMATEXTENSIBLE*) wf;
        if (ext->SubFormat.Data1 == WAVE_FORMAT_IEEE_FLOAT) f.isFloat = true;
        else if (ext->SubFormat.Data1 != WAVE_FORMAT_PCM) return f;
    } else if (wf->wFormatTag != WAVE_FORMAT_PCM) {
        return f;
    }
    f.valid = f.channels > 0 && f.rate > 0 &&
              (f.isFloat ? f.bits == 32 : f.bits == 16);
    return f;
}

class AudioEndpoint {
public:
    bool Open(bool loopback) {
        loopback_ = loopback;
        HRESULT hr = CoCreateInstance(CLSID_MMDeviceEnumerator_L, nullptr,
                                      CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), (void**) &enum_);
        if (FAILED(hr)) return false;
        hr = enum_->GetDefaultAudioEndpoint(loopback ? eRender : eCapture, eConsole, &dev_);
        if (FAILED(hr)) return false;
        hr = dev_->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, (void**) &client_);
        if (FAILED(hr)) return false;

        WAVEFORMATEX* wf = nullptr;
        hr = client_->GetMixFormat(&wf);
        if (FAILED(hr)) return false;
        fmt_ = ParseFormat(wf);
        if (!fmt_.valid) {
            CoTaskMemFree(wf);
            return false;
        }
        DWORD flags = AUDCLNT_STREAMFLAGS_EVENTCALLBACK;
        if (loopback) flags |= AUDCLNT_STREAMFLAGS_LOOPBACK;
        hr = client_->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 1000000, 0, wf, nullptr);
        CoTaskMemFree(wf);
        if (FAILED(hr)) return false;

        event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!event_) return false;
        if (FAILED(client_->SetEventHandle(event_))) return false;
        if (FAILED(client_->GetService(__uuidof(IAudioCaptureClient), (void**) &cap_))) return false;
        if (FAILED(client_->Start())) return false;
        return true;
    }

    void Pump(std::vector<short>& out) {
        if (!cap_) return;
        UINT32 packet = 0;
        while (SUCCEEDED(cap_->GetNextPacketSize(&packet)) && packet > 0) {
            BYTE* data = nullptr;
            UINT32 frames = 0;
            DWORD status = 0;
            if (FAILED(cap_->GetBuffer(&data, &frames, &status, nullptr, nullptr))) break;
            if (frames > 0) {
                bool silent = (status & AUDCLNT_BUFFERFLAGS_SILENT) != 0;
                AppendFrames(silent ? nullptr : data, frames);
            }
            cap_->ReleaseBuffer(frames);
        }
        FlushTo(out);
    }

    ~AudioEndpoint() {
        if (client_) client_->Stop();
        if (cap_) cap_->Release();
        if (client_) client_->Release();
        if (dev_) dev_->Release();
        if (enum_) enum_->Release();
        if (event_) CloseHandle(event_);
    }

    int Channels() const { return fmt_.channels; }
    int Rate() const { return fmt_.rate; }

private:
    void AppendFrames(const BYTE* data, UINT32 frames) {
        int ch = fmt_.channels;
        raw_.reserve(raw_.size() + frames * ch);
        if (!data) {
            raw_.insert(raw_.end(), frames * ch, 0.0f);
            return;
        }
        if (fmt_.isFloat) {
            const float* f = (const float*) data;
            for (UINT32 i = 0; i < frames * (UINT32) ch; i++) raw_.push_back(f[i]);
        } else {
            const short* s = (const short*) data;
            for (UINT32 i = 0; i < frames * (UINT32) ch; i++) raw_.push_back(s[i] / 32768.0f);
        }
    }

    void FlushTo(std::vector<short>& out) {
        if (raw_.empty()) return;
        int ch = fmt_.channels;
        int inFrames = (int) (raw_.size() / ch);
        if (inFrames <= 0) {
            raw_.clear();
            return;
        }
        double step = (double) fmt_.rate / 48000.0;
        for (;;) {
            int i0 = (int) pos_;
            int i1 = i0 + 1;
            if (i1 >= inFrames) break;
            double frac = pos_ - i0;
            float l0 = raw_[(size_t) i0 * ch];
            float r0 = ch > 1 ? raw_[(size_t) i0 * ch + 1] : l0;
            float l1 = raw_[(size_t) i1 * ch];
            float r1 = ch > 1 ? raw_[(size_t) i1 * ch + 1] : l1;
            float l = (float) (l0 + (l1 - l0) * frac);
            float r = (float) (r0 + (r1 - r0) * frac);
            out.push_back((short) (ClampFloat(l) * 32767));
            out.push_back((short) (ClampFloat(r) * 32767));
            pos_ += step;
        }
        int consumed = (int) pos_;
        if (consumed > 0) {
            raw_.erase(raw_.begin(), raw_.begin() + (size_t) consumed * ch);
            pos_ -= consumed;
        }
    }

    static float ClampFloat(float v) { return v > 1.f ? 1.f : (v < -1.f ? -1.f : v); }

    bool loopback_ = false;
    IMMDeviceEnumerator* enum_ = nullptr;
    IMMDevice* dev_ = nullptr;
    IAudioClient* client_ = nullptr;
    IAudioCaptureClient* cap_ = nullptr;
    HANDLE event_ = nullptr;
    SampleFmt fmt_;
    std::vector<float> raw_;
    double pos_ = 0.0;
};


// ------------------------------------------------------------------ AVI(MJPEG) 兜底
// 有些系统（Windows N 版、精简版）根本没有 Media Foundation 的 H.264 编码器，
// 这时候退回 GDI+ 的 JPEG 编码 + AVI 封装，任何 Windows 都能录。

struct AviIdxEntry {
    DWORD id;
    DWORD flags;
    DWORD offset;
    DWORD size;
};

static void W32(FILE* f, DWORD v) {
    BYTE b[4] = {(BYTE) v, (BYTE) (v >> 8), (BYTE) (v >> 16), (BYTE) (v >> 24)};
    fwrite(b, 1, 4, f);
}
static void W16(FILE* f, WORD v) {
    BYTE b[2] = {(BYTE) v, (BYTE) (v >> 8)};
    fwrite(b, 1, 2, f);
}
static void W4C(FILE* f, const char* c) { fwrite(c, 1, 4, f); }

class JpegEncoder {
public:
    bool Init(std::wstring& err) {
        Gdiplus::GdiplusStartupInput in;
        if (Gdiplus::GdiplusStartup(&token_, &in, nullptr) != Gdiplus::Ok) {
            err = L"GDI+ 初始化失败";
            return false;
        }
        UINT num = 0, size = 0;
        Gdiplus::GetImageEncodersSize(&num, &size);
        if (size == 0) {
            err = L"系统没有 JPEG 编码器";
            return false;
        }
        std::vector<BYTE> buf(size);
        Gdiplus::ImageCodecInfo* codecs = (Gdiplus::ImageCodecInfo*) buf.data();
        Gdiplus::GetImageEncoders(num, size, codecs);
        for (UINT i = 0; i < num; i++) {
            if (wcscmp(codecs[i].MimeType, L"image/jpeg") == 0) {
                clsid_ = codecs[i].Clsid;
                ready_ = true;
                break;
            }
        }
        if (!ready_) {
            err = L"系统没有 JPEG 编码器";
            return false;
        }
        return true;
    }

    bool Encode(const BYTE* bgra, int w, int h, int pitch, int quality, std::vector<BYTE>& out) {
        if (!ready_) return false;
        Gdiplus::Bitmap bmp(w, h, pitch, PixelFormat32bppRGB, (BYTE*) bgra);
        if (bmp.GetLastStatus() != Gdiplus::Ok) return false;
        Gdiplus::EncoderParameters ep;
        ep.Count = 1;
        ep.Parameter[0].Guid = Gdiplus::EncoderQuality;
        ep.Parameter[0].Type = Gdiplus::EncoderParameterValueTypeLong;
        ep.Parameter[0].NumberOfValues = 1;
        ep.Parameter[0].Value = &quality;
        IStream* st = nullptr;
        if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &st))) return false;
        bool ok = bmp.Save(st, &clsid_, &ep) == Gdiplus::Ok;
        if (ok) {
            STATSTG stat = {};
            st->Stat(&stat, STATFLAG_NONAME);
            out.resize((size_t) stat.cbSize.QuadPart);
            LARGE_INTEGER z = {};
            st->Seek(z, STREAM_SEEK_SET, nullptr);
            ULONG read = 0;
            st->Read(out.data(), (ULONG) out.size(), &read);
            ok = (read == out.size());
        }
        st->Release();
        return ok;
    }

    ~JpegEncoder() {
        if (token_) Gdiplus::GdiplusShutdown(token_);
    }

private:
    ULONG_PTR token_ = 0;
    CLSID clsid_ = {};
    bool ready_ = false;
};


extern "C" {
#include "x264.h"
}

// BGRA → I420（BT.601 限定范围，和 NV12 路径同一套系数）
static void BgraToI420(const BYTE* src, int pitch, int w, int h,
                       BYTE* yp, BYTE* up, BYTE* vp) {
    for (int y = 0; y < h; y++) {
        const BYTE* s = src + (size_t) y * pitch;
        BYTE* d = yp + (size_t) y * w;
        for (int x = 0; x < w; x++, s += 4) {
            int b = s[0], g = s[1], r = s[2];
            d[x] = (BYTE) (((66 * r + 129 * g + 25 * b + 128) >> 8) + 16);
        }
    }
    for (int y = 0; y < h; y += 2) {
        const BYTE* s0 = src + (size_t) y * pitch;
        const BYTE* s1 = s0 + ((y + 1 < h) ? pitch : 0);
        BYTE* du = up + (size_t) (y / 2) * (w / 2);
        BYTE* dv = vp + (size_t) (y / 2) * (w / 2);
        for (int x = 0; x < w; x += 2) {
            const BYTE* p0 = s0 + (size_t) x * 4;
            const BYTE* p1 = s0 + (size_t) ((x + 1 < w) ? x + 1 : x) * 4;
            const BYTE* p2 = s1 + (size_t) x * 4;
            const BYTE* p3 = s1 + (size_t) ((x + 1 < w) ? x + 1 : x) * 4;
            int r = (p0[2] + p1[2] + p2[2] + p3[2]) >> 2;
            int g = (p0[1] + p1[1] + p2[1] + p3[1]) >> 2;
            int b = (p0[0] + p1[0] + p2[0] + p3[0]) >> 2;
            du[x / 2] = (BYTE) Clamp255((((-38 * r - 74 * g + 112 * b + 128) >> 8) + 128));
            dv[x / 2] = (BYTE) Clamp255((((112 * r - 94 * g - 18 * b + 128) >> 8) + 128));
        }
    }
}

// 内置 x264：CPU 软编 H.264，不依赖系统任何编码器组件
class H264Enc {
public:
    bool Init(int w, int h, int fps, int crf, std::wstring& err) {
        x264_param_t prm;
        const char* preset = ((long long) w * h * fps > 1920LL * 1080 * 45) ? "superfast" : "veryfast";
        if (x264_param_default_preset(&prm, preset, "zerolatency") < 0) {
            err = L"x264 初始化失败";
            return false;
        }
        prm.i_csp = X264_CSP_I420;
        prm.i_width = w;
        prm.i_height = h;
        prm.i_fps_num = fps;
        prm.i_fps_den = 1;
        prm.i_timebase_num = 1;
        prm.i_timebase_den = fps;
        prm.b_annexb = 1;
        prm.b_vfr_input = 0;
        prm.rc.i_rc_method = X264_RC_CRF;
        prm.rc.f_rf_constant = (float) crf;
        int cap = (int) ((long long) w * h * fps / 6000) + 600;
        if (cap < 800) cap = 800;
        prm.rc.i_vbv_max_bitrate = cap;
        prm.rc.i_vbv_buffer_size = cap;
        prm.rc.f_vbv_buffer_init = 0.8f;
        prm.i_keyint_max = fps * 10;   // 关键帧间隔 10 秒：静态画面体积更省
        prm.i_keyint_min = fps * 4;
        prm.i_frame_reference = 1;
        prm.i_threads = 0;
        prm.i_log_level = X264_LOG_NONE;
        prm.analyse.i_me_range = 16;
        if (x264_param_apply_profile(&prm, "main") < 0) {
            err = L"x264 配置失败";
            return false;
        }
        enc_ = x264_encoder_open(&prm);
        if (!enc_) {
            err = L"x264 打开失败";
            return false;
        }
        if (x264_picture_alloc(&in_, X264_CSP_I420, w, h) < 0) {
            err = L"x264 分配图像失败";
            return false;
        }
        w_ = w;
        h_ = h;
        return true;
    }

    bool EncodeBgra(const BYTE* bgra, int pitch, std::vector<BYTE>& out, bool& key) {
        if (!enc_ || !bgra) return false;
        BgraToI420(bgra, pitch, w_, h_, in_.img.plane[0], in_.img.plane[1], in_.img.plane[2]);
        return Encode(out, key);
    }

    bool Repeat(std::vector<BYTE>& out, bool& key) {
        if (!enc_) return false;
        return Encode(out, key);
    }

    void Flush(std::vector<BYTE>& out) {
        out.clear();
        if (!enc_) return;
        x264_nal_t* nals = nullptr;
        int n = 0;
        for (int guard = 0; guard < 64 && x264_encoder_delayed_frames(enc_) > 0; guard++) {
            int sz = x264_encoder_encode(enc_, &nals, &n, nullptr, &out_);
            if (sz <= 0) break;
            for (int i = 0; i < n; i++)
                out.insert(out.end(), nals[i].p_payload, nals[i].p_payload + nals[i].i_payload);
        }
    }

    ~H264Enc() {
        if (enc_) {
            x264_encoder_close(enc_);
            enc_ = nullptr;
        }
        if (allocated_) x264_picture_clean(&in_);
    }

private:
    bool Encode(std::vector<BYTE>& out, bool& key) {
        out.clear();
        key = false;
        in_.i_pts = pts_++;
        in_.i_type = X264_TYPE_AUTO;
        x264_nal_t* nals = nullptr;
        int n = 0;
        int sz = x264_encoder_encode(enc_, &nals, &n, &in_, &out_);
        if (sz < 0) return false;
        for (int i = 0; i < n; i++)
            out.insert(out.end(), nals[i].p_payload, nals[i].p_payload + nals[i].i_payload);
        key = out_.b_keyframe != 0;
        return true;
    }

    x264_t* enc_ = nullptr;
    x264_picture_t in_ = {};
    x264_picture_t out_ = {};
    int w_ = 0, h_ = 0;
    long long pts_ = 0;
    bool allocated_ = true;
};

class AviWriter {
public:
    bool Open(const std::wstring& path, int w, int h, int fps, bool audio,
              const char* fourcc, std::wstring& err) {
        Close();
        path_ = path;
        memcpy(codec_, fourcc, 4);
        w_ = w;
        h_ = h;
        fps_ = fps > 0 ? fps : 30;
        audio_ = audio;
        f_ = _wfopen(path.c_str(), L"wb");
        if (!f_) {
            err = L"无法创建 AVI 文件";
            return false;
        }
        idx_.clear();
        frames_ = 0;
        audioFrames_ = 0;
        WriteHeader();
        return true;
    }

    bool AddVideo(const BYTE* jpeg, DWORD size, bool key = true) {
        if (!f_) return false;
        if (Tell() > 1800LL * 1024 * 1024) {
            // AVI 1.0 单个文件上限，超了自动分段，不打断录制
            std::wstring next = path_;
            int n = 2;
            size_t dot = next.rfind(L'.');
            std::wstring base = dot == std::wstring::npos ? next : next.substr(0, dot);
            wchar_t suf[16];
            swprintf(suf, 16, L"_%d", n);
            while (GetFileAttributesW((base + suf + L".avi").c_str()) != INVALID_FILE_ATTRIBUTES && n < 999)
                n++;
            next = base + suf + L".avi";
            Close();
            std::wstring e2;
            if (!Open(next, w_, h_, fps_, audio_, codec_, e2)) return false;
        }
        WriteChunk("00dc", jpeg, size, true, key);
        frames_++;
        return true;
    }

    bool AddAudio(const BYTE* pcm, DWORD bytes) {
        if (!f_ || !audio_) return true;
        if (Tell() > 1800LL * 1024 * 1024) return true;   // 等下一段再写音频
        WriteChunk("01wb", pcm, bytes, false);
        audioFrames_ += bytes / 4;
        return true;
    }

    void Close() {
        if (!f_) return;
        long long idxPos = Tell();
        W4C(f_, "idx1");
        W32(f_, (DWORD) (idx_.size() * 16));
        for (auto& e : idx_) {
            W32(f_, e.id);
            W32(f_, e.flags);
            W32(f_, e.offset);
            W32(f_, e.size);
        }
        long long end = Tell();

        // 补写各段长度
        Patch32(riffSizePos_, (DWORD) (end - 8));
        Patch32(moviSizePos_, (DWORD) (idxPos - moviStart_));
        Patch32(avihFramesPos_, frames_);
        Patch32(vstrhLenPos_, frames_);
        if (audio_) Patch32(astrhLenPos_, audioFrames_);

        fclose(f_);
        f_ = nullptr;
    }

    bool IsOpen() const { return f_ != nullptr; }
    int Width() const { return w_; }
    int Height() const { return h_; }
    long long VideoFrames() const { return frames_; }

private:
    long long Tell() { return f_ ? _ftelli64(f_) : 0; }

    void Patch32(long long pos, DWORD v) {
        if (!f_ || pos <= 0) return;
        long long cur = _ftelli64(f_);
        _fseeki64(f_, pos, SEEK_SET);
        W32(f_, v);
        _fseeki64(f_, cur, SEEK_SET);
    }

    void WriteHeader() {
        long long start = 0;
        W4C(f_, "RIFF");
        riffSizePos_ = Tell();
        W32(f_, 0);
        W4C(f_, "AVI ");

        // LIST hdrl
        W4C(f_, "LIST");
        long long hdrlSizePos = Tell();
        W32(f_, 0);
        W4C(f_, "hdrl");
        long long hdrlStart = Tell() - 4;

        // avih
        W4C(f_, "avih");
        W32(f_, 56);
        long long avihStart = Tell();
        W32(f_, (DWORD) (1000000 / fps_));      // dwMicroSecPerFrame
        W32(f_, 0);                             // dwMaxBytesPerSec
        W32(f_, 0);                             // dwPaddingGranularity
        W32(f_, 0x10);                          // dwFlags: AVIF_HASINDEX
        avihFramesPos_ = Tell();
        W32(f_, 0);                             // dwTotalFrames
        W32(f_, 0);                             // dwInitialFrames
        W32(f_, audio_ ? 2 : 1);                // dwStreams
        W32(f_, 0);                             // dwSuggestedBufferSize
        W32(f_, (DWORD) w_);                    // dwWidth
        W32(f_, (DWORD) h_);                    // dwHeight
        for (int i = 0; i < 4; i++) W32(f_, 0); // reserved
        (void) avihStart;

        // 视频流
        W4C(f_, "LIST");
        long long strlVPos = Tell();
        W32(f_, 0);
        long long strlVStart = Tell() - 4;
        W4C(f_, "strl");
        W4C(f_, "strh");
        W32(f_, 56);
        long long strhVStart = Tell();
        W4C(f_, "vids");
        W4C(f_, codec_);
        W32(f_, 0);                             // dwFlags
        W16(f_, 0);                             // wPriority
        W16(f_, 0);                             // wLanguage
        W32(f_, 0);                             // dwInitialFrames
        W32(f_, 1);                             // dwScale
        W32(f_, (DWORD) fps_);                  // dwRate
        W32(f_, 0);                             // dwStart
        vstrhLenPos_ = Tell();
        W32(f_, 0);                             // dwLength
        W32(f_, 0);                             // dwSuggestedBufferSize
        W32(f_, 0xFFFFFFFF);                    // dwQuality
        W32(f_, 0);                             // dwSampleSize
        W16(f_, 0); W16(f_, 0); W16(f_, 0); W16(f_, 0);   // rcFrame
        (void) strhVStart;

        W4C(f_, "strf");
        W32(f_, 40);
        W32(f_, 40);                            // biSize
        W32(f_, (DWORD) w_);
        W32(f_, (DWORD) h_);
        W16(f_, 1);                             // biPlanes
        W16(f_, 24);                            // biBitCount
        W4C(f_, codec_);                        // biCompression
        W32(f_, (DWORD) (w_ * h_ * 3));
        W32(f_, 0); W32(f_, 0); W32(f_, 0); W32(f_, 0);

        long long strlVEnd = Tell();
        _fseeki64(f_, strlVPos, SEEK_SET);
        W32(f_, (DWORD) (strlVEnd - strlVStart));
        _fseeki64(f_, strlVEnd, SEEK_SET);

        // 音频流
        if (audio_) {
            W4C(f_, "LIST");
            long long strlAPos = Tell();
            W32(f_, 0);
            long long strlAStart = Tell() - 4;
            W4C(f_, "strl");
            W4C(f_, "strh");
            W32(f_, 56);
            W4C(f_, "auds");
            W32(f_, 0);
            W32(f_, 0);
            W16(f_, 0);
            W16(f_, 0);
            W32(f_, 0);
            W32(f_, 4);                          // dwScale (block align)
            W32(f_, 48000 * 4);                  // dwRate
            W32(f_, 0);
            astrhLenPos_ = Tell();
            W32(f_, 0);                          // dwLength (in samples)
            W32(f_, 0);
            W32(f_, 0xFFFFFFFF);
            W32(f_, 4);                          // dwSampleSize
            W16(f_, 0); W16(f_, 0); W16(f_, 0); W16(f_, 0);

            W4C(f_, "strf");
            W32(f_, 18);
            W16(f_, 1);                          // wFormatTag = PCM
            W16(f_, 2);                          // 声道
            W32(f_, 48000);
            W32(f_, 48000 * 4);
            W16(f_, 4);                          // block align
            W16(f_, 16);                         // bits

            long long strlAEnd = Tell();
            _fseeki64(f_, strlAPos, SEEK_SET);
            W32(f_, (DWORD) (strlAEnd - strlAStart));
            _fseeki64(f_, strlAEnd, SEEK_SET);
        }

        long long hdrlEnd = Tell();
        _fseeki64(f_, hdrlSizePos, SEEK_SET);
        W32(f_, (DWORD) (hdrlEnd - hdrlStart));
        _fseeki64(f_, hdrlEnd, SEEK_SET);

        // LIST movi
        W4C(f_, "LIST");
        moviSizePos_ = Tell();
        W32(f_, 0);
        moviStart_ = Tell();       // 'movi' 开始位置（用于算 chunk 偏移）
        W4C(f_, "movi");
        moviDataPos_ = Tell();
        (void) start;
    }

    void WriteChunk(const char* id, const BYTE* data, DWORD size, bool video, bool key = true) {
        long long pos = Tell();
        W4C(f_, id);
        W32(f_, size);
        fwrite(data, 1, size, f_);
        if (size & 1) {
            BYTE z = 0;
            fwrite(&z, 1, 1, f_);
        }
        AviIdxEntry e;
        e.id = ((DWORD) (BYTE) id[0]) | ((DWORD) (BYTE) id[1] << 8) |
               ((DWORD) (BYTE) id[2] << 16) | ((DWORD) (BYTE) id[3] << 24);
        e.flags = (video && key) ? 0x10 : 0;
        e.offset = (DWORD) (pos - moviDataPos_);
        e.size = size;
        idx_.push_back(e);
    }

    FILE* f_ = nullptr;
    std::wstring path_;
    int w_ = 0, h_ = 0, fps_ = 30;
    bool audio_ = false;
    char codec_[5] = "MJPG";
    long long riffSizePos_ = 0, moviSizePos_ = 0, moviStart_ = 0, moviDataPos_ = 0;
    long long avihFramesPos_ = 0, vstrhLenPos_ = 0, astrhLenPos_ = 0;
    long long frames_ = 0, audioFrames_ = 0;
    std::vector<AviIdxEntry> idx_;
};

// ------------------------------------------------------------------ 录制核心

enum Backend { BACKEND_NONE, BACKEND_DDA, BACKEND_GDI };

class Recorder {
public:
    ~Recorder() { Stop(); }

    bool Start(const RECT& mon, int qWidth, int qHeight, int qFps,
               bool sysAudio, bool micAudio, std::wstring& err, int crf = 25) {
        crf_ = crf;
        err.clear();
        Stop();
        // ---------- 采集后端 ----------
        capRect_ = mon;
        WCHAR* e = nullptr;
        WCHAR* e2 = nullptr;
        IDXGIOutputDuplication* dup = nullptr;
        if (InitDDA(mon, dup, e)) {
            backend_ = BACKEND_DDA;
            dup_ = dup;
        } else {
            std::wstring w(e ? e : L"");
            Log(L"dda 不可用: %ls", w.c_str());
            if (!InitGDI(mon,e2)) {
                err = e2 ? e2 : L"无法截取屏幕";
                return false;
            }
            backend_ = BACKEND_GDI;
            note_ = L"桌面复制不可用，已切兼容模式";
        }
        (void) e;

        // ---------- 目标尺寸 ----------
        int dw = qWidth > 0 ? qWidth : srcW_;
        int dh = qWidth > 0 ? (int) ((long long) qWidth * srcH_ / (srcW_ > 0 ? srcW_ : 1)) : srcH_;
        dw &= ~1;
        dh &= ~1;
        if (dw <= 0 || dh <= 0) {
            err = L"屏幕尺寸异常";
            Stop();
            return false;
        }
        dstW_ = dw;
        dstH_ = dh;
        fps_ = qFps > 0 ? qFps : 30;

        nv12Size_ = (size_t) dstW_ * dstH_ * 3 / 2;
        nv12_.resize(nv12Size_);

        if (!OpenOutput(sysAudio, micAudio, err)) {
            Log(L"open output failed: %ls", err.c_str());
            Stop();
            return false;
        }

        QueryPerformanceFrequency(&freq_);
        QueryPerformanceCounter(&t0_);
        t0Start_ = t0_;
        lastVideoTs_ = -1;
        firstVideoTs_ = -1;
        framesWritten_ = 0;

        running_ = true;
        videoThread_ = std::thread(&Recorder::VideoLoop, this);
        if (audioOn_) audioThread_ = std::thread(&Recorder::AudioLoop, this);
        return true;
    }

    void Pause(bool on) {
        if (on == paused_) return;
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        if (on) {
            pauseStart_ = now;
            paused_ = true;
        } else {
            LONGLONG delta = now.QuadPart - pauseStart_.QuadPart;
            t0_.QuadPart += delta;   // 暂停时间直接从时间轴里扣掉，音画都不会错位
            paused_ = false;
        }
    }

    bool Paused() const { return paused_; }
    bool Running() const { return running_; }

    void Stop() {
        running_ = false;
        if (videoThread_.joinable()) videoThread_.join();
        if (audioThread_.joinable()) audioThread_.join();
        // 最后一帧补到当前时刻，避免视频比实际录制短
        if (!outAvi_ && writer_ && !nv12_.empty() && lastVideoTs_ >= 0 && freq_.QuadPart > 0) {
            LARGE_INTEGER now;
            QueryPerformanceCounter(&now);
            LONGLONG ts = (now.QuadPart - t0_.QuadPart) * 10000000LL / freq_.QuadPart;
            if (ts > lastVideoTs_) {
                WriteSample(videoStream_, nv12_.data(), (DWORD) nv12Size_, ts,
                            10000000LL / (fps_ > 0 ? fps_ : 30));
                lastVideoTs_ = ts;
            }
        }
        if (writer_) {
            writer_->Finalize();
            writer_->Release();
            writer_ = nullptr;
        }
        if (outAvi_) {
            if (h264_ && avi_.IsOpen()) {
                std::vector<BYTE> tail;
                enc_.Flush(tail);
                if (!tail.empty()) avi_.AddVideo(tail.data(), (DWORD) tail.size(), true);
            }
            avi_.Close();
            outAvi_ = false;
        }
        Cleanup();
        framesWritten_ = 0;
        paused_ = false;
    }

    bool HasAudio() const { return audioOn_; }
    int OutputWidth() const { return dstW_; }
    int OutputHeight() const { return dstH_; }
    long long FramesWritten() const { return framesWritten_; }
    std::wstring OutputPath() const { return outPath_; }
    std::wstring Note() const { return note_; }
    bool IsGDI() const { return backend_ == BACKEND_GDI; }
    bool IsAviMode() const { return outAvi_; }
    bool IsH264() const { return outAvi_ && h264_; }

    double ElapsedSeconds() const {
        if (!running_) return 0;
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        LONGLONG d = now.QuadPart - t0_.QuadPart;
        if (d < 0) return 0;
        return (double) d / (double) freq_.QuadPart;
    }

    long long FileBytes() const {
        if (outPath_.empty()) return 0;
        WIN32_FILE_ATTRIBUTE_DATA fad;
        if (!GetFileAttributesExW(outPath_.c_str(), GetFileExInfoStandard, &fad)) return 0;
        return ((long long) fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
    }

    // 单帧抓图，用于自检（--snap）
    bool SnapOnce(const RECT& mon, const std::wstring& bmpPath, std::wstring& err) {
        err.clear();
        capRect_ = mon;
        WCHAR* e = nullptr;
        WCHAR* e2 = nullptr;
        IDXGIOutputDuplication* dup = nullptr;
        if (InitDDA(mon, dup, e)) {
            backend_ = BACKEND_DDA;
            dup_ = dup;
        } else if (InitGDI(mon, e2)) {
            backend_ = BACKEND_GDI;
        } else {
            err = L"截屏初始化失败";
            return false;
        }
        bool ok = false;
        for (int i = 0; i < 40; i++) {
            if (!GrabFrame(200)) { Sleep(50); continue; }
            ok = WriteBmp(framePtr_, framePitch_, srcW_, srcH_, bmpPath);
            ReleaseFrameBuffer();
            break;
        }
        Cleanup();
        if (!ok) err = L"抓不到画面";
        return ok;
    }

private:
    // ---------------- 初始化 ----------------
    bool InitDDA(const RECT& mon, IDXGIOutputDuplication*& outDup, WCHAR*& errMsg) {
        errMsg = nullptr;
        static const wchar_t* kErr = L"";
        (void) kErr;
        if (!device_) {
            D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1,
                                          D3D_FEATURE_LEVEL_10_0};
            HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr,
                                           D3D11_CREATE_DEVICE_BGRA_SUPPORT, levels, 3,
                                           D3D11_SDK_VERSION, &device_, nullptr, &context_);
            if (FAILED(hr)) {
                errMsg = (WCHAR*) L"创建 D3D11 设备失败";
                return false;
            }
        }
        IDXGIDevice* dxgiDev = nullptr;
        if (FAILED(device_->QueryInterface(__uuidof(IDXGIDevice), (void**) &dxgiDev))) {
            errMsg = (WCHAR*) L"获取 DXGI 设备失败";
            return false;
        }
        IDXGIAdapter* adapter = nullptr;
        dxgiDev->GetAdapter(&adapter);
        dxgiDev->Release();
        if (!adapter) {
            errMsg = (WCHAR*) L"没有可用显卡适配器";
            return false;
        }

        IDXGIOutput* target = nullptr;
        DXGI_OUTPUT_DESC targetDesc = {};
        for (UINT i = 0; ; i++) {
            IDXGIOutput* o = nullptr;
            if (adapter->EnumOutputs(i, &o) != S_OK || !o) break;
            DXGI_OUTPUT_DESC od;
            if (SUCCEEDED(o->GetDesc(&od))) {
                if (od.DesktopCoordinates.left == mon.left && od.DesktopCoordinates.top == mon.top) {
                    target = o;
                    targetDesc = od;
                    break;
                }
            }
            o->Release();
        }
        adapter->Release();
        if (!target) {
            errMsg = (WCHAR*) L"显卡没有输出这块屏幕";
            return false;
        }
        IDXGIOutput1* output1 = nullptr;
        HRESULT hr = target->QueryInterface(__uuidof(IDXGIOutput1), (void**) &output1);
        target->Release();
        if (FAILED(hr) || !output1) {
            errMsg = (WCHAR*) L"系统版本过低（需要 Windows 8 以上）";
            return false;
        }
        hr = output1->DuplicateOutput(device_, &outDup);
        output1->Release();
        if (FAILED(hr)) {
            if (hr == DXGI_ERROR_NOT_CURRENTLY_AVAILABLE)
                errMsg = (WCHAR*) L"屏幕被占用（已有别的录制程序）";
            else if (hr == E_NOTIMPL || hr == DXGI_ERROR_UNSUPPORTED)
                errMsg = (WCHAR*) L"当前环境不支持桌面复制（虚拟机 / 远程桌面 / 旧驱动）";
            else
                errMsg = (WCHAR*) L"桌面复制失败";
            return false;
        }
        DXGI_OUTDUPL_DESC desc;
        outDup->GetDesc(&desc);
        srcW_ = desc.ModeDesc.Width;
        srcH_ = desc.ModeDesc.Height;
        if (srcW_ <= 0 || srcH_ <= 0) {
            srcW_ = mon.right - mon.left;
            srcH_ = mon.bottom - mon.top;
        }
        if (!CreateStaging()) {
            outDup->Release();
            outDup = nullptr;
            errMsg = (WCHAR*) L"创建暂存纹理失败";
            return false;
        }
        (void) targetDesc;
        return true;
    }

    bool CreateStaging() {
        if (staging_) {
            staging_->Release();
            staging_ = nullptr;
        }
        D3D11_TEXTURE2D_DESC d = {};
        d.Width = srcW_;
        d.Height = srcH_;
        d.MipLevels = 1;
        d.ArraySize = 1;
        d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        d.SampleDesc.Count = 1;
        d.Usage = D3D11_USAGE_STAGING;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        return SUCCEEDED(device_->CreateTexture2D(&d, nullptr, &staging_));
    }

    bool InitGDI(const RECT& mon, WCHAR*& errMsg) {
        errMsg = nullptr;
        capRect_ = mon;
        srcW_ = mon.right - mon.left;
        srcH_ = mon.bottom - mon.top;
        if (srcW_ <= 0 || srcH_ <= 0) {
            errMsg = (WCHAR*) L"屏幕区域无效";
            return false;
        }
        screenDc_ = GetDC(nullptr);
        if (!screenDc_) {
            errMsg = (WCHAR*) L"无法获取屏幕句柄";
            return false;
        }
        memDc_ = CreateCompatibleDC(screenDc_);
        if (!memDc_) {
            errMsg = (WCHAR*) L"创建内存 DC 失败";
            return false;
        }
        BITMAPINFO bmi = {};
        bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bmi.bmiHeader.biWidth = srcW_;
        bmi.bmiHeader.biHeight = -srcH_;   // 负值 = 自上而下
        bmi.bmiHeader.biPlanes = 1;
        bmi.bmiHeader.biBitCount = 32;
        bmi.bmiHeader.biCompression = BI_RGB;
        void* bits = nullptr;
        dib_ = CreateDIBSection(screenDc_, &bmi, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (!dib_ || !bits) {
            errMsg = (WCHAR*) L"创建位图失败";
            return false;
        }
        oldBmp_ = (HBITMAP) SelectObject(memDc_, dib_);
        dibBits_ = (BYTE*) bits;
        return true;
    }

    // ---------------- 编码输出 ----------------
    bool OpenOutput(bool sysAudio, bool micAudio, std::wstring& err) {
        outPath_ = MakeOutputPath();
        std::wstring last;
        // 先试「自建字节流（绕过 URL 解析）+ 硬件」，再退软件，再退 URL 方式
        const bool combos[4][2] = {{true, true}, {false, true}, {true, false}, {false, false}};
        for (int i = 0; i < 4; i++) {
            std::wstring e;
            if (TryOpenOutput(combos[i][0], sysAudio, micAudio, combos[i][1], e)) return true;
            Log(L"mf attempt hw=%d stream=%d failed: %ls", combos[i][0] ? 1 : 0,
                combos[i][1] ? 1 : 0, e.c_str());
            last = e;
            ResetOutput();
        }
        Log(L"all mf attempts failed, try builtin h264");
        std::wstring e3;
        if (OpenAviOutput(sysAudio, micAudio, true, e3)) return true;
        Log(L"builtin h264 failed (%ls), fallback to mjpeg", e3.c_str());
        ResetOutput();
        std::wstring e4;
        if (OpenAviOutput(sysAudio, micAudio, false, e4)) return true;
        Log(L"mjpeg fallback failed (%ls)", e4.c_str());
        err = last;
        if (!e4.empty()) err += L"；" + e4;
        return false;
    }

    // 没有 Media Foundation 编码器时的兜底：GDI+ JPEG + AVI
    bool OpenAviOutput(bool sysAudio, bool micAudio, bool useH264, std::wstring& err) {
        if (useH264) {
            if (dstW_ & 1) dstW_--;
            if (dstH_ & 1) dstH_--;
        } else if (fps_ > 30) {
            fps_ = 30;   // JPEG 编码扛不住 60 帧，自动降到 30 保证流畅
        }
        std::wstring path = outPath_;
        size_t dot = path.rfind(L'.');
        if (dot != std::wstring::npos) path = path.substr(0, dot);
        path += L".avi";
        if (useH264) {
            if (!enc_.Init(dstW_, dstH_, fps_, crf_, err)) {
                Log(L"x264 init failed: %ls", err.c_str());
                useH264 = false;
            }
        }
        if (!useH264 && !jpg_.Init(err)) return false;

        if (sysAudio) {
            loop_ = new AudioEndpoint();
            if (!loop_->Open(true)) {
                delete loop_;
                loop_ = nullptr;
            }
        }
        if (micAudio) {
            mic_ = new AudioEndpoint();
            if (!mic_->Open(false)) {
                delete mic_;
                mic_ = nullptr;
            }
        }
        bool audio = (loop_ != nullptr || mic_ != nullptr);
        if (!avi_.Open(path, dstW_, dstH_, fps_, audio, useH264 ? "H264" : "MJPG", err)) return false;
        outPath_ = path;
        outAvi_ = true;
        h264_ = useH264;
        audioOn_ = audio;
        audioOk_ = audio;
        note_ = useH264 ? L"内置 H.264 编码（不依赖系统编码器）"
                        : L"没有可用的编码器，已用 MJPEG 兼容模式";
        Log(L"avi start %dx%d@%d codec=%s file=%ls", dstW_, dstH_, fps_,
            useH264 ? "h264" : "mjpeg", path.c_str());
        return true;
    }

    void ResetOutput() {
        delete loop_;
        loop_ = nullptr;
        delete mic_;
        mic_ = nullptr;
        audioOn_ = false;
        audioOk_ = false;
        videoStream_ = 0;
        audioStream_ = 0;
        h264_ = false;
        pending_.clear();
        DeleteFileW(outPath_.c_str());
    }

    bool TryOpenOutput(bool hw, bool sysAudio, bool micAudio, bool useStream, std::wstring& err) {
        IMFAttributes* attrs = nullptr;
        if (FAILED(MFCreateAttributes(&attrs, 4)) || !attrs) {
            err = L"Media Foundation 不可用";
            return false;
        }
        attrs->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING_L, TRUE);
        if (hw) attrs->SetUINT32(MF_READWRITE_ENABLE_HW_TRANSFORMS_L, TRUE);

        IMFSinkWriter* writer = nullptr;
        IMFByteStream* stream = nullptr;
        HRESULT streamHr = E_FAIL;
        if (useStream) {
            // 有些系统没注册 file:// 的字节流处理程序，MFCreateSinkWriterFromURL 会直接失败；
            // 自己建字节流传进去，就能绕开 URL 解析。
            streamHr = MFCreateFile(MF_ACCESSMODE_READWRITE, MF_OPENMODE_DELETE_IF_EXIST,
                                    MF_FILEFLAGS_NONE, outPath_.c_str(), &stream);
        }
        HRESULT hr = MFCreateSinkWriterFromURL(outPath_.c_str(), stream, attrs, &writer);
        if (stream) {
            stream->Release();
            stream = nullptr;
        }
        attrs->Release();
        if (FAILED(hr)) {
            Log(L"create writer failed hw=%d stream=%d hr=%ls (streamInit=%ls)", hw ? 1 : 0,
                useStream ? 1 : 0, HrText(hr).c_str(), HrText(streamHr).c_str());
            err = L"创建编码器失败 " + HrText(hr);
            if (hr == (HRESULT) 0xC00D3E85) err += L"（文件输出句柄不可用）";
            return false;
        }

        IMFMediaType* outType = nullptr;
        MFCreateMediaType(&outType);
        outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        outType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
        int bitrate = dstW_ * dstH_ * fps_ * 6 / 100;
        if (bitrate < 1500000) bitrate = 1500000;
        if (bitrate > 40000000) bitrate = 40000000;
        outType->SetUINT32(MF_MT_AVG_BITRATE, bitrate);
        outType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        MFSetAttributeSize(outType, MF_MT_FRAME_SIZE, dstW_, dstH_);
        MFSetAttributeRatio(outType, MF_MT_FRAME_RATE, fps_, 1);
        MFSetAttributeRatio(outType, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        hr = writer->AddStream(outType, &videoStream_);
        outType->Release();
        if (FAILED(hr)) {
            writer->Release();
            err = L"显卡不支持 H.264 编码（" + HrText(hr) + L"）";
            return false;
        }

        IMFMediaType* inType = nullptr;
        MFCreateMediaType(&inType);
        inType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        inType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
        inType->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        MFSetAttributeSize(inType, MF_MT_FRAME_SIZE, dstW_, dstH_);
        MFSetAttributeRatio(inType, MF_MT_FRAME_RATE, fps_, 1);
        MFSetAttributeRatio(inType, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        hr = writer->SetInputMediaType(videoStream_, inType, nullptr);
        inType->Release();
        if (FAILED(hr)) {
            writer->Release();
            err = L"设置视频输入格式失败 " + HrText(hr);
            return false;
        }

        bool wantAudio = sysAudio || micAudio;
        if (wantAudio) {
            if (sysAudio) {
                loop_ = new AudioEndpoint();
                if (!loop_->Open(true)) {
                    delete loop_;
                    loop_ = nullptr;
                }
            }
            if (micAudio) {
                mic_ = new AudioEndpoint();
                if (!mic_->Open(false)) {
                    delete mic_;
                    mic_ = nullptr;
                }
            }
            audioOn_ = (loop_ != nullptr || mic_ != nullptr);
        }

        if (audioOn_) {
            IMFMediaType* aOut = nullptr;
            MFCreateMediaType(&aOut);
            aOut->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
            aOut->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
            aOut->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
            aOut->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000);
            aOut->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
            aOut->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 16000);
            HRESULT ahr = writer->AddStream(aOut, &audioStream_);
            aOut->Release();
            if (SUCCEEDED(ahr)) {
                IMFMediaType* aIn = nullptr;
                MFCreateMediaType(&aIn);
                aIn->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
                aIn->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
                aIn->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
                aIn->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, 48000);
                aIn->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, 2);
                aIn->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, 4);
                aIn->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, 48000 * 4);
                ahr = writer->SetInputMediaType(audioStream_, aIn, nullptr);
                aIn->Release();
                if (SUCCEEDED(ahr)) audioOk_ = true;
            }
            if (!audioOk_) {
                audioOn_ = false;
                audioStream_ = 0;
            }
        }

        hr = writer->BeginWriting();
        if (FAILED(hr)) {
            writer->Release();
            err = L"启动编码失败 " + HrText(hr);
            return false;
        }
        writer_ = writer;
        Log(L"start %dx%d@%d bitrate=%d audio=%d gdi=%d file=%ls", dstW_, dstH_, fps_, bitrate,
            audioOn_ ? 1 : 0, backend_ == BACKEND_GDI ? 1 : 0, outPath_.c_str());
        return true;
    }

    static std::wstring MakeOutputPath() {
        wchar_t dir[MAX_PATH] = {0};
        std::wstring base;
        if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_MYVIDEO, nullptr, 0, dir))) {
            base = std::wstring(dir) + L"\\轻录";
        } else {
            base = ExeDir() + L"\\录像";
        }
        CreateDirectoryW(base.c_str(), nullptr);
        SYSTEMTIME st;
        GetLocalTime(&st);
        wchar_t name[MAX_PATH];
        swprintf(name, MAX_PATH, L"%ls\\LightRec_%04d%02d%02d_%02d%02d%02d.mp4", base.c_str(),
                 st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
        return name;
    }

    // ---------------- 抓帧 ----------------
    bool GrabFrame(int timeoutMs) {
        if (backend_ == BACKEND_DDA) {
            DXGI_OUTDUPL_FRAME_INFO info = {};
            IDXGIResource* res = nullptr;
            HRESULT hr = dup_->AcquireNextFrame((DWORD) timeoutMs, &info, &res);
            if (hr == DXGI_ERROR_WAIT_TIMEOUT) return false;
            if (hr == DXGI_ERROR_ACCESS_LOST) {
                RecoverDDA();
                return false;
            }
            if (FAILED(hr)) {
                Log(L"AcquireNextFrame failed %ls", HrText(hr).c_str());
                return false;
            }
            ID3D11Texture2D* tex = nullptr;
            if (SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), (void**) &tex))) {
                context_->CopyResource(staging_, tex);
                tex->Release();
            }
            res->Release();
            UpdateCursor(info);
            dup_->ReleaseFrame();

            D3D11_MAPPED_SUBRESOURCE map = {};
            if (FAILED(context_->Map(staging_, 0, D3D11_MAP_READ, 0, &map))) return false;
            framePtr_ = (BYTE*) map.pData;
            framePitch_ = (int) map.RowPitch;
            mapped_ = true;
            ComposeCursor(framePtr_, framePitch_, srcW_, srcH_);
            return true;
        }

        if (backend_ == BACKEND_GDI) {
            if (!screenDc_ || !memDc_) return false;
            if (!BitBlt(memDc_, 0, 0, srcW_, srcH_, screenDc_, capRect_.left, capRect_.top,
                        SRCCOPY | CAPTUREBLT)) {
                return false;
            }
            DrawCursorGDI();
            framePtr_ = dibBits_;
            framePitch_ = srcW_ * 4;
            return true;
        }
        return false;
    }

    void ReleaseFrameBuffer() {
        if (mapped_) {
            context_->Unmap(staging_, 0);
            mapped_ = false;
        }
        framePtr_ = nullptr;
    }

    void DrawCursorGDI() {
        CURSORINFO ci = {};
        ci.cbSize = sizeof(ci);
        if (!GetCursorInfo(&ci)) return;
        if (!(ci.flags & CURSOR_SHOWING) || !ci.hCursor) return;
        ICONINFO ii = {};
        if (!GetIconInfo(ci.hCursor, &ii)) return;
        int x = ci.ptScreenPos.x - capRect_.left - (int) ii.xHotspot;
        int y = ci.ptScreenPos.y - capRect_.top - (int) ii.yHotspot;
        DrawIconEx(memDc_, x, y, ci.hCursor, 0, 0, 0, nullptr, DI_NORMAL);
        if (ii.hbmColor) DeleteObject(ii.hbmColor);
        if (ii.hbmMask) DeleteObject(ii.hbmMask);
    }

    // 桌面复制断流（改分辨率 / UAC / 锁屏）后自动重连，同一次录制不中断
    void RecoverDDA() {
        if (!dup_) return;
        Log(L"dda access lost, recovering");
        dup_->Release();
        dup_ = nullptr;
        for (int i = 0; i < 20 && running_; i++) {
            Sleep(150);
            IDXGIDevice* dxgiDev = nullptr;
            if (FAILED(device_->QueryInterface(__uuidof(IDXGIDevice), (void**) &dxgiDev))) continue;
            IDXGIAdapter* adapter = nullptr;
            dxgiDev->GetAdapter(&adapter);
            dxgiDev->Release();
            if (!adapter) continue;
            IDXGIOutput* target = nullptr;
            for (UINT k = 0; ; k++) {
                IDXGIOutput* o = nullptr;
                if (adapter->EnumOutputs(k, &o) != S_OK || !o) break;
                DXGI_OUTPUT_DESC od;
                if (SUCCEEDED(o->GetDesc(&od)) && od.DesktopCoordinates.left == capRect_.left &&
                    od.DesktopCoordinates.top == capRect_.top) {
                    target = o;
                    break;
                }
                o->Release();
            }
            adapter->Release();
            if (!target) continue;
            IDXGIOutput1* output1 = nullptr;
            HRESULT hr = target->QueryInterface(__uuidof(IDXGIOutput1), (void**) &output1);
            target->Release();
            if (FAILED(hr)) continue;
            IDXGIOutputDuplication* dup = nullptr;
            hr = output1->DuplicateOutput(device_, &dup);
            output1->Release();
            if (FAILED(hr)) continue;
            DXGI_OUTDUPL_DESC desc;
            dup->GetDesc(&desc);
            int nw = desc.ModeDesc.Width, nh = desc.ModeDesc.Height;
            if (nw > 0 && nh > 0 && (nw != srcW_ || nh != srcH_)) {
                srcW_ = nw;
                srcH_ = nh;
                if (!CreateStaging()) {
                    dup->Release();
                    continue;
                }
            }
            dup_ = dup;
            Log(L"dda recovered %dx%d", srcW_, srcH_);
            return;
        }
        Log(L"dda recovery failed");
    }

    // 画面全黑检测：部分播放器走硬件叠加层，桌面复制拿到的是黑屏
    bool FrameLooksBlack() {
        if (!framePtr_) return false;
        int stepX = 37, stepY = 23;
        int bright = 0, total = 0;
        for (int y = 0; y < srcH_; y += stepY) {
            const BYTE* row = framePtr_ + (size_t) y * framePitch_;
            for (int x = 0; x < srcW_; x += stepX) {
                const BYTE* p = row + (size_t) x * 4;
                if (p[0] > 10 || p[1] > 10 || p[2] > 10) bright++;
                total++;
            }
        }
        return total > 0 && (bright * 100 / total) < 2;
    }

    // ---------------- 光标（桌面复制给的是独立位图） ----------------
    void UpdateCursor(const DXGI_OUTDUPL_FRAME_INFO& info) {
        if (info.LastMouseUpdateTime.QuadPart != 0) {
            cursorPos_ = info.PointerPosition.Position;
            cursorVisible_ = info.PointerPosition.Visible != FALSE;
        }
        if (info.PointerShapeBufferSize == 0) return;
        if (info.PointerShapeBufferSize > 4u * 1024u * 1024u) return;
        UINT required = 0;
        DXGI_OUTDUPL_POINTER_SHAPE_INFO si = {};
        cursorShape_.resize(info.PointerShapeBufferSize);
        HRESULT hr = dup_->GetFramePointerShape((UINT) cursorShape_.size(), cursorShape_.data(),
                                               &required, &si);
        if (hr == DXGI_ERROR_MORE_DATA) {
            cursorShape_.resize(required);
            hr = dup_->GetFramePointerShape(required, cursorShape_.data(), &required, &si);
        }
        if (FAILED(hr)) {
            cursorValid_ = false;
            return;
        }
        cursorInfo_ = si;
        cursorValid_ = true;
    }

    void ComposeCursor(BYTE* dst, int pitch, int w, int h) {
        if (!cursorVisible_ || !cursorValid_) return;
        if (cursorInfo_.Type != DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR &&
            cursorInfo_.Type != DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR) return;
        int cw = (int) cursorInfo_.Width, ch = (int) cursorInfo_.Height;
        int cp = (int) (cursorInfo_.Pitch ? cursorInfo_.Pitch : (UINT) cw * 4);
        if (cw <= 0 || ch <= 0 || cp < cw * 4) return;
        if (cursorShape_.size() < (size_t) cp * ch) return;
        // 指针坐标是虚拟桌面坐标，减去这块屏的左上角
        int x0 = (int) cursorPos_.x - capRect_.left;
        int y0 = (int) cursorPos_.y - capRect_.top;
        for (int y = 0; y < ch; y++) {
            int dy = y0 + y;
            if (dy < 0 || dy >= h) continue;
            BYTE* drow = dst + (size_t) dy * (size_t) pitch;
            const BYTE* srow = cursorShape_.data() + (size_t) y * (size_t) cp;
            for (int x = 0; x < cw; x++) {
                int dx = x0 + x;
                if (dx < 0 || dx >= w) continue;
                const BYTE* s = srow + (size_t) x * 4;
                BYTE* d = drow + (size_t) dx * 4;
                BYTE sb = s[0], sg = s[1], sr = s[2], sa = s[3];
                if (cursorInfo_.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR) {
                    if (sa == 0) continue;
                    d[0] = (BYTE) (d[0] ^ sb);
                    d[1] = (BYTE) (d[1] ^ sg);
                    d[2] = (BYTE) (d[2] ^ sr);
                } else {
                    if (sa == 0) continue;
                    if (sa == 255) {
                        d[0] = sb;
                        d[1] = sg;
                        d[2] = sr;
                    } else {
                        int a = sa;
                        d[0] = (BYTE) ((sb * a + d[0] * (255 - a)) / 255);
                        d[1] = (BYTE) ((sg * a + d[1] * (255 - a)) / 255);
                        d[2] = (BYTE) ((sr * a + d[2] * (255 - a)) / 255);
                    }
                }
                d[3] = 255;
            }
        }
    }

    const BYTE* OutputBgra(int& pitch) {
        if (!framePtr_) return nullptr;
        if (srcW_ == dstW_ && srcH_ == dstH_) {
            pitch = framePitch_;
            return framePtr_;
        }
        size_t need = (size_t) dstW_ * dstH_ * 4;
        if (scaleBuf_.size() < need) scaleBuf_.resize(need);
        for (int y = 0; y < dstH_; y++) {
            int sy = (int) ((long long) y * srcH_ / dstH_);
            const BYTE* src = framePtr_ + (size_t) sy * framePitch_;
            BYTE* dst = scaleBuf_.data() + (size_t) y * dstW_ * 4;
            for (int x = 0; x < dstW_; x++) {
                int sx = (int) ((long long) x * srcW_ / dstW_);
                memcpy(dst + (size_t) x * 4, src + (size_t) sx * 4, 4);
            }
        }
        pitch = dstW_ * 4;
        return scaleBuf_.data();
    }

    // ---------------- 循环 ----------------
    LONGLONG NowHns() const {
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        return (now.QuadPart - t0_.QuadPart) * 10000000LL / freq_.QuadPart;
    }

    void CatchUp(long long want, int cap) {
        int n = 0;
        while (avi_.IsOpen() && avi_.VideoFrames() < want && n < cap) {
            bool key = false;
            if (h264_) {
                if (!enc_.Repeat(nalBuf_, key) || nalBuf_.empty()) break;
                if (!avi_.AddVideo(nalBuf_.data(), (DWORD) nalBuf_.size(), key)) break;
            } else {
                if (jpegBuf_.empty()) break;
                if (!avi_.AddVideo(jpegBuf_.data(), (DWORD) jpegBuf_.size(), false)) break;
            }
            framesWritten_++;
            n++;
        }
    }

    void VideoLoop() {
        LONGLONG frameHns = 10000000LL / fps_;
        LONGLONG nextTs = 0;
        int blackRun = 0;
        bool switchedToGDI = false;

        while (running_) {
            if (paused_) {
                Sleep(10);
                continue;
            }
            if (backend_ == BACKEND_GDI) {
                LONGLONG now = NowHns();
                if (now < nextTs) {
                    Sleep(2);
                    continue;
                }
            }
            if (!GrabFrame(backend_ == BACKEND_DDA ? 200 : 40)) {
                // 画面没变化（桌面复制只在有变化时出帧）：隔一段时间补一帧，
                // 这样视频时长/进度条仍然正确，静止画面也不会出现时间轴断层
                if (outAvi_) {
                    // 画面没动也要撑住时长：H.264 补 P-skip 帧几乎不占体积
                    long long want = (long long) ((double) NowHns() * fps_ / 10000000.0);
                    if (avi_.VideoFrames() < want) CatchUp(want, 40);
                    if (!avi_.IsOpen()) break;
                }
                if (!outAvi_ && framesWritten_ > 0 && lastVideoTs_ >= 0 && !nv12_.empty()) {
                    LONGLONG nowTs = NowHns();
                    if (nowTs - lastVideoTs_ > 20000000LL) {
                        LONGLONG ts = nowTs;
                        if (ts > lastVideoTs_) {
                            WriteSample(videoStream_, nv12_.data(), (DWORD) nv12Size_, ts, frameHns);
                            lastVideoTs_ = ts;
                            framesWritten_++;
                        }
                    }
                }
                continue;
            }

            LONGLONG tsPre = NowHns();
            if (tsPre < nextTs - frameHns / 2) {
                ReleaseFrameBuffer();
                continue;
            }

            // 全黑自动切兼容模式
            if (!switchedToGDI && backend_ == BACKEND_DDA) {
                if (FrameLooksBlack()) {
                    if (++blackRun >= 24) {
                        Log(L"detected black frames, switching to gdi");
                        switchedToGDI = true;
                        if (dup_) {
                            dup_->Release();
                            dup_ = nullptr;
                        }
                        WCHAR* ge = nullptr;
                        if (InitGDI(capRect_, ge)) {
                            backend_ = BACKEND_GDI;
                            note_ = L"检测到黑屏，已切兼容模式";
                        } else {
                            note_ = L"画面全黑：该内容受系统保护，无法录制";
                        }
                    }
                } else {
                    blackRun = 0;
                }
            }

            if (outAvi_) {
                int pitch = 0;
                const BYTE* bgra = OutputBgra(pitch);
                bool ok = true;
                bool key = true;
                if (h264_) {
                    ok = bgra && enc_.EncodeBgra(bgra, pitch, nalBuf_, key);
                    ReleaseFrameBuffer();
                    if (ok && !nalBuf_.empty())
                        ok = avi_.AddVideo(nalBuf_.data(), (DWORD) nalBuf_.size(), key);
                } else {
                    ok = bgra && jpg_.Encode(bgra, dstW_, dstH_, pitch, 65, jpegBuf_) &&
                         avi_.AddVideo(jpegBuf_.data(), (DWORD) jpegBuf_.size(), true);
                    ReleaseFrameBuffer();
                }
                if (!ok) {
                    Log(L"encode/avi write failed");
                    break;
                }
                LONGLONG tsA = NowHns();
                lastVideoTs_ = tsA;
                nextTs = tsA + frameHns - frameHns / 10;
                framesWritten_++;
                // AVI 固定帧率：编码跟不上目标帧率就补帧，播放速度才不会跑偏
                long long want = (long long) ((double) tsA * fps_ / 10000000.0);
                CatchUp(want, 120);
                if (!avi_.IsOpen()) break;
                continue;
            }

            BgraToNv12(framePtr_, framePitch_, srcW_, srcH_, nv12_.data(), dstW_, dstH_);
            ReleaseFrameBuffer();

            LONGLONG ts = NowHns();
            if (ts <= lastVideoTs_) ts = lastVideoTs_ + 10000;
            nextTs = ts + frameHns - frameHns / 10;

            if (!WriteSample(videoStream_, nv12_.data(), (DWORD) nv12Size_, ts, frameHns)) {
                Log(L"video write failed");
                break;
            }
            lastVideoTs_ = ts;
            if (firstVideoTs_ < 0) firstVideoTs_ = ts;
            framesWritten_++;
        }
        running_ = false;
    }

    void AudioLoop() {
        const int BLOCK = 960;
        std::vector<short> tmp;
        LONGLONG written = 0;
        LONGLONG blockHns = 200000;
        LONGLONG audioBase = -1;
        ULONGLONG waitStart = GetTickCount64();

        while (running_) {
            if (paused_) {
                Sleep(10);
                continue;
            }
            if (loop_) {
                tmp.clear();
                loop_->Pump(tmp);
                if (!tmp.empty()) pending_.insert(pending_.end(), tmp.begin(), tmp.end());
            }
            if (mic_) {
                tmp.clear();
                mic_->Pump(tmp);
                size_t n = tmp.size();
                if (pending_.size() < n) pending_.resize(n, 0);
                for (size_t i = 0; i < n; i++) {
                    int v = pending_[i] + tmp[i];
                    pending_[i] = (short) (v > 32767 ? 32767 : (v < -32768 ? -32768 : v));
                }
            }
            const size_t maxPending = 48000 * 2 * 3;
            if (pending_.size() > maxPending) {
                pending_.erase(pending_.begin(), pending_.begin() + (pending_.size() - maxPending));
            }
            if (audioBase < 0) {
                LONGLONG v = firstVideoTs_;
                if (v >= 0) audioBase = v;
                else if (GetTickCount64() - waitStart > 300) audioBase = 0;
            }
            while (audioBase >= 0 && pending_.size() >= (size_t) BLOCK * 2 && running_) {
                if (outAvi_) {
                    if (!avi_.AddAudio((const BYTE*) pending_.data(), BLOCK * 4)) break;
                } else {
                    LONGLONG ts = audioBase + written * 10000000LL / 48000 + audioSkipHns_;
                    if (!WriteSample(audioStream_, pending_.data(), BLOCK * 4, ts, blockHns)) break;
                }
                pending_.erase(pending_.begin(), pending_.begin() + BLOCK * 2);
                written += BLOCK;
            }
            Sleep(8);
        }
    }

    bool WriteSample(DWORD stream, const void* data, DWORD bytes, LONGLONG ts, LONGLONG dur) {
        IMFMediaBuffer* buf = nullptr;
        if (FAILED(MFCreateMemoryBuffer(bytes, &buf))) return false;
        BYTE* p = nullptr;
        if (FAILED(buf->Lock(&p, nullptr, nullptr))) {
            buf->Release();
            return false;
        }
        memcpy(p, data, bytes);
        buf->Unlock();
        buf->SetCurrentLength(bytes);

        IMFSample* sample = nullptr;
        if (FAILED(MFCreateSample(&sample))) {
            buf->Release();
            return false;
        }
        sample->AddBuffer(buf);
        sample->SetSampleTime(ts);
        sample->SetSampleDuration(dur);

        HRESULT hr;
        {
            std::lock_guard<std::mutex> lock(writeMutex_);
            hr = writer_ ? writer_->WriteSample(stream, sample) : E_FAIL;
        }
        sample->Release();
        buf->Release();
        return SUCCEEDED(hr);
    }

    static bool WriteBmp(const BYTE* bgra, int pitch, int w, int h, const std::wstring& path) {
        FILE* f = _wfopen(path.c_str(), L"wb");
        if (!f) return false;
        BITMAPFILEHEADER fh = {};
        BITMAPINFOHEADER ih = {};
        ih.biSize = sizeof(ih);
        ih.biWidth = w;
        ih.biHeight = -h;
        ih.biPlanes = 1;
        ih.biBitCount = 32;
        ih.biCompression = BI_RGB;
        ih.biSizeImage = (DWORD) ((size_t) w * h * 4);
        fh.bfType = 0x4D42;
        fh.bfOffBits = sizeof(fh) + sizeof(ih);
        fh.bfSize = fh.bfOffBits + ih.biSizeImage;
        fwrite(&fh, sizeof(fh), 1, f);
        fwrite(&ih, sizeof(ih), 1, f);
        for (int y = 0; y < h; y++) {
            const BYTE* row = bgra + (size_t) y * pitch;
            for (int x = 0; x < w; x++) {
                BYTE px[4] = {row[x * 4], row[x * 4 + 1], row[x * 4 + 2], 255};
                fwrite(px, 4, 1, f);
            }
        }
        fclose(f);
        return true;
    }

    void Cleanup() {
        if (dup_) {
            dup_->Release();
            dup_ = nullptr;
        }
        if (staging_) {
            staging_->Release();
            staging_ = nullptr;
        }
        if (context_) {
            context_->Release();
            context_ = nullptr;
        }
        if (device_) {
            device_->Release();
            device_ = nullptr;
        }
        if (oldBmp_ && memDc_) SelectObject(memDc_, oldBmp_);
        oldBmp_ = nullptr;
        if (dib_) {
            DeleteObject(dib_);
            dib_ = nullptr;
        }
        if (memDc_) {
            DeleteDC(memDc_);
            memDc_ = nullptr;
        }
        if (screenDc_) {
            ReleaseDC(nullptr, screenDc_);
            screenDc_ = nullptr;
        }
        dibBits_ = nullptr;
        delete loop_;
        loop_ = nullptr;
        delete mic_;
        mic_ = nullptr;
        backend_ = BACKEND_NONE;
    }

    // D3D / DXGI
    ID3D11Device* device_ = nullptr;
    ID3D11DeviceContext* context_ = nullptr;
    IDXGIOutputDuplication* dup_ = nullptr;
    ID3D11Texture2D* staging_ = nullptr;
    Backend backend_ = BACKEND_NONE;
    RECT capRect_ = {};
    int srcW_ = 0, srcH_ = 0;

    // GDI
    HDC screenDc_ = nullptr;
    HDC memDc_ = nullptr;
    HBITMAP dib_ = nullptr;
    HBITMAP oldBmp_ = nullptr;
    BYTE* dibBits_ = nullptr;

    // 当前帧
    BYTE* framePtr_ = nullptr;
    int framePitch_ = 0;
    bool mapped_ = false;

    // 光标
    std::vector<BYTE> cursorShape_;
    DXGI_OUTDUPL_POINTER_SHAPE_INFO cursorInfo_ = {};
    bool cursorValid_ = false;
    bool cursorVisible_ = false;
    POINT cursorPos_ = {0, 0};

    // 输出
    AviWriter avi_;
    JpegEncoder jpg_;
    H264Enc enc_;
    int crf_ = 25;
    bool h264_ = false;
    std::vector<BYTE> nalBuf_;
    bool outAvi_ = false;
    std::vector<BYTE> scaleBuf_;
    std::vector<BYTE> jpegBuf_;
    IMFSinkWriter* writer_ = nullptr;
    DWORD videoStream_ = 0, audioStream_ = 0;
    int dstW_ = 0, dstH_ = 0, fps_ = 30;
    std::vector<BYTE> nv12_;
    size_t nv12Size_ = 0;
    std::wstring outPath_;
    std::wstring note_;
    bool mfStarted_ = false;

    AudioEndpoint* loop_ = nullptr;
    AudioEndpoint* mic_ = nullptr;
    bool audioOn_ = false;
    bool audioOk_ = false;
    std::vector<short> pending_;

    std::atomic<bool> running_{false};
    std::atomic<bool> paused_{false};
    std::atomic<long long> framesWritten_{0};
    std::atomic<LONGLONG> firstVideoTs_{-1};
    LONGLONG lastVideoTs_ = -1;
    LONGLONG audioSkipHns_ = 0;
    LARGE_INTEGER t0_ = {};
    LARGE_INTEGER t0Start_ = {};
    LARGE_INTEGER pauseStart_ = {};
    LARGE_INTEGER freq_ = {};
    std::mutex writeMutex_;
    std::thread videoThread_, audioThread_;
};

// ------------------------------------------------------------------ 像素风界面

enum {
    BTN_NONE = 0,
    BTN_REC = 1,
    BTN_PAUSE,
    BTN_FOLDER,
    BTN_MIN,
    BTN_CLOSE,
    BTN_Q0,
    BTN_Q1,
    BTN_Q2,
    BTN_Q3,
    BTN_SYS,
    BTN_MIC,
    BTN_MON0 = 30,   // 显示器按钮从 30 开始
    BTN_SNAP = 60
};

struct HotZone {
    RECT rc;
    int id;
};

static Recorder g_rec;
static HWND g_hwnd = nullptr;
static HFONT g_fSmall = nullptr, g_fBody = nullptr, g_fBold = nullptr, g_fBig = nullptr;
static std::vector<HotZone> g_zones;
static std::vector<MonitorInfo> g_mons;
static int g_hover = BTN_NONE;
static int g_press = BTN_NONE;
static bool g_recording = false;
static bool g_paused = false;
static int g_quality = 1;
static int g_monitor = 0;
static bool g_sys = true;
static bool g_mic = false;
static std::wstring g_msg;
static std::wstring g_note;
static bool g_blink = false;
static int g_clientW = 520, g_clientH = 400;

static int CALLBACK FontEnumProc(const LOGFONTW*, const TEXTMETRICW*, DWORD, LPARAM lp) {
    *(bool*) lp = true;
    return 0;
}

static bool FontExists(const wchar_t* face) {
    LOGFONTW lf = {};
    lf.lfCharSet = DEFAULT_CHARSET;
    wcsncpy(lf.lfFaceName, face, 31);
    bool found = false;
    HDC dc = GetDC(nullptr);
    EnumFontFamiliesExW(dc, &lf, FontEnumProc, (LPARAM) &found, 0);
    ReleaseDC(nullptr, dc);
    return found;
}

static bool g_hasSimsun = false;

static std::wstring IniPath() { return ExeDir() + L"\\lightrec.ini"; }

static void LoadSettings() {
    std::wstring ini = IniPath();
    g_quality = GetPrivateProfileIntW(L"lightrec", L"quality", 1, ini.c_str());
    g_sys = GetPrivateProfileIntW(L"lightrec", L"sys", 1, ini.c_str()) != 0;
    g_mic = GetPrivateProfileIntW(L"lightrec", L"mic", 0, ini.c_str()) != 0;
    g_monitor = GetPrivateProfileIntW(L"lightrec", L"monitor", 0, ini.c_str());
    if (g_quality < 0 || g_quality >= kQualityCount) g_quality = 1;
    if (g_monitor < 0) g_monitor = 0;
}

static void SaveSettings() {
    std::wstring ini = IniPath();
    wchar_t buf[16];
    swprintf(buf, 16, L"%d", g_quality);
    WritePrivateProfileStringW(L"lightrec", L"quality", buf, ini.c_str());
    WritePrivateProfileStringW(L"lightrec", L"sys", g_sys ? L"1" : L"0", ini.c_str());
    WritePrivateProfileStringW(L"lightrec", L"mic", g_mic ? L"1" : L"0", ini.c_str());
    swprintf(buf, 16, L"%d", g_monitor);
    WritePrivateProfileStringW(L"lightrec", L"monitor", buf, ini.c_str());
}

static void MakeFonts() {
    if (g_fSmall) DeleteObject(g_fSmall);
    if (g_fBody) DeleteObject(g_fBody);
    if (g_fBold) DeleteObject(g_fBold);
    if (g_fBig) DeleteObject(g_fBig);
    // 宋体在小字号带点阵，最接近像素字；没有就退到雅黑（开抗锯齿保证可读）
    g_hasSimsun = FontExists(L"宋体");
    const wchar_t* face = g_hasSimsun ? L"宋体" : L"Microsoft YaHei UI";
    BYTE quality = g_hasSimsun ? NONANTIALIASED_QUALITY : ANTIALIASED_QUALITY;
    auto mk = [&](int px, int weight) {
        return CreateFontW(-MulDiv(px, g_dpi, 96), 0, 0, 0, weight, 0, 0, 0, DEFAULT_CHARSET,
                           OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, quality,
                           DEFAULT_PITCH | FF_MODERN, face);
    };
    g_fSmall = mk(13, FW_NORMAL);
    g_fBody = mk(15, FW_NORMAL);
    g_fBold = mk(16, FW_BOLD);
    g_fBig = mk(23, FW_BOLD);
}

static void Fill(HDC dc, RECT r, COLORREF c) {
    HBRUSH b = CreateSolidBrush(c);
    FillRect(dc, &r, b);
    DeleteObject(b);
}

static void Bevel(HDC dc, RECT r, COLORREF face, COLORREF hi, COLORREF lo, bool pressed, int t = 2) {
    Fill(dc, r, face);
    RECT a = r;
    if (!pressed) {
        // 上左亮
        RECT hl = {r.left, r.top, r.right, r.top + t};
        Fill(dc, hl, hi);
        RECT vl = {r.left, r.top, r.left + t, r.bottom};
        Fill(dc, vl, hi);
        // 下右暗
        RECT hd = {r.left, r.bottom - t, r.right, r.bottom};
        Fill(dc, hd, lo);
        RECT vd = {r.right - t, r.top, r.right, r.bottom};
        Fill(dc, vd, lo);
    } else {
        RECT hl = {r.left, r.top, r.right, r.top + t};
        Fill(dc, hl, lo);
        RECT vl = {r.left, r.top, r.left + t, r.bottom};
        Fill(dc, vl, lo);
        RECT hd = {r.left, r.bottom - t, r.right, r.bottom};
        Fill(dc, hd, hi);
        RECT vd = {r.right - t, r.top, r.right, r.bottom};
        Fill(dc, vd, hi);
    }
    (void) a;
}

static void Pixel(HDC dc, int x, int y, int w, int h, COLORREF c) {
    RECT r = {x, y, x + w, y + h};
    Fill(dc, r, c);
}

static void TextIn(HDC dc, const wchar_t* s, RECT r, COLORREF color, HFONT f, UINT flags) {
    HFONT old = (HFONT) SelectObject(dc, f);
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, color);
    DrawTextW(dc, s, -1, &r, flags | DT_NOPREFIX);
    SelectObject(dc, old);
}

static void AddZone(RECT r, int id) {
    HotZone z;
    z.rc = r;
    z.id = id;
    g_zones.push_back(z);
}

static int HitTest(POINT p) {
    for (size_t i = g_zones.size(); i-- > 0;) {
        RECT r = g_zones[i].rc;
        if (p.x >= r.left && p.x < r.right && p.y >= r.top && p.y < r.bottom) return g_zones[i].id;
    }
    return BTN_NONE;
}

static void FormatTime(double sec, wchar_t* buf, size_t n) {
    int s = (int) sec;
    swprintf(buf, n, L"%02d:%02d", s / 60, s % 60);
}

static void FormatSize(long long bytes, wchar_t* buf, size_t n) {
    if (bytes >= 1024LL * 1024 * 1024)
        swprintf(buf, n, L"%.2f GB", (double) bytes / 1073741824.0);
    else if (bytes >= 1024 * 1024)
        swprintf(buf, n, L"%.1f MB", (double) bytes / 1048576.0);
    else
        swprintf(buf, n, L"%lld KB", bytes / 1024);
}

// 实际布局计算（返回窗口高度）
static int BuildLayout() {
    g_zones.clear();
    const int M = S(16);
    int w = g_clientW;
    int y = S(44);

    // 标题栏的「最小化 / 关闭」也要能点
    {
        int tb = S(44);
        for (int i = 0; i < 2; i++) {
            int bx = w - S(64) + i * S(30);
            RECT r = {bx, 0, bx + S(30), tb};
            AddZone(r, (i == 0) ? BTN_MIN : BTN_CLOSE);
        }
    }

    int statusH = S(66);
    RECT rcStatus = {M, y, w - M, y + statusH};
    y += statusH + S(18);

    // 画质标题 + 4 个按钮
    y += S(20);
    int gap = S(6);
    int bw = (w - 2 * M - gap * 3) / 4;
    for (int i = 0; i < kQualityCount; i++) {
        RECT r = {M + i * (bw + gap), y, M + i * (bw + gap) + bw, y + S(32)};
        AddZone(r, BTN_Q0 + i);
    }
    y += S(32) + S(14);

    // 声音两个开关
    RECT rcSys = {M, y, M + S(150), y + S(24)};
    RECT rcMic = {M + w / 2, y, M + w / 2 + S(150), y + S(24)};
    AddZone(rcSys, BTN_SYS);
    AddZone(rcMic, BTN_MIC);
    y += S(24) + S(16);

    // 主按钮行
    int h = S(48);
    RECT rcRec = {M, y, M + S(214), y + h};
    RECT rcPause = {M + S(214) + S(8), y, M + S(214) + S(8) + S(96), y + h};
    RECT rcFolder = {M + S(214) + S(8) + S(96) + S(8), y, w - M, y + h};
    AddZone(rcRec, BTN_REC);
    AddZone(rcPause, BTN_PAUSE);
    AddZone(rcFolder, BTN_FOLDER);
    y += h + S(12);

    // 显示器选择（只有多屏才显示）
    if (g_mons.size() > 1) {
        int n = (int) g_mons.size();
        if (n > 4) n = 4;
        int mw = (w - 2 * M - gap * (n - 1)) / n;
        for (int i = 0; i < n; i++) {
            RECT r = {M + i * (mw + gap), y, M + i * (mw + gap) + mw, y + S(26)};
            AddZone(r, BTN_MON0 + i);
        }
        y += S(26) + S(10);
    }

    // 消息行
    y += S(18) + S(10);
    // 底栏
    int total = y + S(20) + S(20);
    return total;
}

static void DrawUi(HDC dc) {
    int w = g_clientW, h = g_clientH;

    // 背景 + 点阵
    Fill(dc, {0, 0, w, h}, C_BG);
    for (int yy = 0; yy < h; yy += S(8)) {
        for (int xx = (yy / S(8) % 2) ? S(4) : 0; xx < w; xx += S(8)) {
            Pixel(dc, xx, yy, 1, 1, C_BG_DOT);
        }
    }

    // 外框：像老游戏窗口那样描一圈
    {
        RECT fr = {0, 0, w, h};
        HBRUSH b = CreateSolidBrush(C_LO);
        FrameRect(dc, &fr, b);
        DeleteObject(b);
        RECT fr2 = {1, 1, w - 1, h - 1};
        HBRUSH b2 = CreateSolidBrush(C_HI);
        FrameRect(dc, &fr2, b2);
        DeleteObject(b2);
    }

    // 标题栏
    int tb = S(44);
    Fill(dc, {0, 0, w, tb}, C_PANEL);
    Pixel(dc, 0, tb - 2, w, 2, C_LO);
    // 图标：3 个像素方块
    int ix = S(16), iy = tb / 2 - S(6);
    Pixel(dc, ix, iy, S(4), S(4), C_RED);
    Pixel(dc, ix + S(5), iy, S(4), S(4), C_YELLOW);
    Pixel(dc, ix + S(10), iy, S(4), S(4), C_MINT);
    RECT rcTitle = {ix + S(20), 0, w - S(70), tb};
    TextIn(dc, L"轻 录 ｜ LightRec", rcTitle, C_TEXT, g_fBold, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

    // 窗口按钮
    for (int i = 0; i < 2; i++) {
        int id = (i == 0) ? BTN_MIN : BTN_CLOSE;
        int bx = w - S(64) + i * S(30);
        RECT r = {bx, 0, bx + S(30), tb};
        bool hover = (g_hover == id);
        Fill(dc, r, hover ? (id == BTN_CLOSE ? C_RED : C_PANEL_2) : C_PANEL);
        if (id == BTN_MIN) {
            Pixel(dc, bx + S(10), tb / 2 + S(2), S(10), S(2), C_TEXT);
        } else {
            Pixel(dc, bx + S(10), tb / 2 - S(4), S(10), S(2), C_TEXT);
            Pixel(dc, bx + S(10), tb / 2 + S(3), S(10), S(2), C_TEXT);
        }
    }

    const int M = S(16);
    int y = S(44);

    // ---------------- 状态面板
    RECT rcS = {M, y, w - M, y + S(66)};
    Fill(dc, rcS, C_LO);
    RECT rcS2 = {rcS.left + 2, rcS.top + 2, rcS.right - 2, rcS.bottom - 2};
    Fill(dc, rcS2, C_PANEL);
    Pixel(dc, rcS2.left, rcS2.top, rcS2.right - rcS2.left, 1, C_HI);

    // LED
    int lx = rcS2.left + S(14), ly = rcS2.top + S(16);
    bool on = g_recording && (!g_paused);
    COLORREF led = C_HI;
    if (g_recording) led = on ? (g_blink ? C_RED : C_RED_HI) : C_YELLOW;
    Pixel(dc, lx - S(2), ly - S(2), S(14), S(14), C_LO);
    Pixel(dc, lx, ly, S(10), S(10), led);

    wchar_t line1[64], line2[160];
    if (g_recording) {
        wchar_t tm[16], sz[32];
        FormatTime(g_rec.ElapsedSeconds(), tm, 16);
        FormatSize(g_rec.FileBytes(), sz, 32);
        wcscpy(line1, g_paused ? L"已 暂 停" : L"录 制 中");
        swprintf(line2, 160, L"%ls · %dx%d · %d fps · %ls", tm, g_rec.OutputWidth(),
                 g_rec.OutputHeight(), 0, sz);
        // 用真实 fps 占位
        swprintf(line2, 160, L"%ls · %dx%d · %ls", tm, g_rec.OutputWidth(),
                 g_rec.OutputHeight(), sz);
    } else {
        swprintf(line1, 64, L"待 机");
        const MonitorInfo& mi = g_mons[g_monitor < (int) g_mons.size() ? g_monitor : 0];
        int mw = mi.rc.right - mi.rc.left, mh = mi.rc.bottom - mi.rc.top;
        swprintf(line2, 160, L"%dx%d · 画质 %ls · 按 F9 开始", mw, mh,
                 kQualities[g_quality].name);
    }
    RECT rcL1 = {lx + S(26), rcS2.top + S(8), rcS2.right - S(12), rcS2.top + S(40)};
    TextIn(dc, line1, rcL1, g_recording ? C_TEXT : C_DIM, g_fBig, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    RECT rcL2 = {lx + S(28), rcS2.top + S(38), rcS2.right - S(12), rcS2.bottom - S(4)};
    TextIn(dc, line2, rcL2, C_DIM, g_fSmall, DT_LEFT | DT_VCENTER | DT_SINGLELINE);

    // 兼容模式标
    if (g_recording && (g_rec.IsGDI() || g_rec.IsAviMode())) {
        RECT rcTag = {rcS2.right - S(76), rcS2.top + S(8), rcS2.right - S(8), rcS2.top + S(26)};
        Fill(dc, rcTag, C_YELLOW);
        TextIn(dc, g_rec.IsH264() ? L"H264" : (g_rec.IsAviMode() ? L"MJPEG" : L"兼容"),
               rcTag, C_LO, g_fSmall,
               DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }

    y += S(66) + S(18);

    // ---------------- 画质
    RECT rcQ = {M, y, w - M, y + S(20)};
    TextIn(dc, L"画 质", rcQ, C_DIM, g_fSmall, DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    y += S(20);

    for (int i = 0; i < kQualityCount; i++) {
        int id = BTN_Q0 + i;
        RECT r = {0};
        for (auto& z : g_zones)
            if (z.id == id) r = z.rc;
        bool sel = (g_quality == i);
        bool hover = (g_hover == id) && !g_recording;
        bool dim = g_recording && !sel;
        COLORREF face = sel ? C_PANEL_2 : C_PANEL;
        if (hover && !sel) face = C_PANEL_2;
        Bevel(dc, r, face, sel ? C_MINT : C_HI, C_LO, g_press == id && g_press != BTN_NONE, S(2));
        TextIn(dc, kQualities[i].name, r,
               dim ? RGB(88, 84, 112) : (sel ? C_MINT : C_DIM),
               sel ? g_fBold : g_fBody, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }
    y += S(32) + S(14);

    // ---------------- 两个开关
    struct Chk { RECT rc; bool on; const wchar_t* label; int id; };
    Chk chks[2];
    chks[0] = {{0}, g_sys, L"系统声音", BTN_SYS};
    chks[1] = {{0}, g_mic, L"麦克风", BTN_MIC};
    for (auto& z : g_zones) {
        if (z.id == BTN_SYS) chks[0].rc = z.rc;
        if (z.id == BTN_MIC) chks[1].rc = z.rc;
    }
    for (auto& c : chks) {
        RECT box = {c.rc.left, c.rc.top + S(2), c.rc.left + S(20), c.rc.top + S(22)};
        Fill(dc, box, C_LO);
        RECT inner = {box.left + 2, box.top + 2, box.right - 2, box.bottom - 2};
        Fill(dc, inner, c.on ? C_MINT : C_PANEL);
        if (c.on) {
            // 像素勾
            int bx = inner.left, by = inner.top;
            Pixel(dc, bx + S(2), by + S(8), S(2), S(4), C_LO);
            Pixel(dc, bx + S(4), by + S(10), S(2), S(4), C_LO);
            Pixel(dc, bx + S(6), by + S(8), S(2), S(4), C_LO);
            Pixel(dc, bx + S(8), by + S(4), S(2), S(6), C_LO);
            Pixel(dc, bx + S(10), by + S(2), S(2), S(4), C_LO);
        }
        RECT lbl = {box.right + S(8), c.rc.top, c.rc.right, c.rc.bottom};
        TextIn(dc, c.label, lbl, g_hover == c.id ? C_TEXT : C_DIM, g_fBody,
               DT_LEFT | DT_VCENTER | DT_SINGLELINE);
    }
    y += S(24) + S(16);

    // ---------------- 主按钮
    RECT rcRec = {0}, rcPause = {0}, rcFolder = {0};
    for (auto& z : g_zones) {
        if (z.id == BTN_REC) rcRec = z.rc;
        if (z.id == BTN_PAUSE) rcPause = z.rc;
        if (z.id == BTN_FOLDER) rcFolder = z.rc;
    }
    {
        bool hov = g_hover == BTN_REC;
        bool press = g_press == BTN_REC;
        COLORREF face = g_recording ? C_MINT : C_RED;
        COLORREF hi = g_recording ? C_MINT_HI : C_RED_HI;
        COLORREF lo = g_recording ? C_MINT_LO : C_RED_LO;
        if (hov) face = g_recording ? RGB(96, 240, 208) : RGB(240, 74, 96);
        Bevel(dc, rcRec, face, hi, lo, press, S(2));
        int cx = rcRec.left + S(18);
        int cy = rcRec.top + S(18);
        if (g_recording) {
            Pixel(dc, cx, cy, S(12), S(12), C_LO);          // 停止 = 方块
        } else {                                            // 开始 = 像素三角
            Pixel(dc, cx, cy, S(3), S(12), C_LO);
            Pixel(dc, cx + S(3), cy + S(2), S(3), S(8), C_LO);
            Pixel(dc, cx + S(6), cy + S(4), S(3), S(4), C_LO);
        }
        RECT t = {rcRec.left + S(38), rcRec.top, rcRec.right, rcRec.bottom};
        TextIn(dc, g_recording ? L"停止并保存" : L"开始录制", t, C_LO, g_fBold,
               DT_LEFT | DT_VCENTER | DT_SINGLELINE);
        RECT k = {rcRec.left + S(38), rcRec.top, rcRec.right - S(10), rcRec.bottom};
        TextIn(dc, L"F9", k, RGB(60, 20, 26), g_fSmall, DT_RIGHT | DT_VCENTER | DT_SINGLELINE);
    }
    {
        bool enabled = g_recording;
        bool press = g_press == BTN_PAUSE;
        Bevel(dc, rcPause, enabled ? C_PANEL_2 : C_PANEL, C_HI, C_LO, press, S(2));
        TextIn(dc, g_paused ? L"继续" : L"暂停", rcPause, enabled ? C_TEXT : RGB(90, 86, 118),
               g_fBody, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }
    {
        bool press = g_press == BTN_FOLDER;
        Bevel(dc, rcFolder, C_PANEL_2, C_HI, C_LO, press, S(2));
        TextIn(dc, L"文件夹", rcFolder, C_TEXT, g_fBody, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    }
    y += S(48) + S(12);

    // ---------------- 显示器
    if (g_mons.size() > 1) {
        int n = (int) g_mons.size();
        if (n > 4) n = 4;
        for (int i = 0; i < n; i++) {
            RECT r = {0};
            for (auto& z : g_zones)
                if (z.id == BTN_MON0 + i) r = z.rc;
            if (r.right == 0) continue;
            bool sel = (g_monitor == i);
            Bevel(dc, r, sel ? C_PANEL_2 : C_PANEL, sel ? C_BLUE : C_HI, C_LO,
                  g_press == BTN_MON0 + i, S(2));
            wchar_t buf[64];
            wchar_t nm[64];
            wcsncpy(nm, g_mons[i].name.c_str(), 63);
            nm[63] = 0;
            swprintf(buf, 64, L"%ls", nm);
            TextIn(dc, buf, r, sel ? C_BLUE : C_DIM, g_fSmall,
                   DT_CENTER | DT_VCENTER | DT_SINGLELINE);
        }
        y += S(26) + S(10);
    }

    // ---------------- 消息
    RECT rcMsg = {M, y, w - M, y + S(18)};
    if (!g_msg.empty()) {
        TextIn(dc, g_msg.c_str(), rcMsg, C_MINT, g_fSmall,
               DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    } else if (!g_note.empty()) {
        TextIn(dc, g_note.c_str(), rcMsg, C_YELLOW, g_fSmall,
               DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    } else {
        TextIn(dc, L"提示：游戏用「无边框窗口」模式，全屏独占录不到", rcMsg, RGB(120, 114, 158),
               g_fSmall, DT_LEFT | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
    }
    y += S(18) + S(10);

    // ---------------- 底栏
    RECT rcFoot = {M, y, w - M, y + S(18)};
    wchar_t foot[128];
    swprintf(foot, 128, L"作者 %ls · v%ls · MIT 开源", APP_AUTHOR, APP_VER);
    TextIn(dc, foot, rcFoot, RGB(96, 92, 128), g_fSmall,
           DT_LEFT | DT_VCENTER | DT_SINGLELINE);
}

static void Paint(HWND hwnd) {
    PAINTSTRUCT ps;
    HDC dc = BeginPaint(hwnd, &ps);
    HDC mem = CreateCompatibleDC(dc);
    HBITMAP bmp = CreateCompatibleBitmap(dc, g_clientW, g_clientH);
    HBITMAP old = (HBITMAP) SelectObject(mem, bmp);
    DrawUi(mem);
    BitBlt(dc, 0, 0, g_clientW, g_clientH, mem, 0, 0, SRCCOPY);
    SelectObject(mem, old);
    DeleteObject(bmp);
    DeleteDC(mem);
    EndPaint(hwnd, &ps);
}

static void SetMsg(const std::wstring& s) { g_msg = s; }

static void OpenFolder() {
    wchar_t vids[MAX_PATH];
    std::wstring dir = ExeDir();
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_MYVIDEO, nullptr, 0, vids))) {
        dir = std::wstring(vids) + L"\\轻录";
    }
    CreateDirectoryW(dir.c_str(), nullptr);
    ShellExecuteW(nullptr, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

static void StartRecording();
static void StopRecording();

static void DoCommand(int id) {
    if (id == BTN_CLOSE) {
        PostMessageW(g_hwnd, WM_CLOSE, 0, 0);
    } else if (id == BTN_MIN) {
        ShowWindow(g_hwnd, SW_MINIMIZE);
    } else if (id == BTN_REC) {
        if (g_recording) StopRecording();
        else StartRecording();
    } else if (id == BTN_PAUSE) {
        if (g_recording) {
            bool next = !g_rec.Paused();
            g_rec.Pause(next);
            g_paused = next;
        }
    } else if (id == BTN_FOLDER) {
        OpenFolder();
    } else if (id >= BTN_Q0 && id <= BTN_Q3) {
        if (!g_recording) g_quality = id - BTN_Q0;
    } else if (id == BTN_SYS) {
        if (!g_recording) g_sys = !g_sys;
    } else if (id == BTN_MIC) {
        if (!g_recording) g_mic = !g_mic;
    } else if (id >= BTN_MON0 && id < BTN_MON0 + 16) {
        if (!g_recording) {
            int idx = id - BTN_MON0;
            if (idx < (int) g_mons.size()) g_monitor = idx;
        }
    }
    if (!g_recording) SaveSettings();
    InvalidateRect(g_hwnd, nullptr, FALSE);
}

static void StartRecording() {
    if (g_recording) return;
    if (g_mons.empty()) {
        SetMsg(L"没有可用屏幕");
        return;
    }
    if (g_monitor >= (int) g_mons.size()) g_monitor = 0;
    SetMsg(L"正在启动…");
    InvalidateRect(g_hwnd, nullptr, FALSE);
    UpdateWindow(g_hwnd);

    g_msg.clear();
    g_note.clear();
    std::wstring err;
    const QualityPreset& q = kQualities[g_quality];
    // 录制时把自己藏起来，画面里不会出现这个窗口
    typedef BOOL (WINAPI *SetAffinityFn)(HWND, DWORD);
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (user32) {
        SetAffinityFn fn = (SetAffinityFn) GetProcAddress(user32, "SetWindowDisplayAffinity");
        if (fn) fn(g_hwnd, 0x00000011);
    }
    if (!g_rec.Start(g_mons[g_monitor].rc, q.w, q.h, q.fps, g_sys, g_mic, err,
                     CrfForQuality(g_quality))) {
        std::wstring msg = L"启动失败：" + err;
        SetMsg(msg);
        MessageBoxW(g_hwnd, msg.c_str(), L"轻录", MB_ICONERROR | MB_OK);
        InvalidateRect(g_hwnd, nullptr, FALSE);
        return;
    }
    g_recording = true;
    g_paused = false;
    g_note = g_rec.Note();
    if (!g_sys && !g_mic) g_note = L"未开启声音，只录画面";
    else if (!g_rec.HasAudio()) g_note = L"没有找到可用的音频设备，本次只录画面";
    SetTimer(g_hwnd, 1, 200, nullptr);
    SetMsg(L"");
    InvalidateRect(g_hwnd, nullptr, FALSE);
}

static void StopRecording() {
    if (!g_recording) return;
    KillTimer(g_hwnd, 1);
    g_recording = false;
    g_paused = false;
    std::wstring path = g_rec.OutputPath();
    long long frames = g_rec.FramesWritten();
    g_rec.Stop();
    wchar_t buf[512];
    if (frames < 3) {
        DeleteFileW(path.c_str());
        swprintf(buf, 512, L"录制太短（%lld 帧），已丢弃", frames);
    } else {
        swprintf(buf, 512, L"已保存：%ls", path.c_str());
    }
    SetMsg(buf);
    ShowWindow(g_hwnd, SW_RESTORE);
    SetForegroundWindow(g_hwnd);
    InvalidateRect(g_hwnd, nullptr, FALSE);
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_CREATE: {
            g_hwnd = hwnd;
            g_dpi = 96;
            HDC dc = GetDC(hwnd);
            if (dc) {
                g_dpi = GetDeviceCaps(dc, LOGPIXELSX);
                ReleaseDC(hwnd, dc);
            }
            if (g_dpi < 96) g_dpi = 96;
            MakeFonts();
            int h = BuildLayout();
            g_clientH = h;
            RECT wr = {0, 0, g_clientW, h};
            AdjustWindowRectEx(&wr, WS_POPUP, FALSE, 0);
            SetWindowPos(hwnd, nullptr, 0, 0, wr.right - wr.left, wr.bottom - wr.top,
                         SWP_NOMOVE | SWP_NOZORDER);
            int sw = GetSystemMetrics(SM_CXSCREEN), sh = GetSystemMetrics(SM_CYSCREEN);
            SetWindowPos(hwnd, nullptr, (sw - (wr.right - wr.left)) / 2,
                         (sh - (wr.bottom - wr.top)) / 2, 0, 0, SWP_NOSIZE | SWP_NOZORDER);
            RegisterHotKey(hwnd, 1, 0, VK_F9);
            return 0;
        }
        case WM_PAINT:
            Paint(hwnd);
            return 0;
        case WM_ERASEBKGND:
            return 1;
        case WM_NCHITTEST: {
            LRESULT hit = DefWindowProcW(hwnd, msg, wp, lp);
            POINT p = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            ScreenToClient(hwnd, &p);
            if (p.y < S(44)) {
                int id = HitTest(p);
                if (id == BTN_MIN || id == BTN_CLOSE) return HTCLIENT;
                return HTCAPTION;
            }
            return hit;
        }
        case WM_MOUSEMOVE: {
            POINT p = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            int id = HitTest(p);
            if (id != g_hover) {
                g_hover = id;
                TRACKMOUSEEVENT tme = {sizeof(tme), TME_LEAVE, hwnd, 0};
                TrackMouseEvent(&tme);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        case WM_MOUSELEAVE:
            if (g_hover != BTN_NONE) {
                g_hover = BTN_NONE;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        case WM_LBUTTONDOWN: {
            POINT p = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            g_press = HitTest(p);
            SetCapture(hwnd);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        case WM_LBUTTONUP: {
            POINT p = {GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            int id = HitTest(p);
            int pressed = g_press;
            g_press = BTN_NONE;
            ReleaseCapture();
            if (id != BTN_NONE && id == pressed) DoCommand(id);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        case WM_SETCURSOR:
            if (LOWORD(lp) == HTCLIENT) {
                POINT p;
                GetCursorPos(&p);
                ScreenToClient(hwnd, &p);
                if (HitTest(p) != BTN_NONE) {
                    SetCursor(LoadCursorW(nullptr, IDC_HAND));
                    return TRUE;
                }
            }
            break;
        case WM_TIMER:
            if (wp == 1) {
                if (!g_rec.Running() && g_recording) {
                    StopRecording();
                    MessageBoxW(hwnd, L"录制被系统中断（分辨率变化或锁屏），已保存已录部分。",
                                L"轻录", MB_ICONINFORMATION | MB_OK);
                    return 0;
                }
                g_blink = !g_blink;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        case WM_HOTKEY:
            if (wp == 1) {
                if (g_recording) StopRecording();
                else StartRecording();
            }
            return 0;
        case WM_CLOSE:
            if (g_recording) {
                if (MessageBoxW(hwnd, L"正在录制，停止并保存吗？", L"轻录",
                                MB_YESNO | MB_ICONQUESTION) != IDYES) {
                    return 0;
                }
                StopRecording();
            }
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            UnregisterHotKey(hwnd, 1);
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, LPWSTR cmd, int) {
    // 自检：轻录.exe --snap 输出.bmp
    if (cmd && wcsstr(cmd, L"--snap")) {
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        std::wstring out = L"snap.bmp";
        const wchar_t* p = wcsstr(cmd, L"--snap");
        p += 6;
        while (*p == L' ') p++;
        if (*p) out = p;
        auto mons = EnumMonitors();
        Recorder r;
        std::wstring err;
        bool ok = r.SnapOnce(mons[0].rc, out, err);
        CoUninitialize();
        return ok ? 0 : 1;
    }

    // 自检：轻录.exe --selftest（录 3 秒，检查文件是否正常生成）
    if (cmd && wcsstr(cmd, L"--selftest")) {
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        auto mons = EnumMonitors();
        Recorder r;
        std::wstring err;
        wchar_t out[1024];
        if (!r.Start(mons[0].rc, 0, 0, 30, true, false, err)) {
            swprintf(out, 1024, L"自检未通过\n\n采集或编码初始化失败：\n%ls\n\n"
                                L"常见原因：显卡驱动没有 H.264 硬件编码，或系统缺少 Media Foundation。",
                     err.c_str());
            MessageBoxW(nullptr, out, L"轻录 自检", MB_ICONERROR | MB_OK);
            CoUninitialize();
            return 2;
        }
        Sleep(3000);
        long long frames = r.FramesWritten();
        std::wstring path = r.OutputPath();
        r.Stop();
        WIN32_FILE_ATTRIBUTE_DATA fad = {};
        long long bytes = 0;
        if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &fad))
            bytes = ((long long) fad.nFileSizeHigh << 32) | fad.nFileSizeLow;
        if (frames >= 20 && bytes > 20000) {
            swprintf(out, 1024, L"自检通过 ✔\n\n3 秒内写入 %lld 帧，文件 %.2f MB\n%ls\n\n"
                                L"（这段测试视频可以直接播放确认）", frames,
                     (double) bytes / 1048576.0, path.c_str());
            MessageBoxW(nullptr, out, L"轻录 自检", MB_ICONINFORMATION | MB_OK);
            CoUninitialize();
            return 0;
        }
        swprintf(out, 1024, L"自检未通过\n\n3 秒内只写入 %lld 帧，文件 %.2f MB\n%ls\n\n"
                            L"把 lightrec.log 一起发给我，可以定位原因。", frames,
                 (double) bytes / 1048576.0, path.c_str());
        MessageBoxW(nullptr, out, L"轻录 自检", MB_ICONERROR | MB_OK);
        CoUninitialize();
        return 1;
    }

    SetProcessDPIAware();
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    g_mons = EnumMonitors();
    LoadSettings();
    if (g_monitor >= (int) g_mons.size()) g_monitor = 0;

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = nullptr;
    wc.lpszClassName = L"LightRecPixel";
    wc.style = CS_DROPSHADOW;
    wc.hIcon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1));
    if (!wc.hIcon) wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wc.hIconSm = wc.hIcon;
    RegisterClassExW(&wc);

    HWND hwnd = CreateWindowExW(WS_EX_APPWINDOW, L"LightRecPixel", L"轻录",
                                WS_POPUP, 0, 0, 520, 400, nullptr, nullptr, inst, nullptr);
    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);


    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    if (g_rec.Running()) g_rec.Stop();
    CoUninitialize();
    return 0;
}
