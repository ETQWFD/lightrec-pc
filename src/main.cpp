// 轻录 for Windows - 极简录屏
// 作者：etc
// 技术：Desktop Duplication API (DXGI 1.2) + Media Foundation 硬件编码 (H.264/AAC)
// 零第三方依赖，成品仅几百 KB，内存占用低。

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

// MMDeviceEnumerator 的 CLSID（避免依赖 INITAUDIO 符号）
static const CLSID CLSID_MMDeviceEnumerator_L =
        {0xbcde0395, 0xe52f, 0x467c, {0x8e, 0x3d, 0xc4, 0x57, 0x92, 0x91, 0x69, 0x2e}};

// ------------------------------------------------------------------ 常量

static const wchar_t* APP_NAME = L"轻录";
static const wchar_t* APP_VER = L"1.0.1";
static const wchar_t* APP_AUTHOR = L"etc";

#define WM_APP_STATUS (WM_APP + 1)

enum {
    IDC_START = 1001,
    IDC_STOP,
    IDC_QUALITY,
    IDC_SYS,
    IDC_MIC,
    IDC_PAUSE,
    IDC_OPEN,
    IDC_STATUS,
    IDC_HINT,
    IDC_TIMER
};

// 画质档位：宽, 高(0=原画), 帧率
struct QualityPreset {
    const wchar_t* name;
    int w, h, fps;
};
static const QualityPreset kQualities[] = {
        {L"原画 · 60 帧（最清晰，体积最大）", 0, 0, 60},
        {L"原画 · 30 帧（推荐）", 0, 0, 30},
        {L"1080P · 30 帧", 1920, 1080, 30},
        {L"720P · 30 帧（最省空间）", 1280, 720, 30},
};
static const int kQualityCount = 4;

// ------------------------------------------------------------------ 日志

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

// ------------------------------------------------------------------ BGRA -> NV12

static inline int Clamp255(int v) { return v < 0 ? 0 : (v > 255 ? 255 : v); }

static void BgraToNv12(const BYTE* src, int srcPitch, int sw, int sh,
                       BYTE* dst, int dw, int dh) {
    if (dw <= 0 || dh <= 0) return;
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

    // 缩放（最近邻 + 2x2 抽平均，速度优先）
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
        // SubFormat 的 Data1 就对应 wFormatTag 的值
        if (ext->SubFormat.Data1 == WAVE_FORMAT_IEEE_FLOAT) f.isFloat = true;
        else if (ext->SubFormat.Data1 != WAVE_FORMAT_PCM) return f;
    } else if (wf->wFormatTag != WAVE_FORMAT_PCM) {
        return f;
    }
    f.valid = f.channels > 0 && f.rate > 0 &&
              (f.isFloat ? f.bits == 32 : f.bits == 16);
    return f;
}

// 一个采集端点（系统声音回环 或 麦克风）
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
        // 100ms 缓冲，够稳又不占内存
        hr = client_->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 1000000, 0, wf, nullptr);
        int blockAlign = wf->nBlockAlign;
        CoTaskMemFree(wf);
        if (FAILED(hr)) return false;

        event_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!event_) return false;
        if (FAILED(client_->SetEventHandle(event_))) return false;
        if (FAILED(client_->GetService(__uuidof(IAudioCaptureClient), (void**) &cap_))) return false;
        if (FAILED(client_->Start())) return false;
        return true;
    }

    // 拉取并重采样到 48k 立体声 16bit，写入 out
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

    HANDLE Event() const { return event_; }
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

    // 线性插值重采样到 48000，双声道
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

// ------------------------------------------------------------------ 录制核心

class Recorder {
public:
    ~Recorder() { Stop(); }

