// KuroEnc — MMD の 「AVI出力」 から そのまま MP4 (H.264 + AAC) を 書き出す 「KuroMP4出力」 (くろ作 2026-12-01)
//
//  しくみ
//   * ビデオ圧縮 DMO (IMediaObject) 「KuroMP4出力」 を HKCU に 登録する (管理者権限 いらない)。
//     MMD の 圧縮コーデック一覧 (DirectShow の video compressor カテゴリ) に UtVideo などと 並んで 出る。
//   * MMD が 1枚ずつ 渡す RGB の 絵を NV12 (BT.709) に して、Media Foundation の IMFSinkWriter で
//     H.264 MP4 に する (使えれば GPU の ハードウェアエンコーダ、だめなら Windows の ソフトエンコーダ)。
//   * AVI Mux には 16 バイトの ダミーの 絵だけ 渡すので、AVI は 小さい (音声だけ 入った AVI になる)。
//   * 出力先は MMD が 決めた AVI の 名前 (x.avi → x.mp4)。KuroMP4.cpp の フックが 教えてくれる。
//   * 書き出しが 終わって AVI が 閉じられたら、AVI の 中の 音声 (PCM) を 取り出して、
//     H.264 は そのまま コピー + 音声は AAC に して 最終の MP4 を 作る。うまく いったら ダミー AVI は 消す。

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <mmreg.h>
#include <dshow.h>
#include <dvdmedia.h>
#include <dmo.h>
#include <dmoreg.h>
#include <uuids.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <codecapi.h>
#include <strmif.h>
#include <shlwapi.h>
#include <shlobj.h>
#include <commctrl.h>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <string>
#include <vector>
#include <mutex>
#include <thread>
#include <atomic>
#include <algorithm>

#pragma comment(lib, "mfplat.lib")
#pragma comment(lib, "mfreadwrite.lib")
#pragma comment(lib, "mfuuid.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "strmiids.lib")
#pragma comment(lib, "dmoguids.lib")
#pragma comment(lib, "msdmo.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "comctl32.lib")

#pragma comment(linker, "/EXPORT:DllGetClassObject,PRIVATE")
#pragma comment(linker, "/EXPORT:DllCanUnloadNow,PRIVATE")

extern HMODULE g_self;
void LOG(const char* fmt, ...);
std::string U8(const std::wstring& w);

// {EE61475B-68BA-4B50-9F0D-2F5B1333A06A}
static const GUID CLSID_KuroEnc = { 0xee61475b, 0x68ba, 0x4b50, { 0x9f, 0x0d, 0x2f, 0x5b, 0x13, 0x33, 0xa0, 0x6a } };
static const wchar_t* kClsidStr = L"{EE61475B-68BA-4B50-9F0D-2F5B1333A06A}";
static const wchar_t* kDmoName = L"KuroMP4出力 (MP4 H.264)";
static const DWORD kDummyFcc = MAKEFOURCC('K', 'M', 'P', '4');
static const DWORD kDummySize = 16;
static GUID FccGuid(DWORD fcc) { GUID g = { fcc, 0x0000, 0x0010, { 0x80, 0x00, 0x00, 0xAA, 0x00, 0x38, 0x9B, 0x71 } }; return g; }

static std::atomic<LONG> g_objs{ 0 };

// ---------------------------------------------------------------- settings (KuroMP4.ini)
struct Settings
{
    int bitrate1080 = 80;   // Mbps at 1920x1080
    int maxBitrate = 240;   // Mbps
    int hardware = 1;
    int audioKbps = 192;
    int deleteAvi = 1;
    int gopSeconds = 1;
    int audioVolume = 100;  // % (0-400)
    int audioNormalize = 0; // 1 = 音割れしない 最大の 音量に 自動で そろえる
    int notifyDone = 1;     // 1 = MP4 が できたら お知らせを 出す
};
static std::wstring DllDir()
{
    wchar_t p[MAX_PATH]; GetModuleFileNameW(g_self, p, MAX_PATH);
    PathRemoveFileSpecW(p); return p;
}
static Settings LoadSettings()
{
    std::wstring ini = DllDir() + L"\\KuroMP4.ini";
    if (GetFileAttributesW(ini.c_str()) == INVALID_FILE_ATTRIBUTES) {
        static const wchar_t* txt =
            L"\xFEFF; KuroMP4 の 設定 (MMD の 「KuroMP4出力」 で MP4 を 書き出す ときに 使う)\r\n"
            L"; 変えたら MMD を 開き直さなくても 次の 書き出しから 効く\r\n"
            L"[Output]\r\n"
            L"; 画質: 1920x1080 の ときの ビットレート (Mbps)。解像度が ちがうと 画素数に 合わせて 自動で 増減する\r\n"
            L"Bitrate1080p=80\r\n"
            L"; ビットレートの 上限 (Mbps)\r\n"
            L"MaxBitrate=240\r\n"
            L"; 1 = GPU の エンコーダを 使う (使えない ときは 自動で ソフト)、0 = いつも ソフト\r\n"
            L"Hardware=1\r\n"
            L"; 音声 (AAC) の ビットレート (kbps): 96 / 128 / 160 / 192\r\n"
            L"AudioKbps=192\r\n"
            L"; 1 = MP4 が できたら MMD が 作った 小さい ダミー AVI を 消す、0 = 残す\r\n"
            L"DeleteAvi=1\r\n"
            L"; キーフレームの 間隔 (秒)\r\n"
            L"KeyframeSeconds=1\r\n"
            L"; 音量 (%): 100 = そのまま。0〜400。「MP4ファイルに出力」の ときに 出る 画面でも 変えられる\r\n"
            L"AudioVolume=100\r\n"
            L"; 1 = 音割れしない 最大の 音量に 自動で そろえる (ノーマライズ。AudioVolume は 使わない)\r\n"
            L"AudioNormalize=0\r\n"
            L"; 1 = MP4 が できあがったら 「MP4が できました」 の お知らせを 出す、0 = 出さない\r\n"
            L"NotifyDone=1\r\n";
        HANDLE h = CreateFileW(ini.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h != INVALID_HANDLE_VALUE) { DWORD wr; WriteFile(h, txt, (DWORD)(wcslen(txt) * 2), &wr, nullptr); CloseHandle(h); }
    }
    Settings s;
    s.bitrate1080 = std::clamp((int)GetPrivateProfileIntW(L"Output", L"Bitrate1080p", 80, ini.c_str()), 1, 1000);
    s.maxBitrate = std::clamp((int)GetPrivateProfileIntW(L"Output", L"MaxBitrate", 240, ini.c_str()), 1, 1000);
    s.hardware = GetPrivateProfileIntW(L"Output", L"Hardware", 1, ini.c_str());
    s.audioKbps = (int)GetPrivateProfileIntW(L"Output", L"AudioKbps", 192, ini.c_str());
    s.deleteAvi = GetPrivateProfileIntW(L"Output", L"DeleteAvi", 1, ini.c_str());
    s.gopSeconds = std::clamp((int)GetPrivateProfileIntW(L"Output", L"KeyframeSeconds", 1, ini.c_str()), 1, 60);
    s.audioVolume = std::clamp((int)GetPrivateProfileIntW(L"Output", L"AudioVolume", 100, ini.c_str()), 0, 400);
    s.audioNormalize = GetPrivateProfileIntW(L"Output", L"AudioNormalize", 0, ini.c_str()) ? 1 : 0;
    s.notifyDone = GetPrivateProfileIntW(L"Output", L"NotifyDone", 1, ini.c_str()) ? 1 : 0;
    if (s.audioKbps != 96 && s.audioKbps != 128 && s.audioKbps != 160) s.audioKbps = 192;
    return s;
}

// ---------------------------------------------------------------- output path (set by KuroMP4.cpp hooks)
static std::mutex g_pathMx;
static std::wstring g_aviPath;
void KuroEnc_SetOutputPath(const std::wstring& avi)
{
    std::lock_guard<std::mutex> lk(g_pathMx);
    g_aviPath = avi;
}
static std::wstring GetAviPath()
{
    std::lock_guard<std::mutex> lk(g_pathMx);
    return g_aviPath;
}
std::wstring KuroEnc_EnsureIni() { LoadSettings(); return DllDir() + L"\\KuroMP4.ini"; }
// 「MP4ファイルに出力」 メニュー: MMD には ダミー AVI の 名前を 渡し、最終の MP4 名を ここで 覚えておく
static std::wstring g_ovDummy, g_ovMp4;
void KuroEnc_SetMp4Override(const std::wstring& dummyAvi, const std::wstring& mp4)
{
    std::lock_guard<std::mutex> lk(g_pathMx);
    g_ovDummy = dummyAvi; g_ovMp4 = mp4;
}
static bool TakeMp4Override(const std::wstring& avi, std::wstring& mp4)
{
    std::lock_guard<std::mutex> lk(g_pathMx);
    if (avi.empty() || g_ovDummy.empty() || _wcsicmp(avi.c_str(), g_ovDummy.c_str()) != 0) return false;
    mp4 = g_ovMp4; return true;
}
static std::wstring ReplaceExt(const std::wstring& p, const wchar_t* ext)
{
    size_t slash = p.find_last_of(L"\\/");
    size_t dot = p.find_last_of(L'.');
    if (dot != std::wstring::npos && (slash == std::wstring::npos || dot > slash)) return p.substr(0, dot) + ext;
    return p + ext;
}