    bool Start(int qWidth, int qHeight, int qFps, bool sysAudio, bool micAudio,
               std::wstring& err) {
        err.clear();
        Stop();   // 清掉上一次可能残留的状态
        if (!InitMF(err)) return false;
        if (!InitD3D(err)) return false;
        if (!OpenDuplication(err)) return false;

        // 目标尺寸
        int dw = qWidth > 0 ? qWidth : srcW_;
        int dh;
        if (qWidth > 0) {
            // 按屏幕比例算高度，竖屏 / 带鱼屏不会拉变形
            dh = (int) ((long long) qWidth * srcH_ / (srcW_ > 0 ? srcW_ : 1));
        } else {
            dh = srcH_;
        }
        dw &= ~1;
        dh &= ~1;
        if (dw <= 0 || dh <= 0) {
            err = L"屏幕尺寸异常";
            return false;
        }
        dstW_ = dw;
        dstH_ = dh;
        fps_ = qFps > 0 ? qFps : 30;

        if (!CreateStaging(err)) return false;

        nv12Size_ = (size_t) dstW_ * dstH_ * 3 / 2;
        nv12_.resize(nv12Size_);

        if (!OpenOutput(sysAudio, micAudio, err)) return false;

        QueryPerformanceFrequency(&freq_);
        QueryPerformanceCounter(&t0_);
        lastVideoTs_ = -1;

        running_ = true;
        videoThread_ = std::thread(&Recorder::VideoLoop, this);
        if (audioOn_) {
            audioThread_ = std::thread(&Recorder::AudioLoop, this);
        }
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
            t0_.QuadPart += delta;
            audioSkipHns_ += delta * 10000000LL / freq_.QuadPart;
            paused_ = false;
        }
    }

    bool Paused() const { return paused_; }

    void Stop() {
        bool wasRunning = running_.exchange(false);
        if (videoThread_.joinable()) videoThread_.join();
        if (audioThread_.joinable()) audioThread_.join();
        if (writer_) {
            writer_->Finalize();
        }
        Cleanup();
        framesWritten_ = 0;
        (void) wasRunning;
    }

    bool Running() const { return running_; }
    int OutputWidth() const { return dstW_; }
    int OutputHeight() const { return dstH_; }
    long long FramesWritten() const { return framesWritten_; }

    std::wstring OutputPath() const { return outPath_; }