// ---------------------------------------------------------------- registration (HKCU\Software\Classes)
static bool RegSetStr(HKEY root, const std::wstring& key, const wchar_t* name, const std::wstring& val)
{
    HKEY k; if (RegCreateKeyExW(root, key.c_str(), 0, nullptr, 0, KEY_SET_VALUE, nullptr, &k, nullptr) != ERROR_SUCCESS) return false;
    LONG r = RegSetValueExW(k, name, 0, REG_SZ, (const BYTE*)val.c_str(), (DWORD)((val.size() + 1) * 2));
    RegCloseKey(k); return r == ERROR_SUCCESS;
}
static bool RegSetBin(HKEY root, const std::wstring& key, const wchar_t* name, const void* p, DWORD n)
{
    HKEY k; if (RegCreateKeyExW(root, key.c_str(), 0, nullptr, 0, KEY_SET_VALUE, nullptr, &k, nullptr) != ERROR_SUCCESS) return false;
    LONG r = RegSetValueExW(k, name, 0, REG_BINARY, (const BYTE*)p, n);
    RegCloseKey(k); return r == ERROR_SUCCESS;
}
static bool RegSetDw(HKEY root, const std::wstring& key, const wchar_t* name, DWORD v)
{
    HKEY k; if (RegCreateKeyExW(root, key.c_str(), 0, nullptr, 0, KEY_SET_VALUE, nullptr, &k, nullptr) != ERROR_SUCCESS) return false;
    LONG r = RegSetValueExW(k, name, 0, REG_DWORD, (const BYTE*)&v, 4);
    RegCloseKey(k); return r == ERROR_SUCCESS;
}
static std::wstring GuidStr(const GUID& g)
{
    wchar_t b[64]; StringFromGUID2(g, b, 64);
    std::wstring s(b); // "{...}" -> DMO keys use no braces, lower-case is fine either way
    return s.substr(1, s.size() - 2);
}
void KuroEnc_Register()
{
    wchar_t dll[MAX_PATH]; GetModuleFileNameW(g_self, dll, MAX_PATH);
    const std::wstring base = L"Software\\Classes\\";
    bool ok = true;
    std::wstring clsKey = base + L"CLSID\\" + kClsidStr;
    ok &= RegSetStr(HKEY_CURRENT_USER, clsKey, nullptr, kDmoName);
    ok &= RegSetStr(HKEY_CURRENT_USER, clsKey + L"\\InprocServer32", nullptr, dll);
    ok &= RegSetStr(HKEY_CURRENT_USER, clsKey + L"\\InprocServer32", L"ThreadingModel", L"Both");
    std::wstring g = GuidStr(CLSID_KuroEnc);
    std::wstring dmoKey = base + L"DirectShow\\MediaObjects\\" + g;
    ok &= RegSetStr(HKEY_CURRENT_USER, dmoKey, nullptr, kDmoName);
    GUID in[4] = { MEDIATYPE_Video, MEDIASUBTYPE_RGB32, MEDIATYPE_Video, MEDIASUBTYPE_RGB24 };
    GUID out[2] = { MEDIATYPE_Video, FccGuid(kDummyFcc) };
    ok &= RegSetBin(HKEY_CURRENT_USER, dmoKey, L"InputTypes", in, sizeof(in));
    ok &= RegSetBin(HKEY_CURRENT_USER, dmoKey, L"OutputTypes", out, sizeof(out));
    ok &= RegSetDw(HKEY_CURRENT_USER, dmoKey, L"Flags", 0);
    std::wstring catKey = base + L"DirectShow\\MediaObjects\\Categories\\" + GuidStr(DMOCATEGORY_VIDEO_ENCODER) + L"\\" + g;
    ok &= RegSetStr(HKEY_CURRENT_USER, catKey, nullptr, L"");
    LOG("KuroEnc register (HKCU) %s : %s", ok ? "ok" : "FAILED", U8(dll).c_str());
}
void KuroEnc_Unregister()
{
    // 何も しない: 登録は 残しておく (次回 MMD 起動で また 上書きされる)。
    // 消すと DirectShow の 一覧の キャッシュと ずれる ことが あるため。
}

// ---------------------------------------------------------------- RGB -> NV12 (BT.709 limited)
// src: rows of BGR(A); srcTop points at the top row, srcStep = bytes from one row to the next row below (may be negative)
static void ConvertRows(const BYTE* srcTop, ptrdiff_t srcStep, int bpp, int w, int h, int encW, BYTE* Y, BYTE* UV, int y0, int y1)
{
    const int px = bpp / 8;
    for (int y = y0; y < y1; y += 2) {
        int ya = std::min(y, h - 1), yb = std::min(y + 1, h - 1);
        const BYTE* ra = srcTop + srcStep * ya;
        const BYTE* rb = srcTop + srcStep * yb;
        BYTE* Ya = Y + (size_t)y * encW;
        BYTE* Yb = Ya + encW;
        BYTE* C = UV + (size_t)(y / 2) * encW;
        for (int x = 0; x < encW; x += 2) {
            int xa = std::min(x, w - 1) * px, xb = std::min(x + 1, w - 1) * px;
            int B0 = ra[xa], G0 = ra[xa + 1], R0 = ra[xa + 2];
            int B1 = ra[xb], G1 = ra[xb + 1], R1 = ra[xb + 2];
            int B2 = rb[xa], G2 = rb[xa + 1], R2 = rb[xa + 2];
            int B3 = rb[xb], G3 = rb[xb + 1], R3 = rb[xb + 2];
            Ya[x]     = (BYTE)(((11966 * R0 + 40254 * G0 + 4064 * B0 + 32768) >> 16) + 16);
            Ya[x + 1] = (BYTE)(((11966 * R1 + 40254 * G1 + 4064 * B1 + 32768) >> 16) + 16);
            Yb[x]     = (BYTE)(((11966 * R2 + 40254 * G2 + 4064 * B2 + 32768) >> 16) + 16);
            Yb[x + 1] = (BYTE)(((11966 * R3 + 40254 * G3 + 4064 * B3 + 32768) >> 16) + 16);
            int R = R0 + R1 + R2 + R3, G = G0 + G1 + G2 + G3, B = B0 + B1 + B2 + B3;   // 4x
            int cb = (-6596 * R - 22189 * G + 28785 * B + (1 << 17)) >> 18;
            int cr = (28785 * R - 26145 * G - 2640 * B + (1 << 17)) >> 18;
            C[x] = (BYTE)std::clamp(cb + 128, 16, 240);
            C[x + 1] = (BYTE)std::clamp(cr + 128, 16, 240);
        }
    }
}

// ---------------------------------------------------------------- H.264 MP4 writer
static void EnsureMFStarted()
{
    static std::once_flag once;
    std::call_once(once, [] { HRESULT hr = MFStartup(MF_VERSION, MFSTARTUP_FULL); LOG("KuroEnc MFStartup %08X", hr); });
}
struct ComInit
{
    HRESULT hr;
    ComInit() { hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED); }
    ~ComInit() { if (SUCCEEDED(hr)) CoUninitialize(); }
};

class Mp4VideoWriter
{
public:
    std::wstring path;
    int w = 0, h = 0, encW = 0, encH = 0;
    UINT32 fpsN = 30, fpsD = 1;
    IMFSinkWriter* sw = nullptr;
    DWORD si = 0;
    LONGLONG frames = 0;
    std::vector<BYTE> nv12;
    std::string encoderName;
    bool hw = false;

    ~Mp4VideoWriter() { Finalize(); }

    bool Open(const std::wstring& p, int width, int height, UINT32 fn, UINT32 fd, const Settings& st)
    {
        EnsureMFStarted();
        path = p; w = width; h = height; fpsN = fn; fpsD = fd;
        encW = (w + 1) & ~1; encH = (h + 1) & ~1;
        double scale = (double)encW * encH / (1920.0 * 1080.0);
        UINT32 bps = (UINT32)std::min<double>((double)st.maxBitrate * 1e6, std::max(2e6, st.bitrate1080 * 1e6 * scale));
        for (int attempt = 0; attempt < 2; ++attempt) {
            bool useHw = st.hardware && attempt == 0;
            if (!st.hardware && attempt == 1) break;
            if (TryOpen(useHw, bps, st)) {
                hw = useHw;
                LOG("MP4 open %s : %dx%d (enc %dx%d) %u/%u fps, %.1f Mbps, encoder %s",
                    U8(path).c_str(), w, h, encW, encH, fpsN, fpsD, bps / 1e6, encoderName.c_str());
                nv12.assign((size_t)encW * encH * 3 / 2, 0);
                return true;
            }
            if (sw) { sw->Release(); sw = nullptr; }
            DeleteFileW(path.c_str());
        }
        return false;
    }