private:
    bool InitMF(std::wstring& err) {
        HRESULT hr = MFStartup(MF_VERSION, MFSTARTUP_NOSOCKET);
        if (FAILED(hr)) {
            err = L"Media Foundation 初始化失败 " + HrText(hr);
            return false;
        }
        mfStarted_ = true;
        return true;
    }

    bool InitD3D(std::wstring& err) {
        D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1,
                                      D3D_FEATURE_LEVEL_10_0};
        UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
        HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, flags,
                                       levels, 3, D3D11_SDK_VERSION, &device_, nullptr, &context_);
        if (FAILED(hr)) {
            err = L"创建 D3D11 设备失败（显卡不支持？）" + HrText(hr);
            return false;
        }
        return true;
    }

    bool OpenDuplication(std::wstring& err) {
        IDXGIDevice* dxgiDev = nullptr;
        HRESULT hr = device_->QueryInterface(__uuidof(IDXGIDevice), (void**) &dxgiDev);
        if (FAILED(hr)) {
            err = L"获取 DXGI 设备失败";
            return false;
        }
        IDXGIAdapter* adapter = nullptr;
        dxgiDev->GetAdapter(&adapter);
        dxgiDev->Release();
        // 找桌面坐标包含 (0,0) 的那块屏（主屏），多显示器时不会录错屏
        IDXGIOutput* output = nullptr;
        for (UINT i = 0; ; i++) {
            IDXGIOutput* o = nullptr;
            if (adapter->EnumOutputs(i, &o) != S_OK || o == nullptr) break;
            DXGI_OUTPUT_DESC od;
            if (SUCCEEDED(o->GetDesc(&od))) {
                RECT r = od.DesktopCoordinates;
                if (r.left <= 0 && r.top <= 0 && r.right > 0 && r.bottom > 0) {
                    output = o;
                    break;
                }
            }
            o->Release();
        }
        adapter->Release();
        if (output == nullptr) {
            err = L"找不到主显示器";
            return false;
        }
        IDXGIOutput1* output1 = nullptr;
        hr = output->QueryInterface(__uuidof(IDXGIOutput1), (void**) &output1);
        output->Release();
        if (FAILED(hr)) {
            err = L"系统版本过低（需要 Windows 8 以上）";
            return false;
        }
        hr = output1->DuplicateOutput(device_, &dup_);
        output1->Release();
        if (FAILED(hr)) {
            if (hr == DXGI_ERROR_NOT_CURRENTLY_AVAILABLE) {
                err = L"录屏被占用：已经有别的程序在录制这块屏幕，或处于安全桌面";
            } else if (hr == E_NOTIMPL) {
                err = L"当前环境不支持桌面复制（部分虚拟机 / 远程桌面 / 旧显卡驱动）";
            } else {
                err = L"无法截取屏幕 " + HrText(hr);
            }
            return false;
        }
        DXGI_OUTDUPL_DESC desc;
        dup_->GetDesc(&desc);
        srcW_ = desc.ModeDesc.Width;
        srcH_ = desc.ModeDesc.Height;
        srcFmt_ = desc.ModeDesc.Format;
        return true;
    }

    bool CreateStaging(std::wstring& err) {
        D3D11_TEXTURE2D_DESC d = {};
        d.Width = srcW_;
        d.Height = srcH_;
        d.MipLevels = 1;
        d.ArraySize = 1;
        d.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        d.SampleDesc.Count = 1;
        d.Usage = D3D11_USAGE_STAGING;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        HRESULT hr = device_->CreateTexture2D(&d, nullptr, &staging_);
        if (FAILED(hr)) {
            err = L"创建暂存纹理失败 " + HrText(hr);
            return false;
        }
        return true;
    }

    bool OpenOutput(bool sysAudio, bool micAudio, std::wstring& err) {
        outPath_ = MakeOutputPath();
        if (TryOpenOutput(true, sysAudio, micAudio, err)) return true;
        Log(L"hw encoder path failed (%s), retry software", err.c_str());

        delete loop_;
        loop_ = nullptr;
        delete mic_;
        mic_ = nullptr;
        audioOn_ = false;
        audioOk_ = false;
        videoStream_ = 0;
        audioStream_ = 0;
        pending_.clear();
        DeleteFileW(outPath_.c_str());

        std::wstring err2;
        if (TryOpenOutput(false, sysAudio, micAudio, err2)) return true;
        if (!err2.empty()) err = err2;
        return false;
    }

    bool TryOpenOutput(bool hw, bool sysAudio, bool micAudio, std::wstring& err) {
        IMFAttributes* attrs = nullptr;
        if (FAILED(MFCreateAttributes(&attrs, 4)) || attrs == nullptr) {
            err = L"Media Foundation 不可用";
            return false;
        }
        // 这两个属性必须在创建 SinkWriter 之前设置
        attrs->SetUINT32(MF_SINK_WRITER_DISABLE_THROTTLING_L, TRUE);
        if (hw) attrs->SetUINT32(MF_READWRITE_ENABLE_HW_TRANSFORMS_L, TRUE);

        IMFSinkWriter* writer = nullptr;
        HRESULT hr = MFCreateSinkWriterFromURL(outPath_.c_str(), nullptr, attrs, &writer);
        if (FAILED(hr)) {
            attrs->Release();
            err = L"无法创建输出文件：" + outPath_ + L"（目录不可写？）";
            return false;
        }

        // 视频输出类型
        IMFMediaType* outType = nullptr;
        MFCreateMediaType(&outType);
        outType->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        outType->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
        int bitrate = dstW_ * dstH_ * fps_ * 6 / 100;   // 约 0.06 bit/像素/帧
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
            attrs->Release();
            err = L"创建视频流失败（显卡不支持 H.264 编码）" + HrText(hr);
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
            attrs->Release();
            err = L"设置视频输入格式失败 " + HrText(hr);
            return false;
        }

        // 音频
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
                if (SUCCEEDED(ahr)) {
                    audioOk_ = true;
                }
            }
            if (!audioOk_) {
                audioOn_ = false;
                audioStream_ = 0;
            }
        }

        hr = writer->BeginWriting();
        if (FAILED(hr)) {
            writer->Release();
            attrs->Release();
            err = L"启动编码失败 " + HrText(hr);
            return false;
        }
        writer_ = writer;
        attrs->Release();
        Log(L"start %dx%d@%d bitrate=%d audio=%d file=%s", dstW_, dstH_, fps_, bitrate,
            audioOn_ ? 1 : 0, outPath_.c_str());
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
        swprintf(name, MAX_PATH, L"%s\\LightRec_%04d%02d%02d_%02d%02d%02d.mp4", base.c_str(),
                 st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
        return name;
    }

    // 取这一帧的鼠标指针状态与位图（必须在 ReleaseFrame 之前调用）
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
        if (FAILED(hr)) { cursorValid_ = false; return; }
        cursorInfo_ = si;
        cursorValid_ = true;
    }

    // 把指针位图混合进 BGRA 画面（带裁剪，越界一律跳过）
    void ComposeCursor(BYTE* dst, int pitch, int w, int h) {
        if (!cursorVisible_ || !cursorValid_) return;
        if (cursorInfo_.Type != DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR &&
            cursorInfo_.Type != DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR) return;  // 单色指针不处理
        int cw = (int) cursorInfo_.Width, ch = (int) cursorInfo_.Height;
        int cp = (int) (cursorInfo_.Pitch ? cursorInfo_.Pitch : (UINT) cw * 4);
        if (cw <= 0 || ch <= 0 || cp < cw * 4) return;
        if (cursorShape_.size() < (size_t) cp * ch) return;
        int x0 = (int) cursorPos_.x, y0 = (int) cursorPos_.y;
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
                        d[0] = sb; d[1] = sg; d[2] = sr;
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

    void VideoLoop() {
        LONGLONG frameHns = 10000000LL / fps_;
        LONGLONG nextTs = 0;
        LARGE_INTEGER prev{};
        QueryPerformanceCounter(&prev);

        while (running_) {
            if (paused_) {
                Sleep(10);
                continue;
            }
            DXGI_OUTDUPL_FRAME_INFO info = {};
            IDXGIResource* res = nullptr;
            HRESULT hr = dup_->AcquireNextFrame(200, &info, &res);
            if (hr == DXGI_ERROR_WAIT_TIMEOUT) continue;
            if (FAILED(hr)) {
                Log(L"AcquireNextFrame failed %s", HrText(hr).c_str());
                break;
            }
            ID3D11Texture2D* tex = nullptr;
            if (SUCCEEDED(res->QueryInterface(__uuidof(ID3D11Texture2D), (void**) &tex))) {
                context_->CopyResource(staging_, tex);
                tex->Release();
            }
            res->Release();
            UpdateCursor(info);
            dup_->ReleaseFrame();
            if (paused_) continue;

            LARGE_INTEGER nowPre;
            QueryPerformanceCounter(&nowPre);
            LONGLONG tsPre = (nowPre.QuadPart - t0_.QuadPart) * 10000000LL / freq_.QuadPart;
            if (tsPre < nextTs) {
                // 这一帧超过目标帧率，直接不要，省掉一次颜色转换
                continue;
            }

            D3D11_MAPPED_SUBRESOURCE map = {};
            if (FAILED(context_->Map(staging_, 0, D3D11_MAP_READ, 0, &map))) continue;
            ComposeCursor((BYTE*) map.pData, (int) map.RowPitch, srcW_, srcH_);
            BgraToNv12((const BYTE*) map.pData, (int) map.RowPitch, srcW_, srcH_,
                       nv12_.data(), dstW_, dstH_);
            context_->Unmap(staging_, 0);

            LARGE_INTEGER now;
            QueryPerformanceCounter(&now);
            LONGLONG ts = (now.QuadPart - t0_.QuadPart) * 10000000LL / freq_.QuadPart;

            // 控制帧率：比目标帧间隔短就丢掉这一帧
            if (ts < nextTs) continue;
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
        const int BLOCK = 960;          // 20ms @48k
        std::vector<short> tmp;
        LONGLONG written = 0;
        LONGLONG blockHns = 200000;
        LONGLONG audioBase_ = -1;
        ULONGLONG waitStart_ = GetTickCount64();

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
            // 积压太多说明我们跟不上，丢掉多余的，保证不越录越滞后
            const size_t maxPending = 48000 * 2 * 3;
            if (pending_.size() > maxPending) {
                pending_.erase(pending_.begin(), pending_.begin() + (pending_.size() - maxPending));
            }
            // 音频起点对齐第一帧视频，避免开场就有一百多毫秒的错位
            if (audioBase_ < 0) {
                LONGLONG v = firstVideoTs_.load();
                if (v >= 0) audioBase_ = v;
                else if (GetTickCount64() - waitStart_ > 300) audioBase_ = 0;
            }
            while (audioBase_ >= 0 && pending_.size() >= (size_t) BLOCK * 2 && running_) {
                LONGLONG ts = audioBase_ + written * 10000000LL / 48000 + audioSkipHns_;
                if (!WriteSample(audioStream_, pending_.data(), BLOCK * 4, ts, blockHns)) break;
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
            hr = writer_->WriteSample(stream, sample);
        }
        sample->Release();
        buf->Release();
        return SUCCEEDED(hr);
    }

    void Cleanup() {
        if (writer_) {
            writer_->Release();
            writer_ = nullptr;
        }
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
        delete loop_;
        loop_ = nullptr;
        delete mic_;
        mic_ = nullptr;
        if (mfStarted_) {
            MFShutdown();
            mfStarted_ = false;
        }
    }

    // D3D / DXGI
    ID3D11Device* device_ = nullptr;
    ID3D11DeviceContext* context_ = nullptr;
    IDXGIOutputDuplication* dup_ = nullptr;
    ID3D11Texture2D* staging_ = nullptr;
    int srcW_ = 0, srcH_ = 0;
    DXGI_FORMAT srcFmt_ = DXGI_FORMAT_B8G8R8A8_UNORM;

    // 输出
    IMFSinkWriter* writer_ = nullptr;
    DWORD videoStream_ = 0, audioStream_ = 0;
    int dstW_ = 0, dstH_ = 0, fps_ = 30;
    std::vector<BYTE> nv12_;
    size_t nv12Size_ = 0;
    std::wstring outPath_;
    std::atomic<bool> running_{false};
    std::atomic<bool> paused_{false};
    std::atomic<long long> framesWritten_{0};

    // 鼠标指针：DDA 只给独立位图，需要自己贴回画面
    std::vector<BYTE> cursorShape_;
    DXGI_OUTDUPL_POINTER_SHAPE_INFO cursorInfo_ = {};
    bool cursorValid_ = false;
    bool cursorVisible_ = false;
    POINT cursorPos_ = {0, 0};
    std::mutex writeMutex_;
    std::thread videoThread_, audioThread_;
    LARGE_INTEGER t0_{}, freq_{}, pauseStart_{};
    LONGLONG lastVideoTs_ = -1;
    std::atomic<long long> firstVideoTs_{-1};

    // 音频
    AudioEndpoint* loop_ = nullptr;
    AudioEndpoint* mic_ = nullptr;
    bool audioOn_ = false;
    bool audioOk_ = false;
    LONGLONG audioSkipHns_ = 0;
    std::vector<short> pending_;
    bool mfStarted_ = false;
};

// ------------------------------------------------------------------ 界面

static Recorder g_rec;
static HWND g_hwnd;
static HWND g_status;
static HWND g_btnStart, g_btnStop, g_btnPause, g_btnOpen, g_quality, g_sys, g_mic;
static HFONT g_font;
static bool g_recording = false;

static void SetStatus(const wchar_t* text) {
    SetWindowTextW(g_status, text);
}

static void UpdateButtons() {
    EnableWindow(g_btnStart, !g_recording);
    EnableWindow(g_btnStop, g_recording);
    EnableWindow(g_btnPause, g_recording);
    EnableWindow(g_quality, !g_recording);
    EnableWindow(g_sys, !g_recording);
    EnableWindow(g_mic, !g_recording);
}

static void StartRecording() {
    if (g_recording) return;
    int idx = (int) SendMessageW(g_quality, CB_GETCURSEL, 0, 0);
    if (idx < 0 || idx >= kQualityCount) idx = 1;
    bool sys = SendMessageW(g_sys, BM_GETCHECK, 0, 0) == BST_CHECKED;
    bool mic = SendMessageW(g_mic, BM_GETCHECK, 0, 0) == BST_CHECKED;

    SetStatus(L"正在启动…");
    std::wstring err;
    if (!g_rec.Start(kQualities[idx].w, kQualities[idx].h, kQualities[idx].fps, sys, mic, err)) {
        SetStatus(L"启动失败");
        MessageBoxW(g_hwnd, err.c_str(), L"轻录 - 启动失败", MB_ICONERROR | MB_OK);
        return;
    }
    g_recording = true;
    SetWindowTextW(g_btnPause, L"暂停");
    UpdateButtons();
    SetTimer(g_hwnd, IDC_TIMER, 1000, nullptr);
}

static void StopRecording() {
    if (!g_recording) return;
    KillTimer(g_hwnd, IDC_TIMER);
    SetStatus(L"正在保存…");
    std::wstring path = g_rec.OutputPath();
    long long frames = g_rec.FramesWritten();
    g_rec.Stop();
    g_recording = false;
    UpdateButtons();
    SetForegroundWindow(g_hwnd);
    wchar_t buf[512];
    if (frames < 5) {
        swprintf(buf, 512, L"录制太短（%lld 帧），已丢弃。", frames);
        DeleteFileW(path.c_str());
    } else {
        swprintf(buf, 512, L"已保存：%s", path.c_str());
    }
    SetStatus(buf);
}

static void OnTimer() {
    if (!g_recording) return;
    if (!g_rec.Running()) {
        // 采集线程异常退出（换分辨率、UAC 弹窗、显卡驱动重置等）
        StopRecording();
        MessageBoxW(g_hwnd, L"录制已停止：屏幕状态发生变化或采集被中断。\n已保存的部分不受影响。",
                    L"轻录", MB_ICONINFORMATION | MB_OK);
        return;
    }
    double sec = (double) g_rec.FramesWritten() / (double) (g_rec.Running() ? 1 : 1);
    (void) sec;
    long long frames = g_rec.FramesWritten();
    wchar_t buf[256];
    swprintf(buf, 256, L"%s · %dx%d · 已录 %lld 帧",
             g_rec.Paused() ? L"已暂停" : L"正在录制",
             g_rec.OutputWidth(), g_rec.OutputHeight(), frames);
    SetStatus(buf);
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
        case WM_CREATE: {
            g_hwnd = hwnd;
            g_font = CreateFontW(-15, 0, 0, 0, FW_NORMAL, 0, 0, 0, DEFAULT_CHARSET,
                                 OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY,
                                 DEFAULT_PITCH, L"Microsoft YaHei UI");

            HWND title = CreateWindowW(L"STATIC", L"轻录 · 极简录屏", WS_CHILD | WS_VISIBLE,
                                       18, 14, 300, 24, hwnd, nullptr, nullptr, nullptr);
            SendMessageW(title, WM_SETFONT, (WPARAM) g_font, TRUE);

            HWND sub = CreateWindowW(L"STATIC",
                                     L"原生 API 录制，不占内存、不卡顿，文件小画质高",
                                     WS_CHILD | WS_VISIBLE, 18, 40, 380, 20, hwnd, nullptr,
                                     nullptr, nullptr);
            SendMessageW(sub, WM_SETFONT, (WPARAM) g_font, TRUE);

            g_quality = CreateWindowW(L"COMBOBOX", nullptr,
                                      WS_CHILD | WS_VISIBLE | CBS_DROPDOWNLIST | WS_VSCROLL,
                                      18, 70, 384, 200, hwnd, (HMENU) IDC_QUALITY, nullptr,
                                      nullptr);
            SendMessageW(g_quality, WM_SETFONT, (WPARAM) g_font, TRUE);
            for (int i = 0; i < kQualityCount; i++) {
                SendMessageW(g_quality, CB_ADDSTRING, 0, (LPARAM) kQualities[i].name);
            }
            SendMessageW(g_quality, CB_SETCURSEL, 1, 0);

            g_sys = CreateWindowW(L"BUTTON", L"录制系统声音", WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                                  18, 108, 170, 24, hwnd, (HMENU) IDC_SYS, nullptr, nullptr);
            SendMessageW(g_sys, WM_SETFONT, (WPARAM) g_font, TRUE);
            SendMessageW(g_sys, BM_SETCHECK, BST_CHECKED, 0);

            g_mic = CreateWindowW(L"BUTTON", L"同时录麦克风", WS_CHILD | WS_VISIBLE | BS_AUTOCHECKBOX,
                                  200, 108, 170, 24, hwnd, (HMENU) IDC_MIC, nullptr, nullptr);
            SendMessageW(g_mic, WM_SETFONT, (WPARAM) g_font, TRUE);

            g_btnStart = CreateWindowW(L"BUTTON", L"开始 (F9)", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                       18, 146, 120, 40, hwnd, (HMENU) IDC_START, nullptr, nullptr);
            SendMessageW(g_btnStart, WM_SETFONT, (WPARAM) g_font, TRUE);

            g_btnPause = CreateWindowW(L"BUTTON", L"暂停", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                       144, 146, 120, 40, hwnd, (HMENU) IDC_PAUSE, nullptr, nullptr);
            SendMessageW(g_btnPause, WM_SETFONT, (WPARAM) g_font, TRUE);

            g_btnStop = CreateWindowW(L"BUTTON", L"停止 (F9)", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                      270, 146, 132, 40, hwnd, (HMENU) IDC_STOP, nullptr, nullptr);
            SendMessageW(g_btnStop, WM_SETFONT, (WPARAM) g_font, TRUE);

            g_btnOpen = CreateWindowW(L"BUTTON", L"打开录像文件夹", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                                      18, 196, 190, 32, hwnd, (HMENU) IDC_OPEN, nullptr, nullptr);
            SendMessageW(g_btnOpen, WM_SETFONT, (WPARAM) g_font, TRUE);

            g_status = CreateWindowW(L"STATIC", L"就绪", WS_CHILD | WS_VISIBLE | SS_ENDELLIPSIS,
                                     18, 238, 384, 40, hwnd, (HMENU) IDC_STATUS, nullptr, nullptr);
            SendMessageW(g_status, WM_SETFONT, (WPARAM) g_font, TRUE);

            HWND hint = CreateWindowW(L"STATIC",
                                      L"作者：etc  ·  版本 1.0.1  ·  快捷键 F9 开始/停止",
                                      WS_CHILD | WS_VISIBLE, 18, 284, 384, 20, hwnd, nullptr, nullptr,
                                      nullptr);
            SendMessageW(hint, WM_SETFONT, (WPARAM) g_font, TRUE);

            g_recording = false;
            UpdateButtons();
            RegisterHotKey(hwnd, 1, 0, VK_F9);
            // 让录制不把本窗口录进去（Win10 2004+）
            typedef BOOL (WINAPI *SetAffinityFn)(HWND, DWORD);
            HMODULE user32 = GetModuleHandleW(L"user32.dll");
            if (user32) {
                SetAffinityFn fn = (SetAffinityFn) GetProcAddress(user32, "SetWindowDisplayAffinity");
                if (fn) fn(hwnd, 0x00000011);
            }
            return 0;
        }
        case WM_COMMAND: {
            int id = LOWORD(wp);
            if (id == IDC_START) StartRecording();
            else if (id == IDC_STOP) StopRecording();
            else if (id == IDC_PAUSE) {
                if (g_recording) {
                    bool next = !g_rec.Paused();
                    g_rec.Pause(next);
                    SetWindowTextW(g_btnPause, next ? L"继续" : L"暂停");
                    OnTimer();
                }
            }
            else if (id == IDC_OPEN) {
                std::wstring dir = ExeDir();
                wchar_t vids[MAX_PATH];
                if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_MYVIDEO, nullptr, 0, vids))) {
                    dir = std::wstring(vids) + L"\\轻录";
                }
                CreateDirectoryW(dir.c_str(), nullptr);
                ShellExecuteW(nullptr, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            }
            return 0;
        }
        case WM_CTLCOLORSTATIC:
            // 标签透明，跟白色窗口背景融为一体
            SetBkMode((HDC) lp, TRANSPARENT);
            SetTextColor((HDC) lp, RGB(32, 32, 32));
            return (LRESULT) GetStockObject(WHITE_BRUSH);
        case WM_HOTKEY:
            if (wp == 1) {
                if (g_recording) StopRecording();
                else StartRecording();
            }
            return 0;
        case WM_TIMER:
            if (wp == IDC_TIMER) OnTimer();
            return 0;
        case WM_CLOSE:
            if (g_recording) {
                if (MessageBoxW(hwnd, L"正在录制，确定要停止并保存吗？", L"轻录",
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

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, LPWSTR, int) {
    SetProcessDPIAware();
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    WNDCLASSW wc = {};
    wc.lpfnWndProc = WndProc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = (HBRUSH) (COLOR_WINDOW + 1);
    wc.lpszClassName = L"LightRecWnd";
    wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    RegisterClassW(&wc);

    int w = 420, h = 330;
    int sw = GetSystemMetrics(SM_CXSCREEN), sh = GetSystemMetrics(SM_CYSCREEN);
    HWND hwnd = CreateWindowExW(0, L"LightRecWnd", L"轻录 for Windows", WS_OVERLAPPED | WS_CAPTION |
                                WS_SYSMENU | WS_MINIMIZEBOX,
                                (sw - w) / 2, (sh - h) / 2, w, h, nullptr, nullptr, inst, nullptr);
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