    bool TryOpen(bool useHw, UINT32 bps, const Settings& st)
    {
        IMFAttributes* at = nullptr;
        MFCreateAttributes(&at, 3);
        at->SetUINT32(MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, useHw ? TRUE : FALSE);
        at->SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_MPEG4);
        HRESULT hr = MFCreateSinkWriterFromURL(path.c_str(), nullptr, at, &sw);
        at->Release();
        if (FAILED(hr)) { LOG("MFCreateSinkWriterFromURL failed %08X (hw %d)", hr, useHw); return false; }
        IMFMediaType* out = nullptr; MFCreateMediaType(&out);
        out->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        out->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_H264);
        out->SetUINT32(MF_MT_AVG_BITRATE, bps);
        out->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        out->SetUINT32(MF_MT_MPEG2_PROFILE, eAVEncH264VProfile_High);
        MFSetAttributeSize(out, MF_MT_FRAME_SIZE, encW, encH);
        MFSetAttributeRatio(out, MF_MT_FRAME_RATE, fpsN, fpsD);
        MFSetAttributeRatio(out, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        out->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
        out->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
        out->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
        out->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
        hr = sw->AddStream(out, &si);
        out->Release();
        if (FAILED(hr)) { LOG("AddStream(H264) failed %08X (hw %d)", hr, useHw); return false; }
        IMFMediaType* in = nullptr; MFCreateMediaType(&in);
        in->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
        in->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_NV12);
        in->SetUINT32(MF_MT_INTERLACE_MODE, MFVideoInterlace_Progressive);
        MFSetAttributeSize(in, MF_MT_FRAME_SIZE, encW, encH);
        MFSetAttributeRatio(in, MF_MT_FRAME_RATE, fpsN, fpsD);
        MFSetAttributeRatio(in, MF_MT_PIXEL_ASPECT_RATIO, 1, 1);
        in->SetUINT32(MF_MT_DEFAULT_STRIDE, (UINT32)encW);
        in->SetUINT32(MF_MT_YUV_MATRIX, MFVideoTransferMatrix_BT709);
        in->SetUINT32(MF_MT_VIDEO_PRIMARIES, MFVideoPrimaries_BT709);
        in->SetUINT32(MF_MT_TRANSFER_FUNCTION, MFVideoTransFunc_709);
        in->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE, MFNominalRange_16_235);
        // encoder parameters (rate control / GOP) — passed at SetInputMediaType time
        IMFAttributes* enc = nullptr; MFCreateAttributes(&enc, 4);
        enc->SetUINT32(CODECAPI_AVEncCommonRateControlMode, eAVEncCommonRateControlMode_UnconstrainedVBR);
        enc->SetUINT32(CODECAPI_AVEncCommonMeanBitRate, bps);
        enc->SetUINT32(CODECAPI_AVEncMPVGOPSize, (UINT32)std::max<UINT64>(1, (UINT64)st.gopSeconds * fpsN / fpsD));
        enc->SetUINT32(CODECAPI_AVEncCommonQualityVsSpeed, 100);
        hr = sw->SetInputMediaType(si, in, enc);
        in->Release(); enc->Release();
        if (FAILED(hr)) { LOG("SetInputMediaType(NV12) failed %08X (hw %d)", hr, useHw); return false; }
        hr = sw->BeginWriting();
        if (FAILED(hr)) { LOG("BeginWriting failed %08X (hw %d)", hr, useHw); return false; }
        encoderName = useHw ? "hardware-allowed" : "software";
        IMFTransform* mft = nullptr;
        if (SUCCEEDED(sw->GetServiceForStream(si, GUID_NULL, IID_PPV_ARGS(&mft)))) {
            IMFAttributes* ma = nullptr;
            if (SUCCEEDED(mft->GetAttributes(&ma)) && ma) {
                WCHAR* nm = nullptr; UINT32 len = 0;
                if (SUCCEEDED(ma->GetAllocatedString(MFT_FRIENDLY_NAME_Attribute, &nm, &len))) { encoderName = U8(nm); CoTaskMemFree(nm); }
                else if (SUCCEEDED(ma->GetAllocatedString(MFT_ENUM_HARDWARE_URL_Attribute, &nm, &len))) { encoderName = "HW " + U8(nm); CoTaskMemFree(nm); }
                ma->Release();
            }
            mft->Release();
        }
        return true;
    }

    // bottom-up = DIB with positive biHeight
    bool WriteFrame(const BYTE* data, size_t len, int bpp, bool bottomUp, LONGLONG t100, LONGLONG d100)
    {
        if (!sw) return false;
        size_t rowB = (((size_t)w * bpp / 8) + 3) & ~(size_t)3;
        if (len < rowB * h) { LOG("frame too small (%zu < %zu)", len, rowB * h); return false; }
        const BYTE* top = bottomUp ? data + rowB * (h - 1) : data;
        ptrdiff_t step = bottomUp ? -(ptrdiff_t)rowB : (ptrdiff_t)rowB;
        BYTE* Y = nv12.data(); BYTE* UV = Y + (size_t)encW * encH;
        int nth = (int)std::clamp<unsigned>(std::thread::hardware_concurrency(), 1, 8);
        if ((LONGLONG)encW * encH < 640 * 480) nth = 1;
        int band = ((encH / nth) + 1) & ~1;
        std::vector<std::thread> th;
        for (int i = 0; i < nth; ++i) {
            int y0 = i * band, y1 = std::min(encH, y0 + band);
            if (y0 >= y1) break;
            if (i == nth - 1 || y1 == encH) { ConvertRows(top, step, bpp, w, h, encW, Y, UV, y0, encH); break; }
            th.emplace_back(ConvertRows, top, step, bpp, w, h, encW, Y, UV, y0, y1);
        }
        for (auto& t : th) t.join();

        IMFMediaBuffer* buf = nullptr;
        HRESULT hr = MFCreateMemoryBuffer((DWORD)nv12.size(), &buf);
        if (FAILED(hr)) return false;
        BYTE* p = nullptr; buf->Lock(&p, nullptr, nullptr);
        memcpy(p, nv12.data(), nv12.size());
        buf->Unlock(); buf->SetCurrentLength((DWORD)nv12.size());
        IMFSample* s = nullptr; MFCreateSample(&s);
        s->AddBuffer(buf); buf->Release();
        s->SetSampleTime(t100); s->SetSampleDuration(d100);
        hr = sw->WriteSample(si, s);
        s->Release();
        if (FAILED(hr)) { LOG("WriteSample failed %08X at frame %lld", hr, frames); return false; }
        ++frames;
        return true;
    }

    bool Finalize()
    {
        if (!sw) return false;
        HRESULT hr = sw->Finalize();
        sw->Release(); sw = nullptr;
        LOG("MP4 video finalize %08X : %lld frames -> %s", hr, frames, U8(path).c_str());
        return SUCCEEDED(hr);
    }
};

// ---------------------------------------------------------------- AVI audio extraction
struct AviAudio
{
    std::vector<BYTE> fmt;     // WAVEFORMATEX(+extra)
    std::vector<BYTE> pcm;
    DWORD start = 0, scale = 0, rate = 0;   // strh.dwStart / dwScale / dwRate
};
static bool ReadAt(HANDLE f, uint64_t off, void* p, DWORD n)
{
    LARGE_INTEGER li; li.QuadPart = (LONGLONG)off;
    if (!SetFilePointerEx(f, li, nullptr, FILE_BEGIN)) return false;
    DWORD rd = 0; return ReadFile(f, p, n, &rd, nullptr) && rd == n;
}
struct AviWalker
{
    HANDLE f; uint64_t size;
    int curStrl = -1, audioIdx = -1;
    DWORD curType = 0;
    char audTag[4] = {};
    AviAudio* out;

    void Walk(uint64_t off, uint64_t end, int depth)
    {
        while (off + 8 <= end && depth < 8) {
            DWORD hdr[2];
            if (!ReadAt(f, off, hdr, 8)) return;
            DWORD id = hdr[0], len = hdr[1];
            uint64_t body = off + 8, next = body + len + (len & 1);
            if (next > end || next > size) next = std::min(end, size);
            if (id == MAKEFOURCC('R', 'I', 'F', 'F') || id == MAKEFOURCC('L', 'I', 'S', 'T')) {
                DWORD type = 0; if (!ReadAt(f, body, &type, 4)) return;
                if (type == MAKEFOURCC('s', 't', 'r', 'l')) { ++curStrl; curType = 0; }
                Walk(body + 4, std::min<uint64_t>(body + len, end), depth + 1);
            } else if (id == MAKEFOURCC('s', 't', 'r', 'h') && len >= 32) {
                DWORD sh[8]; ReadAt(f, body, sh, sizeof(sh));   // fccType fccHandler flags prio/lang initFrames scale rate start
                curType = sh[0];
                if (curType == MAKEFOURCC('a', 'u', 'd', 's') && audioIdx < 0) {
                    audioIdx = curStrl;
                    out->scale = sh[5]; out->rate = sh[6]; out->start = sh[7];
                    audTag[0] = (char)('0' + audioIdx / 10); audTag[1] = (char)('0' + audioIdx % 10); audTag[2] = 'w'; audTag[3] = 'b';
                }
            } else if (id == MAKEFOURCC('s', 't', 'r', 'f') && curType == MAKEFOURCC('a', 'u', 'd', 's') && curStrl == audioIdx && out->fmt.empty()) {
                if (len >= 16 && len < 4096) { out->fmt.resize(len); ReadAt(f, body, out->fmt.data(), len); }
            } else if (audioIdx >= 0 && memcmp(&id, audTag, 4) == 0 && len > 0) {
                size_t o = out->pcm.size();
                if (o + len < ((size_t)1 << 33)) {
                    out->pcm.resize(o + len);
                    if (!ReadAt(f, body, out->pcm.data() + o, len)) out->pcm.resize(o);
                }
            }
            off = next;
        }
    }
};
static bool ReadAviAudio(const std::wstring& path, AviAudio& a)
{
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (f == INVALID_HANDLE_VALUE) { LOG("open avi failed %lu", GetLastError()); return false; }
    LARGE_INTEGER sz; GetFileSizeEx(f, &sz);
    AviWalker w{ f, (uint64_t)sz.QuadPart }; w.out = &a;
    w.Walk(0, (uint64_t)sz.QuadPart, 0);
    CloseHandle(f);
    LOG("avi audio: stream %d, fmt %zu bytes, pcm %zu bytes, start %lu", w.audioIdx, a.fmt.size(), a.pcm.size(), a.start);
    return w.audioIdx >= 0 && a.fmt.size() >= 16 && !a.pcm.empty();
}

// to 16-bit PCM, 1-2 channels, 44100/48000 Hz (AAC encoder limits)
static bool NormalizePcm(const AviAudio& a, std::vector<int16_t>& out, UINT32& rate, UINT32& ch)
{
    const WAVEFORMATEX* wf = (const WAVEFORMATEX*)a.fmt.data();
    WORD tag = wf->wFormatTag;
    if (tag == WAVE_FORMAT_EXTENSIBLE && a.fmt.size() >= sizeof(WAVEFORMATEXTENSIBLE)) {
        auto we = (const WAVEFORMATEXTENSIBLE*)wf;
        tag = IsEqualGUID(we->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT) ? WAVE_FORMAT_IEEE_FLOAT : WAVE_FORMAT_PCM;
    }
    UINT32 inCh = wf->nChannels, bits = wf->wBitsPerSample, inRate = wf->nSamplesPerSec;
    if (inCh == 0 || inRate == 0 || (tag != WAVE_FORMAT_PCM && tag != WAVE_FORMAT_IEEE_FLOAT)) { LOG("unsupported audio tag %u ch %u", wf->wFormatTag, inCh); return false; }
    UINT32 bps = bits / 8; if (bps == 0) return false;
    UINT32 block = std::max<UINT32>(wf->nBlockAlign, inCh * bps);
    size_t n = a.pcm.size() / block;
    ch = std::min<UINT32>(inCh, 2);
    std::vector<float> f((size_t)n * ch);
    for (size_t i = 0; i < n; ++i) for (UINT32 c = 0; c < ch; ++c) {
        const BYTE* p = a.pcm.data() + i * block + c * bps;
        float v = 0;
        if (tag == WAVE_FORMAT_IEEE_FLOAT && bps == 4) v = *(const float*)p;
        else if (bps == 1) v = (p[0] - 128) / 128.0f;
        else if (bps == 2) v = *(const int16_t*)p / 32768.0f;
        else if (bps == 3) v = (int32_t)((p[0] << 8) | (p[1] << 16) | ((uint32_t)p[2] << 24)) / 2147483648.0f;
        else if (bps == 4) v = *(const int32_t*)p / 2147483648.0f;
        f[i * ch + c] = v;
    }
    rate = (inRate == 44100 || inRate == 48000) ? inRate : 48000;
    size_t m = n;
    if (rate != inRate) {                       // simple linear resample
        m = (size_t)((double)n * rate / inRate);
        std::vector<float> g(m * ch);
        for (size_t i = 0; i < m; ++i) {
            double pos = (double)i * inRate / rate; size_t i0 = (size_t)pos; double fr = pos - i0;
            size_t i1 = std::min(i0 + 1, n - 1); i0 = std::min(i0, n - 1);
            for (UINT32 c = 0; c < ch; ++c) g[i * ch + c] = (float)(f[i0 * ch + c] * (1 - fr) + f[i1 * ch + c] * fr);
        }
        f.swap(g);
        LOG("audio resampled %u -> %u Hz", inRate, rate);
    }
    out.resize(m * ch);
    for (size_t i = 0; i < out.size(); ++i) out[i] = (int16_t)std::clamp((int)lrintf(f[i] * 32768.0f), -32768, 32767);
    LOG("audio: %u ch %u bit %u Hz -> %u ch 16 bit %u Hz, %zu frames (%.2fs)", inCh, bits, inRate, ch, rate, m, (double)m / rate);
    return m > 0;
}

// video (H.264 passthrough from tmp mp4) + AAC from pcm -> final mp4
static bool Remux(const std::wstring& videoMp4, const std::vector<int16_t>& pcm, UINT32 rate, UINT32 ch, LONGLONG audioOffset100, const std::wstring& outMp4, const Settings& st)
{
    IMFSourceReader* rd = nullptr;
    HRESULT hr = MFCreateSourceReaderFromURL(videoMp4.c_str(), nullptr, &rd);
    if (FAILED(hr)) { LOG("remux: open video failed %08X", hr); return false; }
    rd->SetStreamSelection((DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
    rd->SetStreamSelection((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);
    IMFMediaType* vt = nullptr;
    rd->GetNativeMediaType((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &vt);
    IMFSinkWriter* sw = nullptr;
    IMFAttributes* at = nullptr; MFCreateAttributes(&at, 1);
    at->SetGUID(MF_TRANSCODE_CONTAINERTYPE, MFTranscodeContainerType_MPEG4);
    hr = MFCreateSinkWriterFromURL(outMp4.c_str(), nullptr, at, &sw);
    at->Release();
    bool ok = false;
    DWORD vs = 0, as = 0;
    if (SUCCEEDED(hr) && vt) hr = sw->AddStream(vt, &vs);
    if (SUCCEEDED(hr)) hr = sw->SetInputMediaType(vs, vt, nullptr);
    if (FAILED(hr)) LOG("remux: video stream setup failed %08X", hr);
    if (SUCCEEDED(hr)) {
        IMFMediaType* ao = nullptr; MFCreateMediaType(&ao);
        ao->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        ao->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_AAC);
        ao->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        ao->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, rate);
        ao->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, ch);
        ao->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, (UINT32)st.audioKbps * 1000 / 8);
        ao->SetUINT32(MF_MT_AAC_PAYLOAD_TYPE, 0);
        hr = sw->AddStream(ao, &as); ao->Release();
        IMFMediaType* ai = nullptr; MFCreateMediaType(&ai);
        ai->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Audio);
        ai->SetGUID(MF_MT_SUBTYPE, MFAudioFormat_PCM);
        ai->SetUINT32(MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        ai->SetUINT32(MF_MT_AUDIO_SAMPLES_PER_SECOND, rate);
        ai->SetUINT32(MF_MT_AUDIO_NUM_CHANNELS, ch);
        ai->SetUINT32(MF_MT_AUDIO_BLOCK_ALIGNMENT, ch * 2);
        ai->SetUINT32(MF_MT_AUDIO_AVG_BYTES_PER_SECOND, rate * ch * 2);
        ai->SetUINT32(MF_MT_ALL_SAMPLES_INDEPENDENT, TRUE);
        if (SUCCEEDED(hr)) hr = sw->SetInputMediaType(as, ai, nullptr);
        ai->Release();
        if (FAILED(hr)) LOG("remux: audio stream setup failed %08X", hr);
    }
    if (SUCCEEDED(hr)) hr = sw->BeginWriting();
    if (SUCCEEDED(hr)) {
        const size_t chunk = 4096;                 // frames per audio write
        size_t aPos = 0, aTotal = pcm.size() / ch;
        {   // audio no longer than the video
            PROPVARIANT pv; PropVariantInit(&pv);
            if (SUCCEEDED(rd->GetPresentationAttribute((DWORD)MF_SOURCE_READER_MEDIASOURCE, MF_PD_DURATION, &pv)) && pv.uhVal.QuadPart > 0) {
                double vsec = (double)(LONGLONG)pv.uhVal.QuadPart / 1e7 - (double)audioOffset100 / 1e7;
                if (vsec > 0) aTotal = std::min(aTotal, (size_t)(vsec * rate + 0.5));
            }
            PropVariantClear(&pv);
        }
        bool vEnd = false; LONGLONG vNext = 0; LONGLONG vEndTime = 0;
        IMFSample* pend = nullptr; LONGLONG pendT = 0;
        size_t vCount = 0;
        for (;;) {
            if (!pend && !vEnd) {
                DWORD idx, fl; LONGLONG ts;
                hr = rd->ReadSample((DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &idx, &fl, &ts, &pend);
                if (FAILED(hr) || (fl & MF_SOURCE_READERF_ENDOFSTREAM)) { vEnd = true; if (pend) { pend->Release(); pend = nullptr; } }
                else if (pend) { pendT = ts; LONGLONG d = 0; pend->GetSampleDuration(&d); vEndTime = std::max(vEndTime, ts + d); }
            }
            LONGLONG aT = audioOffset100 + (LONGLONG)((double)aPos * 1e7 / rate);
            bool aLeft = aPos < aTotal;
            if (!pend && !aLeft) break;
            if (pend && (!aLeft || pendT <= aT)) {
                hr = sw->WriteSample(vs, pend); pend->Release(); pend = nullptr; ++vCount;
                if (FAILED(hr)) { LOG("remux: write video failed %08X", hr); break; }
                continue;
            }
            // audio: don't run past the video end
            if (vEnd && vEndTime > 0 && aT >= vEndTime) { aPos = aTotal; continue; }
            size_t nfr = std::min(chunk, aTotal - aPos);
            IMFMediaBuffer* b = nullptr; MFCreateMemoryBuffer((DWORD)(nfr * ch * 2), &b);
            BYTE* p = nullptr; b->Lock(&p, nullptr, nullptr);
            memcpy(p, &pcm[aPos * ch], nfr * ch * 2);
            b->Unlock(); b->SetCurrentLength((DWORD)(nfr * ch * 2));
            IMFSample* s = nullptr; MFCreateSample(&s); s->AddBuffer(b); b->Release();
            s->SetSampleTime(aT); s->SetSampleDuration((LONGLONG)((double)nfr * 1e7 / rate));
            hr = sw->WriteSample(as, s); s->Release();
            if (FAILED(hr)) { LOG("remux: write audio failed %08X", hr); break; }
            aPos += nfr;
        }
        if (pend) pend->Release();
        if (SUCCEEDED(hr)) { hr = sw->Finalize(); ok = SUCCEEDED(hr); }
        LOG("remux: %zu video samples, audio %.2fs, finalize %08X", vCount, (double)aPos / rate, hr);
    } else LOG("remux: BeginWriting failed %08X", hr);
    if (sw) sw->Release();
    if (vt) vt->Release();
    rd->Release();
    return ok;
}

// 音量 (AudioVolume %) か ノーマライズ (ピークを -1 dBFS に) を かける。はみ出しは 切る
static void ApplyVolume(std::vector<int16_t>& pcm, const Settings& st)
{
    int peak = 0;
    for (int16_t v : pcm) peak = std::max(peak, std::abs((int)v));
    double gain;
    if (st.audioNormalize) gain = peak > 0 ? 32767.0 * 0.891 / peak : 1.0;   // -1 dBFS
    else gain = st.audioVolume / 100.0;
    size_t clipped = 0;
    if (gain != 1.0) {
        for (auto& v : pcm) {
            long x = lround(v * gain);
            if (x > 32767) { x = 32767; ++clipped; } else if (x < -32768) { x = -32768; ++clipped; }
            v = (int16_t)x;
        }
    }
    LOG("audio volume: %s, gain %.3f (%.1f dB), peak before %d, clipped %zu samples",
        st.audioNormalize ? "normalize" : "manual", gain, gain > 0 ? 20 * log10(gain) : -999.0, peak, clipped);
}

// after the export: wait for the AVI to be closed, then add audio and clean up
// 書き出しの あと MP4 を 仕上げて いる 数 (MMD を 閉じる ときに 待つ)
static std::atomic<int> g_postBusy{ 0 };
int KuroEnc_PostBusy() { return g_postBusy.load(); }
struct PostBusyGuard { ~PostBusyGuard() { g_postBusy--; } };

static void PostProcess(std::wstring aviPath, std::wstring tmpMp4, std::wstring finalMp4, Settings st, bool forceDeleteAvi)
{
    PostBusyGuard busyGuard;        // g_postBusy は 呼ぶ 前に 増やして ある
    ComInit com;
    EnsureMFStarted();
    bool haveAvi = !aviPath.empty();
    if (haveAvi) {
        // the AVI mux / file writer closes the file a little after the encoder stops
        DWORD t0 = GetTickCount();
        bool closed = false;
        for (;;) {
            HANDLE h = CreateFileW(aviPath.c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
            if (h != INVALID_HANDLE_VALUE) { CloseHandle(h); closed = true; break; }
            DWORD e = GetLastError();
            if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) break;
            if (GetTickCount() - t0 > 10 * 60 * 1000) break;
            Sleep(200);
        }
        LOG("post: avi %s after %lu ms", closed ? "closed" : "NOT available", GetTickCount() - t0);
        haveAvi = closed;
    }
    bool done = false;
    if (haveAvi) {
        AviAudio a;
        std::vector<int16_t> pcm; UINT32 rate = 0, ch = 0;
        if (ReadAviAudio(aviPath, a) && NormalizePcm(a, pcm, rate, ch)) {
            ApplyVolume(pcm, st);
            const WAVEFORMATEX* wf = (const WAVEFORMATEX*)a.fmt.data();
            (void)wf;
            LONGLONG off = a.rate ? (LONGLONG)((double)a.start * a.scale * 1e7 / a.rate) : 0;
            // 仕上げ中は 別の 名前で 書いて、できあがってから .mp4 に する (途中の ファイルを 開いて しまわない ように)
            std::wstring muxTmp = ReplaceExt(finalMp4, L".kuromp4_mux.mp4");
            DeleteFileW(muxTmp.c_str());
            if (Remux(tmpMp4, pcm, rate, ch, off, muxTmp, st)
                && MoveFileExW(muxTmp.c_str(), finalMp4.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
                DeleteFileW(tmpMp4.c_str());
                done = true;
                LOG("post: MP4 with audio -> %s", U8(finalMp4).c_str());
            } else {
                LOG("post: remux FAILED (%lu), keeping video-only mp4", GetLastError());
                DeleteFileW(muxTmp.c_str());
            }
        } else LOG("post: no audio in avi");
    }
    if (!done) {
        DeleteFileW(finalMp4.c_str());
        if (MoveFileExW(tmpMp4.c_str(), finalMp4.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) { done = true; LOG("post: video-only MP4 -> %s", U8(finalMp4).c_str()); }
        else LOG("post: rename failed %lu", GetLastError());
    }
    if (done && haveAvi && (st.deleteAvi || forceDeleteAvi)) {
        BOOL d = DeleteFileW(aviPath.c_str());
        LOG("post: delete dummy avi %s", d ? "ok" : "failed");
    }
    if (done && st.notifyDone) {
        std::wstring msg = L"MP4が できました！\n\n" + finalMp4;
        MessageBoxW(nullptr, msg.c_str(), L"KuroMP4", MB_OK | MB_ICONINFORMATION | MB_TOPMOST | MB_SETFOREGROUND);
    } else if (!done) {
        std::wstring msg = L"MP4を 仕上げられませんでした。\nKuroMP4.log を 見てください。\n\n" + finalMp4;
        MessageBoxW(nullptr, msg.c_str(), L"KuroMP4", MB_OK | MB_ICONWARNING | MB_TOPMOST | MB_SETFOREGROUND);
    }
}

// ---------------------------------------------------------------- the DMO
static bool ParseVideoType(const DMO_MEDIA_TYPE* mt, int& w, int& h, int& bpp, bool& bottomUp, REFERENCE_TIME& atpf)
{
    if (!mt || !IsEqualGUID(mt->majortype, MEDIATYPE_Video)) return false;
    if (IsEqualGUID(mt->subtype, MEDIASUBTYPE_RGB32) || IsEqualGUID(mt->subtype, MEDIASUBTYPE_ARGB32)) bpp = 32;
    else if (IsEqualGUID(mt->subtype, MEDIASUBTYPE_RGB24)) bpp = 24;
    else return false;
    const BITMAPINFOHEADER* bi = nullptr;
    if (IsEqualGUID(mt->formattype, FORMAT_VideoInfo) && mt->cbFormat >= sizeof(VIDEOINFOHEADER) && mt->pbFormat) {
        auto vi = (const VIDEOINFOHEADER*)mt->pbFormat; bi = &vi->bmiHeader; atpf = vi->AvgTimePerFrame;
    } else if (IsEqualGUID(mt->formattype, FORMAT_VideoInfo2) && mt->cbFormat >= sizeof(VIDEOINFOHEADER2) && mt->pbFormat) {
        auto vi = (const VIDEOINFOHEADER2*)mt->pbFormat; bi = &vi->bmiHeader; atpf = vi->AvgTimePerFrame;
    } else return false;
    if (bi->biCompression != BI_RGB && bi->biCompression != BI_BITFIELDS) return false;
    if (bi->biBitCount != bpp) return false;
    w = bi->biWidth; h = bi->biHeight < 0 ? -bi->biHeight : bi->biHeight; bottomUp = bi->biHeight > 0;
    return w >= 16 && h >= 16 && w <= 8192 && h <= 8192;
}
static void FpsFromAtpf(REFERENCE_TIME atpf, UINT32& n, UINT32& d)
{
    n = 30; d = 1;
    if (atpf <= 0) return;
    double fps = 1e7 / (double)atpf;
    struct { double f; UINT32 n, d; } known[] = { {23.976, 24000, 1001}, {29.97, 30000, 1001}, {59.94, 60000, 1001} };
    for (auto& k : known) if (fabs(fps - k.f) < 0.005) { n = k.n; d = k.d; return; }
    double r = floor(fps + 0.5);
    if (fabs(fps - r) < 0.01) { n = (UINT32)r; d = 1; return; }
    n = (UINT32)llround(fps * 1000); d = 1000;
}

class KuroEncDMO : public IMediaObject
{
    // COM aggregation: the DirectShow DMO wrapper filter creates DMOs aggregated
    struct Inner : IUnknown
    {
        KuroEncDMO* o;
        LONG ref = 1;
        STDMETHODIMP QueryInterface(REFIID iid, void** pp) override
        {
            if (!pp) return E_POINTER;
            if (iid == IID_IUnknown) { *pp = static_cast<IUnknown*>(this); AddRef(); return S_OK; }
            if (iid == IID_IMediaObject) { *pp = static_cast<IMediaObject*>(o); o->AddRef(); return S_OK; }
            *pp = nullptr; return E_NOINTERFACE;
        }
        STDMETHODIMP_(ULONG) AddRef() override { return InterlockedIncrement(&ref); }
        STDMETHODIMP_(ULONG) Release() override { LONG r = InterlockedDecrement(&ref); if (r == 0) delete o; return r; }
    } inner;
    IUnknown* outer;
    std::mutex mx;
    DMO_MEDIA_TYPE inType{}, outType{};
    bool hasIn = false, hasOut = false;
    int w = 0, h = 0, bpp = 32; bool bottomUp = true; REFERENCE_TIME atpf = 0;
    UINT32 fpsN = 30, fpsD = 1;
    // pending output
    bool pending = false; REFERENCE_TIME pT = 0, pD = 0; bool pHasT = false;
    // encoder
    Mp4VideoWriter* mp4 = nullptr;
    bool encFailed = false;
    LONGLONG frameNo = 0;
    std::wstring aviPath, tmpMp4, finalMp4;
    bool mp4Menu = false;
    Settings st;

public:
    explicit KuroEncDMO(IUnknown* out) { inner.o = this; outer = out ? out : static_cast<IUnknown*>(&inner); ++g_objs; LOG("KuroEnc DMO created (aggregated %d)", out ? 1 : 0); }
    IUnknown* InnerUnknown() { return &inner; }
    ~KuroEncDMO()
    {
        StopEncoding();
        if (hasIn) MoFreeMediaType(&inType);
        if (hasOut) MoFreeMediaType(&outType);
        --g_objs; LOG("KuroEnc DMO destroyed");
    }

    // IUnknown
    STDMETHODIMP QueryInterface(REFIID iid, void** pp) override { return outer->QueryInterface(iid, pp); }
    STDMETHODIMP_(ULONG) AddRef() override { return outer->AddRef(); }
    STDMETHODIMP_(ULONG) Release() override { return outer->Release(); }

    // IMediaObject
    STDMETHODIMP GetStreamCount(DWORD* i, DWORD* o) override { if (!i || !o) return E_POINTER; *i = 1; *o = 1; return S_OK; }
    STDMETHODIMP GetInputStreamInfo(DWORD idx, DWORD* fl) override
    {
        if (idx) return DMO_E_INVALIDSTREAMINDEX; if (!fl) return E_POINTER;
        *fl = DMO_INPUT_STREAMF_WHOLE_SAMPLES | DMO_INPUT_STREAMF_SINGLE_SAMPLE_PER_BUFFER | DMO_INPUT_STREAMF_FIXED_SAMPLE_SIZE; return S_OK;
    }
    STDMETHODIMP GetOutputStreamInfo(DWORD idx, DWORD* fl) override
    {
        if (idx) return DMO_E_INVALIDSTREAMINDEX; if (!fl) return E_POINTER;
        *fl = DMO_OUTPUT_STREAMF_WHOLE_SAMPLES | DMO_OUTPUT_STREAMF_SINGLE_SAMPLE_PER_BUFFER | DMO_OUTPUT_STREAMF_FIXED_SAMPLE_SIZE; return S_OK;
    }
    STDMETHODIMP GetInputType(DWORD idx, DWORD ti, DMO_MEDIA_TYPE* mt) override
    {
        if (idx) return DMO_E_INVALIDSTREAMINDEX;
        if (ti > 1) return DMO_E_NO_MORE_ITEMS;
        if (!mt) return S_OK;
        HRESULT hr = MoInitMediaType(mt, 0); if (FAILED(hr)) return hr;
        mt->majortype = MEDIATYPE_Video; mt->subtype = ti == 0 ? MEDIASUBTYPE_RGB32 : MEDIASUBTYPE_RGB24;
        mt->formattype = GUID_NULL; mt->bFixedSizeSamples = TRUE;
        return S_OK;
    }
    void MakeOutType(DMO_MEDIA_TYPE* mt)
    {
        MoInitMediaType(mt, sizeof(VIDEOINFOHEADER));
        mt->majortype = MEDIATYPE_Video;
        mt->subtype = FccGuid(kDummyFcc);
        mt->formattype = FORMAT_VideoInfo;
        mt->bFixedSizeSamples = TRUE; mt->bTemporalCompression = FALSE; mt->lSampleSize = kDummySize;
        auto vi = (VIDEOINFOHEADER*)mt->pbFormat; ZeroMemory(vi, sizeof(*vi));
        SetRect(&vi->rcSource, 0, 0, w, h); vi->rcTarget = vi->rcSource;
        vi->AvgTimePerFrame = atpf;
        vi->dwBitRate = atpf > 0 ? (DWORD)(kDummySize * 8 * 10000000LL / atpf) : 0;
        vi->bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        vi->bmiHeader.biWidth = w; vi->bmiHeader.biHeight = h; vi->bmiHeader.biPlanes = 1;
        vi->bmiHeader.biBitCount = 24; vi->bmiHeader.biCompression = kDummyFcc; vi->bmiHeader.biSizeImage = kDummySize;
    }
    STDMETHODIMP GetOutputType(DWORD idx, DWORD ti, DMO_MEDIA_TYPE* mt) override
    {
        if (idx) return DMO_E_INVALIDSTREAMINDEX;
        if (ti > 0) return DMO_E_NO_MORE_ITEMS;
        std::lock_guard<std::mutex> lk(mx);
        if (!hasIn) return DMO_E_TYPE_NOT_SET;
        if (mt) MakeOutType(mt);
        return S_OK;
    }
    STDMETHODIMP SetInputType(DWORD idx, const DMO_MEDIA_TYPE* mt, DWORD fl) override
    {
        if (idx) return DMO_E_INVALIDSTREAMINDEX;
        std::lock_guard<std::mutex> lk(mx);
        if (fl & DMO_SET_TYPEF_CLEAR) { if (hasIn) { MoFreeMediaType(&inType); hasIn = false; } return S_OK; }
        int nw, nh, nb; bool bu; REFERENCE_TIME at = 0;
        if (!ParseVideoType(mt, nw, nh, nb, bu, at)) return DMO_E_TYPE_NOT_ACCEPTED;
        if (fl & DMO_SET_TYPEF_TEST_ONLY) return S_OK;
        if (hasIn) MoFreeMediaType(&inType);
        MoCopyMediaType(&inType, mt); hasIn = true;
        w = nw; h = nh; bpp = nb; bottomUp = bu; atpf = at;
        FpsFromAtpf(atpf, fpsN, fpsD);
        LOG("KuroEnc SetInputType %dx%d %d bpp %s atpf %lld -> %u/%u fps", w, h, bpp, bottomUp ? "bottom-up" : "top-down", (long long)atpf, fpsN, fpsD);
        return S_OK;
    }
    STDMETHODIMP SetOutputType(DWORD idx, const DMO_MEDIA_TYPE* mt, DWORD fl) override
    {
        if (idx) return DMO_E_INVALIDSTREAMINDEX;
        std::lock_guard<std::mutex> lk(mx);
        if (fl & DMO_SET_TYPEF_CLEAR) { if (hasOut) { MoFreeMediaType(&outType); hasOut = false; } return S_OK; }
        if (!mt || !hasIn) return DMO_E_TYPE_NOT_SET;
        if (!IsEqualGUID(mt->majortype, MEDIATYPE_Video) || !IsEqualGUID(mt->subtype, FccGuid(kDummyFcc))) return DMO_E_TYPE_NOT_ACCEPTED;
        if (fl & DMO_SET_TYPEF_TEST_ONLY) return S_OK;
        if (hasOut) MoFreeMediaType(&outType);
        MoCopyMediaType(&outType, mt); hasOut = true;
        return S_OK;
    }
    STDMETHODIMP GetInputCurrentType(DWORD idx, DMO_MEDIA_TYPE* mt) override
    {
        if (idx) return DMO_E_INVALIDSTREAMINDEX; if (!mt) return E_POINTER;
        std::lock_guard<std::mutex> lk(mx);
        if (!hasIn) return DMO_E_TYPE_NOT_SET;
        return MoCopyMediaType(mt, &inType);
    }
    STDMETHODIMP GetOutputCurrentType(DWORD idx, DMO_MEDIA_TYPE* mt) override
    {
        if (idx) return DMO_E_INVALIDSTREAMINDEX; if (!mt) return E_POINTER;
        std::lock_guard<std::mutex> lk(mx);
        if (!hasOut) return DMO_E_TYPE_NOT_SET;
        return MoCopyMediaType(mt, &outType);
    }
    STDMETHODIMP GetInputSizeInfo(DWORD idx, DWORD* sz, DWORD* look, DWORD* align) override
    {
        if (idx) return DMO_E_INVALIDSTREAMINDEX; if (!sz || !look || !align) return E_POINTER;
        std::lock_guard<std::mutex> lk(mx);
        if (!hasIn) return DMO_E_TYPE_NOT_SET;
        *sz = (DWORD)(((((size_t)w * bpp / 8) + 3) & ~(size_t)3) * h); *look = 0; *align = 1; return S_OK;
    }
    STDMETHODIMP GetOutputSizeInfo(DWORD idx, DWORD* sz, DWORD* align) override
    {
        if (idx) return DMO_E_INVALIDSTREAMINDEX; if (!sz || !align) return E_POINTER;
        std::lock_guard<std::mutex> lk(mx);
        if (!hasOut) return DMO_E_TYPE_NOT_SET;
        *sz = kDummySize; *align = 1; return S_OK;
    }
    STDMETHODIMP GetInputMaxLatency(DWORD, REFERENCE_TIME*) override { return E_NOTIMPL; }
    STDMETHODIMP SetInputMaxLatency(DWORD, REFERENCE_TIME) override { return E_NOTIMPL; }
    STDMETHODIMP Flush() override { std::lock_guard<std::mutex> lk(mx); pending = false; return S_OK; }
    STDMETHODIMP Discontinuity(DWORD idx) override { return idx ? DMO_E_INVALIDSTREAMINDEX : S_OK; }
    STDMETHODIMP AllocateStreamingResources() override { LOG("KuroEnc AllocateStreamingResources"); return S_OK; }
    STDMETHODIMP FreeStreamingResources() override
    {
        LOG("KuroEnc FreeStreamingResources");
        std::lock_guard<std::mutex> lk(mx);
        StopEncoding();
        pending = false;
        return S_OK;
    }
    STDMETHODIMP GetInputStatus(DWORD idx, DWORD* fl) override
    {
        if (idx) return DMO_E_INVALIDSTREAMINDEX; if (!fl) return E_POINTER;
        std::lock_guard<std::mutex> lk(mx);
        *fl = pending ? 0 : DMO_INPUT_STATUSF_ACCEPT_DATA; return S_OK;
    }
    STDMETHODIMP ProcessInput(DWORD idx, IMediaBuffer* buf, DWORD fl, REFERENCE_TIME t, REFERENCE_TIME d) override
    {
        if (idx) return DMO_E_INVALIDSTREAMINDEX; if (!buf) return E_POINTER;
        std::lock_guard<std::mutex> lk(mx);
        if (!hasIn || !hasOut) return DMO_E_TYPE_NOT_SET;
        if (pending) return DMO_E_NOTACCEPTING;
        BYTE* p = nullptr; DWORD len = 0;
        HRESULT hr = buf->GetBufferAndLength(&p, &len);
        if (FAILED(hr)) return hr;
        if (!mp4 && !encFailed) StartEncoding();
        if (mp4) {
            LONGLONG t100 = (LONGLONG)((double)frameNo * 1e7 * fpsD / fpsN + 0.5);
            LONGLONG t101 = (LONGLONG)((double)(frameNo + 1) * 1e7 * fpsD / fpsN + 0.5);
            if (!mp4->WriteFrame(p, len, bpp, bottomUp, t100, t101 - t100)) { LOG("KuroEnc: frame write failed, stop encoding"); StopEncoding(); encFailed = true; }
            if (frameNo < 3 || frameNo % 300 == 0) LOG("KuroEnc frame %lld (in t=%lld d=%lld fl=%lu len=%lu)", frameNo, (long long)t, (long long)d, fl, len);
        }
        ++frameNo;
        pending = true;
        pHasT = (fl & DMO_INPUT_DATA_BUFFERF_TIME) != 0; pT = t;
        pD = (fl & DMO_INPUT_DATA_BUFFERF_TIMELENGTH) ? d : atpf;
        return S_OK;
    }
    STDMETHODIMP ProcessOutput(DWORD fl, DWORD n, DMO_OUTPUT_DATA_BUFFER* ob, DWORD* status) override
    {
        if (n != 1 || !ob || !status) return E_INVALIDARG;
        std::lock_guard<std::mutex> lk(mx);
        *status = 0; ob[0].dwStatus = 0;
        if (!pending) return S_FALSE;
        if (!ob[0].pBuffer) { pending = false; return S_OK; }      // caller discards
        BYTE* p = nullptr; DWORD mx2 = 0;
        ob[0].pBuffer->GetBufferAndLength(&p, nullptr);
        ob[0].pBuffer->GetMaxLength(&mx2);
        if (mx2 < kDummySize) return E_FAIL;
        BYTE d[kDummySize] = { 'K', 'M', 'P', '4' };
        LONGLONG f = frameNo - 1; memcpy(d + 4, &f, 8);
        memcpy(p, d, kDummySize);
        ob[0].pBuffer->SetLength(kDummySize);
        ob[0].dwStatus = DMO_OUTPUT_DATA_BUFFERF_SYNCPOINT;
        if (pHasT) { ob[0].dwStatus |= DMO_OUTPUT_DATA_BUFFERF_TIME; ob[0].rtTimestamp = pT; }
        if (pD > 0) { ob[0].dwStatus |= DMO_OUTPUT_DATA_BUFFERF_TIMELENGTH; ob[0].rtTimelength = pD; }
        pending = false;
        return S_OK;
    }
    STDMETHODIMP Lock(LONG) override { return S_OK; }

private:
    void StartEncoding()
    {
        st = LoadSettings();
        aviPath = GetAviPath();
        mp4Menu = false;
        if (aviPath.empty()) {
            wchar_t desk[MAX_PATH] = L".";
            SHGetFolderPathW(nullptr, CSIDL_DESKTOPDIRECTORY, nullptr, 0, desk);
            SYSTEMTIME t; GetLocalTime(&t);
            wchar_t nm[64]; swprintf_s(nm, L"\\KuroMP4_%04d%02d%02d_%02d%02d%02d.mp4", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
            finalMp4 = std::wstring(desk) + nm;
            LOG("KuroEnc: AVI output path unknown -> %s", U8(finalMp4).c_str());
        } else if (TakeMp4Override(aviPath, finalMp4)) {
            mp4Menu = true;
            LOG("KuroEnc: MP4 menu export -> %s", U8(finalMp4).c_str());
        } else finalMp4 = ReplaceExt(aviPath, L".mp4");
        tmpMp4 = ReplaceExt(finalMp4, L".kuromp4_tmp.mp4");
        frameNo = 0;
        mp4 = new Mp4VideoWriter();
        if (!mp4->Open(tmpMp4, w, h, fpsN, fpsD, st)) {
            LOG("KuroEnc: MP4 encoder could not start");
            delete mp4; mp4 = nullptr; encFailed = true;
            MessageBoxW(nullptr, L"KuroMP4出力: MP4 エンコーダを 開始できませんでした。\nKuroMP4.log を 見てください。", L"KuroMP4", MB_OK | MB_ICONWARNING | MB_TOPMOST);
        }
    }
    void StopEncoding()
    {
        if (!mp4) { encFailed = false; return; }
        LONGLONG n = mp4->frames;
        mp4->Finalize();
        delete mp4; mp4 = nullptr;
        encFailed = false;
        if (n > 0) {
            g_postBusy++;
            std::thread(PostProcess, aviPath, tmpMp4, finalMp4, st, mp4Menu).detach();
        } else DeleteFileW(tmpMp4.c_str());
        aviPath.clear();
    }
};

// ---------------------------------------------------------------- class factory
class KuroEncFactory : public IClassFactory
{
public:
    STDMETHODIMP QueryInterface(REFIID iid, void** pp) override
    {
        if (!pp) return E_POINTER;
        if (iid == IID_IUnknown || iid == IID_IClassFactory) { *pp = this; return S_OK; }
        *pp = nullptr; return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return 2; }
    STDMETHODIMP_(ULONG) Release() override { return 1; }
    STDMETHODIMP CreateInstance(IUnknown* outer, REFIID iid, void** pp) override
    {
        if (!pp) return E_POINTER; *pp = nullptr;
        if (outer && iid != IID_IUnknown) return CLASS_E_NOAGGREGATION;
        auto o = new (std::nothrow) KuroEncDMO(outer); if (!o) return E_OUTOFMEMORY;
        IUnknown* in = o->InnerUnknown();
        HRESULT hr = in->QueryInterface(iid, pp); in->Release(); return hr;
    }
    STDMETHODIMP LockServer(BOOL) override { return S_OK; }
};
static KuroEncFactory g_factory;

extern "C" HRESULT __stdcall DllGetClassObject(REFCLSID clsid, REFIID iid, void** pp)
{
    if (!IsEqualCLSID(clsid, CLSID_KuroEnc)) return CLASS_E_CLASSNOTAVAILABLE;
    return g_factory.QueryInterface(iid, pp);
}
extern "C" HRESULT __stdcall DllCanUnloadNow() { return S_FALSE; }   // MMD plugin: stay loaded

// test helpers (used by the standalone test program, not by MMD)
extern "C" __declspec(dllexport) void KuroEnc_TestRegister() { KuroEnc_Register(); }
extern "C" __declspec(dllexport) void KuroEnc_TestSetPath(const wchar_t* avi) { KuroEnc_SetOutputPath(avi ? avi : L""); }

// ---------------------------------------------------------------- 音量の 画面 (「MP4ファイルに出力」 で 保存先を 決めた あと)
namespace {
enum { IDC_VOLTB = 3101, IDC_VOLED, IDC_VOLDB, IDC_NORM, IDC_P50, IDC_P100, IDC_P150, IDC_P200 };
struct VolDlg { HFONT font = nullptr; int vol = 100; int norm = 0; bool busy = false; };
HWND VCtl(HWND dlg, HFONT f, const wchar_t* cls, const wchar_t* text, DWORD style, int x, int y, int w, int h, int id)
{
    HWND c = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, x, y, w, h, dlg, (HMENU)(INT_PTR)id, g_self, nullptr);
    SendMessageW(c, WM_SETFONT, (WPARAM)f, TRUE);
    return c;
}
void VolShow(HWND dlg, VolDlg* st, bool fromEdit)
{
    st->busy = true;
    SendDlgItemMessageW(dlg, IDC_VOLTB, TBM_SETPOS, TRUE, st->vol);
    if (!fromEdit) SetDlgItemInt(dlg, IDC_VOLED, st->vol, FALSE);
    wchar_t db[64];
    if (st->norm) wcscpy_s(db, L"(自動)");
    else if (st->vol == 0) wcscpy_s(db, L"(無音)");
    else swprintf_s(db, L"(%+.1f dB)", 20 * log10(st->vol / 100.0));
    SetDlgItemTextW(dlg, IDC_VOLDB, db);
    BOOL en = !st->norm;
    for (int id : { IDC_VOLTB, IDC_VOLED, IDC_P50, IDC_P100, IDC_P150, IDC_P200 }) EnableWindow(GetDlgItem(dlg, id), en);
    st->busy = false;
}
INT_PTR CALLBACK VolProc(HWND dlg, UINT msg, WPARAM wp, LPARAM lp)
{
    auto st = (VolDlg*)GetWindowLongPtrW(dlg, DWLP_USER);
    switch (msg) {
    case WM_INITDIALOG: {
        st = (VolDlg*)lp; SetWindowLongPtrW(dlg, DWLP_USER, (LONG_PTR)st);
        st->busy = true;     // 部品を 作る あいだの EN_CHANGE で 音量が 100 に 戻らない ように
        INITCOMMONCONTROLSEX icc = { sizeof(icc), ICC_BAR_CLASSES }; InitCommonControlsEx(&icc);
        NONCLIENTMETRICSW ncm = { sizeof(ncm) };
        SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0);
        st->font = CreateFontIndirectW(&ncm.lfMessageFont);
        HFONT f = st->font;
        UINT dpi = GetDpiForWindow(dlg); if (!dpi) dpi = 96;
        auto S = [dpi](int v) { return MulDiv(v, (int)dpi, 96); };
        RECT rc = { 0, 0, S(440), S(214) };
        AdjustWindowRectEx(&rc, (DWORD)GetWindowLongW(dlg, GWL_STYLE), FALSE, (DWORD)GetWindowLongW(dlg, GWL_EXSTYLE));
        SetWindowPos(dlg, nullptr, 0, 0, rc.right - rc.left, rc.bottom - rc.top, SWP_NOMOVE | SWP_NOZORDER);
        VCtl(dlg, f, L"STATIC", L"書き出す 動画の 音量:", SS_LEFT, S(16), S(16), S(300), S(22), -1);
        HWND tb = VCtl(dlg, f, TRACKBAR_CLASSW, L"", TBS_HORZ | TBS_AUTOTICKS | WS_TABSTOP, S(10), S(42), S(260), S(32), IDC_VOLTB);
        SendMessageW(tb, TBM_SETRANGE, TRUE, MAKELPARAM(0, 400));
        SendMessageW(tb, TBM_SETTICFREQ, 50, 0);
        SendMessageW(tb, TBM_SETPAGESIZE, 0, 10);
        VCtl(dlg, f, L"EDIT", L"100", ES_RIGHT | ES_NUMBER | WS_BORDER | WS_TABSTOP, S(280), S(46), S(56), S(24), IDC_VOLED);
        VCtl(dlg, f, L"STATIC", L"%", SS_LEFT, S(340), S(50), S(16), S(22), -1);
        VCtl(dlg, f, L"STATIC", L"", SS_LEFT, S(358), S(50), S(80), S(22), IDC_VOLDB);
        int bx = S(16), bw = S(64), by = S(84);
        VCtl(dlg, f, L"BUTTON", L"50%", BS_PUSHBUTTON | WS_TABSTOP, bx, by, bw, S(26), IDC_P50);
        VCtl(dlg, f, L"BUTTON", L"100%", BS_PUSHBUTTON | WS_TABSTOP, bx + S(70), by, bw, S(26), IDC_P100);
        VCtl(dlg, f, L"BUTTON", L"150%", BS_PUSHBUTTON | WS_TABSTOP, bx + S(140), by, bw, S(26), IDC_P150);
        VCtl(dlg, f, L"BUTTON", L"200%", BS_PUSHBUTTON | WS_TABSTOP, bx + S(210), by, bw, S(26), IDC_P200);
        HWND nc = VCtl(dlg, f, L"BUTTON", L"音割れしない 最大の 音量に 自動で そろえる (ノーマライズ)", BS_AUTOCHECKBOX | WS_TABSTOP, S(16), S(122), S(410), S(24), IDC_NORM);
        SendMessageW(nc, BM_SETCHECK, st->norm ? BST_CHECKED : BST_UNCHECKED, 0);
        VCtl(dlg, f, L"STATIC", L"※ 100% より 大きく すると 音が 割れる ことが あります。", SS_LEFT, S(16), S(152), S(410), S(20), -1);
        VCtl(dlg, f, L"BUTTON", L"書き出す", BS_DEFPUSHBUTTON | WS_TABSTOP, S(234), S(178), S(96), S(28), IDOK);
        VCtl(dlg, f, L"BUTTON", L"キャンセル", BS_PUSHBUTTON | WS_TABSTOP, S(336), S(178), S(92), S(28), IDCANCEL);
        VolShow(dlg, st, false);
        return TRUE;
    }
    case WM_HSCROLL:
        if (st && (HWND)lp == GetDlgItem(dlg, IDC_VOLTB) && !st->busy) {
            st->vol = (int)SendDlgItemMessageW(dlg, IDC_VOLTB, TBM_GETPOS, 0, 0);
            VolShow(dlg, st, false);
        }
        return TRUE;
    case WM_COMMAND: {
        int id = LOWORD(wp), code = HIWORD(wp);
        if (!st) break;
        if (id == IDC_VOLED && code == EN_CHANGE && !st->busy) {
            BOOL ok; UINT v = GetDlgItemInt(dlg, IDC_VOLED, &ok, FALSE);
            if (ok) { st->vol = (int)std::min<UINT>(v, 400); VolShow(dlg, st, true); }
            return TRUE;
        }
        if (id == IDC_VOLED && code == EN_KILLFOCUS) { VolShow(dlg, st, false); return TRUE; }
        if (id >= IDC_P50 && id <= IDC_P200 && code == BN_CLICKED) {
            static const int pv[] = { 50, 100, 150, 200 };
            st->vol = pv[id - IDC_P50]; VolShow(dlg, st, false); return TRUE;
        }
        if (id == IDC_NORM && code == BN_CLICKED) {
            st->norm = SendDlgItemMessageW(dlg, IDC_NORM, BM_GETCHECK, 0, 0) == BST_CHECKED;
            VolShow(dlg, st, false); return TRUE;
        }
        if (id == IDOK || id == IDCANCEL) { EndDialog(dlg, id); return TRUE; }
        break;
    }
    case WM_DESTROY:
        if (st && st->font) { DeleteObject(st->font); st->font = nullptr; }
        break;
    }
    return FALSE;
}
}

// true = 書き出す (選んだ 音量は KuroMP4.ini に 保存して、この あとの 書き出しに 使う)、false = キャンセル
bool KuroEnc_AskVolume(HWND owner)
{
    Settings cur = LoadSettings();
    VolDlg st; st.vol = cur.audioVolume; st.norm = cur.audioNormalize;
    LOG("volume dialog open: ini vol %d norm %d", cur.audioVolume, cur.audioNormalize);
    std::vector<WORD> t(64, 0);
    auto dt = (DLGTEMPLATE*)t.data();
    dt->style = WS_POPUP | WS_CAPTION | WS_SYSMENU | DS_MODALFRAME | DS_CENTER;
    dt->cx = 200; dt->cy = 100;
    WORD* p = (WORD*)(dt + 1);
    *p++ = 0; *p++ = 0;
    const wchar_t* title = L"MP4の 音量 (KuroMP4)";
    for (const wchar_t* c = title; *c; ++c) *p++ = *c;
    *p++ = 0;
    INT_PTR r = DialogBoxIndirectParamW(g_self, dt, owner, VolProc, (LPARAM)&st);
    if (r != IDOK) { LOG("volume dialog: cancel (%lld)", (long long)r); return false; }
    std::wstring ini = DllDir() + L"\\KuroMP4.ini";
    WritePrivateProfileStringW(L"Output", L"AudioVolume", std::to_wstring(st.vol).c_str(), ini.c_str());
    WritePrivateProfileStringW(L"Output", L"AudioNormalize", st.norm ? L"1" : L"0", ini.c_str());
    LOG("volume dialog: %d%% normalize %d", st.vol, st.norm);
    return true;
}
