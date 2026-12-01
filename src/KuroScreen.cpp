// KuroScreen — 動画スクリーン: アクセサリ (.x) の テクスチャに MP4 などを 使えるようにする (くろ作 2026-12-01)
//
//  しくみ
//   * MikuMikuDance.exe の D3DXCreateTextureFromFileExW/ExA を IAT で 横取りする。
//     テクスチャ名が .mp4/.m4v/.mov/.mkv/.webm/.wmv なら、動画と 同じ 大きさの テクスチャを 作って 返す。
//   * 毎フレーム (BeginScene) に MMD の 今の 時間 (ExpGetFrameTime) から 動画の コマを 決めて、テクスチャに 書く。
//   * 設定 (開始フレーム・透過・くり返し) は 動画ごとの "<動画名>.screen.ini"。
//   * メニュー 「動画スクリーンを作る」: 動画を 選ぶ → 縦横比が 同じ 板の "<動画名>.screen.x" を 書いて MMD に 読ませる。

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <commdlg.h>
#include <commctrl.h>
#include <shlwapi.h>
#include <d3d9.h>
#include <cstdio>
#include <cmath>
#include <map>
#include "Movie.h"

#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "shlwapi.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")

void* HookIAT(const char* dll, const char* fn, void* nf);
bool IsMovieExt(const std::wstring& s);
void EnsureMF();
extern bool g_mfReady;

// d3dx9 の 型 (ヘッダーなしで 使う ぶんだけ)
struct KX_IMAGE_INFO { UINT Width, Height, Depth, MipLevels; D3DFORMAT Format; D3DRESOURCETYPE ResourceType; int ImageFileFormat; };
using PFN_TexExW = HRESULT (WINAPI*)(IDirect3DDevice9*, LPCWSTR, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL, DWORD, DWORD, D3DCOLOR, KX_IMAGE_INFO*, PALETTEENTRY*, IDirect3DTexture9**);
using PFN_TexExA = HRESULT (WINAPI*)(IDirect3DDevice9*, LPCSTR, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL, DWORD, DWORD, D3DCOLOR, KX_IMAGE_INFO*, PALETTEENTRY*, IDirect3DTexture9**);
using PFN_TexMemEx = HRESULT (WINAPI*)(IDirect3DDevice9*, LPCVOID, UINT, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL, DWORD, DWORD, D3DCOLOR, KX_IMAGE_INFO*, PALETTEENTRY*, IDirect3DTexture9**);
using PFN_GetFrameTime = float (*)();
static PFN_TexExW o_TexExW;
static PFN_TexExA o_TexExA;
static PFN_TexMemEx o_TexMemEx;
static PFN_GetFrameTime g_getFrameTime;

// ---------------------------------------------------------------- 設定
enum { KEY_NONE = 0, KEY_GREEN = 1, KEY_BLACK = 2 };
struct ScreenCfg { LONG startFrame = 0; int key = KEY_NONE; bool loop = false; };

static std::wstring Lower(std::wstring s) { for (auto& c : s) c = (wchar_t)towlower(c); return s; }
static std::wstring BasePath(const std::wstring& movie)       // "C:\a\b.mp4" -> "C:\a\b"
{
    size_t dot = movie.find_last_of(L'.'), sl = movie.find_last_of(L"\\/");
    if (dot == std::wstring::npos || (sl != std::wstring::npos && dot < sl)) return movie;
    return movie.substr(0, dot);
}
static std::wstring IniPath(const std::wstring& movie) { return BasePath(movie) + L".screen.ini"; }
static std::wstring FileName(const std::wstring& p) { size_t sl = p.find_last_of(L"\\/"); return sl == std::wstring::npos ? p : p.substr(sl + 1); }

static ScreenCfg LoadCfg(const std::wstring& movie)
{
    ScreenCfg c;
    std::wstring ini = IniPath(movie);
    if (GetFileAttributesW(ini.c_str()) == INVALID_FILE_ATTRIBUTES) return c;
    c.startFrame = (LONG)GetPrivateProfileIntW(L"Screen", L"StartFrame", 0, ini.c_str());
    c.key = (int)GetPrivateProfileIntW(L"Screen", L"Key", 0, ini.c_str());
    if (c.key < 0 || c.key > 2) c.key = 0;
    c.loop = GetPrivateProfileIntW(L"Screen", L"Loop", 0, ini.c_str()) != 0;
    return c;
}
static void SaveCfg(const std::wstring& movie, const ScreenCfg& c)
{
    std::wstring ini = IniPath(movie);
    if (GetFileAttributesW(ini.c_str()) == INVALID_FILE_ATTRIBUTES) {
        // UTF-16 (BOM つき) で 作っておくと、日本語の コメントも そのまま 読める
        const wchar_t* head =
            L"\xFEFF; KuroMP4 動画スクリーンの 設定 (MMD の 「KuroMP4」→「動画スクリーンの設定」 でも 変えられます)\r\n"
            L"; StartFrame = 動画が 始まる MMD の フレーム\r\n"
            L"; Key        = 透過  0:なし  1:グリーンバック(緑を抜く)  2:黒を抜く\r\n"
            L"; Loop       = 1 で くり返し再生\r\n"
            L"[Screen]\r\n";
        FILE* f = nullptr;
        if (_wfopen_s(&f, ini.c_str(), L"wb") == 0 && f) { fwrite(head, sizeof(wchar_t), wcslen(head), f); fclose(f); }
    }
    WritePrivateProfileStringW(L"Screen", L"StartFrame", std::to_wstring(c.startFrame).c_str(), ini.c_str());
    WritePrivateProfileStringW(L"Screen", L"Key", std::to_wstring(c.key).c_str(), ini.c_str());
    WritePrivateProfileStringW(L"Screen", L"Loop", c.loop ? L"1" : L"0", ini.c_str());
}

// ---------------------------------------------------------------- スクリーン
struct Screen
{
    std::wstring path;
    Movie* mv = nullptr;
    IDirect3DTexture9* tex = nullptr;      // こちらも 1つ 参照を 持つ (MMD が 手放したら 消す)
    LONG shownIdx = -2;                     // テクスチャに 入っている コマ (-2 = まだ)
    int shownKey = -1;
    bool usedCur = false, usedPrev = true;  // このフレーム / 前のフレームで 描画に 使われたか (消された アクセサリは 止める)
};
static std::recursive_mutex g_scrMx;
static std::vector<Screen*> g_screens;
static volatile LONG g_screenCount = 0;
static std::map<std::wstring, ScreenCfg> g_cfg;   // key = 小文字の 動画パス

static ScreenCfg& CfgOf(const std::wstring& movie)
{
    std::wstring k = Lower(movie);
    auto it = g_cfg.find(k);
    if (it == g_cfg.end()) it = g_cfg.emplace(k, LoadCfg(movie)).first;
    return it->second;
}

static float FrameTime()
{
    float t = g_getFrameTime ? g_getFrameTime() : 0.f;
    if (!(t >= 0.f) || t > 1e7f) t = 0.f;
    return t;
}
static LONG TargetIdx(Screen* s, const ScreenCfg& c, float t)
{
    double sec = (double)t - c.startFrame / 30.0;          // MMD は 30fps
    if (sec < 0) sec = 0;
    LONG i = s->mv->IdxOf((LONGLONG)(sec * 1e7 + 0.5));
    if (c.loop) {
        LONG len = s->mv->endIdx >= 0 ? s->mv->endIdx + 1 : s->mv->frames;
        if (len > 0) i %= len;
    }
    return i;
}

static inline BYTE Ramp(int v, int lo, int hi)            // v<=lo → 0, v>=hi → 255
{
    if (v <= lo) return 0;
    if (v >= hi) return 255;
    return (BYTE)((v - lo) * 255 / (hi - lo));
}
static void Upload(Screen* s, int key)
{
    Movie* mv = s->mv;
    D3DLOCKED_RECT lr;
    HRESULT hr = s->tex->LockRect(0, &lr, nullptr, 0);
    if (FAILED(hr)) { LOG("screen: LockRect failed %08X", hr); return; }
    for (UINT32 y = 0; y < mv->h; ++y) {
        const BYTE* src = &mv->cur[(size_t)y * mv->w * 4];
        BYTE* d = (BYTE*)lr.pBits + (size_t)y * lr.Pitch;
        if (key == KEY_NONE) {
            memcpy(d, src, (size_t)mv->w * 4);
            for (UINT32 x = 0; x < mv->w; ++x) d[x * 4 + 3] = 255;
        } else if (key == KEY_GREEN) {
            for (UINT32 x = 0; x < mv->w; ++x) {
                int b = src[x * 4], g = src[x * 4 + 1], r = src[x * 4 + 2];
                int m = std::max(r, b), diff = g - m;
                BYTE a = (BYTE)(255 - Ramp(diff, 24, 72));
                if (diff > 0) g = m;                        // 緑の かぶりを 取る
                d[x * 4] = (BYTE)b; d[x * 4 + 1] = (BYTE)g; d[x * 4 + 2] = (BYTE)r; d[x * 4 + 3] = a;
            }
        } else {
            for (UINT32 x = 0; x < mv->w; ++x) {
                int b = src[x * 4], g = src[x * 4 + 1], r = src[x * 4 + 2];
                d[x * 4] = (BYTE)b; d[x * 4 + 1] = (BYTE)g; d[x * 4 + 2] = (BYTE)r;
                d[x * 4 + 3] = Ramp(std::max(r, std::max(g, b)), 12, 48);
            }
        }
    }
    s->tex->UnlockRect(0);
}
// 1枚の スクリーンを 今の 時間に 合わせる
static void Refresh(Screen* s, float t, bool force)
{
    const ScreenCfg& c = CfgOf(s->path);
    LONG idx = TargetIdx(s, c, t);
    if (!force && idx == s->shownIdx && c.key == s->shownKey) return;
    std::lock_guard<std::mutex> lk(s->mv->mx);
    DWORD t0 = GetTickCount();
    s->mv->Seek(idx);
    Upload(s, c.key);
    DWORD dt = GetTickCount() - t0;
    if (dt > 300) LOG("screen: frame %ld took %lu ms", idx, dt);
    s->shownIdx = idx; s->shownKey = c.key;
}

void KuroScreen_Update()
{
    std::lock_guard<std::recursive_mutex> lk(g_scrMx);
    if (g_screens.empty()) return;
    float t = FrameTime();
    for (size_t i = 0; i < g_screens.size();) {
        Screen* s = g_screens[i];
        s->tex->AddRef();
        if (s->tex->Release() <= 1) {                       // MMD が もう 使っていない
            LOG("screen: released %s", U8(s->path).c_str());
            s->tex->Release(); delete s->mv; delete s;
            g_screens.erase(g_screens.begin() + i);
            g_screenCount = (LONG)g_screens.size();
            continue;
        }
        if (s->usedPrev || s->usedCur) Refresh(s, t, false);
        ++i;
    }
}
// 描画で テクスチャが 使われた (MMDPlugin の SetTexture)
void KuroScreen_OnSetTexture(IDirect3DBaseTexture9* tex)
{
    if (!tex || g_screenCount == 0) return;
    std::lock_guard<std::recursive_mutex> lk(g_scrMx);
    for (auto s : g_screens) if ((IDirect3DBaseTexture9*)s->tex == tex) s->usedCur = true;
}
// 1フレーム 描き終わった (Present)
void KuroScreen_OnPresent()
{
    if (g_screenCount == 0) return;
    std::lock_guard<std::recursive_mutex> lk(g_scrMx);
    for (auto s : g_screens) { s->usedPrev = s->usedCur; s->usedCur = false; }
}

static HRESULT MakeScreenTex(IDirect3DDevice9* dev, const std::wstring& path, KX_IMAGE_INFO* info, IDirect3DTexture9** out)
{
    if (!dev || !out) return D3DERR_INVALIDCALL;
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) { LOG("screen: not found %s", U8(path).c_str()); return D3DERR_NOTFOUND; }
    EnsureMF();
    auto mv = new Movie();
    if (!g_mfReady || !mv->Open(path)) { delete mv; LOG("screen: open failed"); return D3DERR_INVALIDCALL; }
    IDirect3DTexture9* tex = nullptr;
    // いつも MANAGED (DEFAULT だと デバイスの Reset の じゃまになる)
    HRESULT hr = dev->CreateTexture(mv->w, mv->h, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &tex, nullptr);
    if (FAILED(hr)) { delete mv; LOG("screen: CreateTexture %ux%u failed %08X", mv->w, mv->h, hr); return hr; }
    if (info) {
        info->Width = mv->w; info->Height = mv->h; info->Depth = 1; info->MipLevels = 1;
        info->Format = D3DFMT_A8R8G8B8; info->ResourceType = D3DRTYPE_TEXTURE; info->ImageFileFormat = 0; // BMP
    }
    auto s = new Screen(); s->path = path; s->mv = mv; s->tex = tex;
    tex->AddRef();                                           // MMD の ぶん
    {
        std::lock_guard<std::recursive_mutex> lk(g_scrMx);
        CfgOf(path);
        g_screens.push_back(s);
        g_screenCount = (LONG)g_screens.size();
        Refresh(s, FrameTime(), true);
    }
    LOG("screen: texture %ux%u for %s", mv->w, mv->h, U8(path).c_str());
    *out = tex;
    return D3D_OK;
}

static int g_texLog = 0;
static HRESULT WINAPI h_TexExW(IDirect3DDevice9* dev, LPCWSTR file, UINT w, UINT h, UINT mip, DWORD usage, D3DFORMAT fmt, D3DPOOL pool,
                               DWORD filt, DWORD mfilt, D3DCOLOR ck, KX_IMAGE_INFO* info, PALETTEENTRY* pal, IDirect3DTexture9** tex)
{
    if (g_texLog < 30) { ++g_texLog; LOG("TexFromFileExW %s (pool %d)", file ? U8(file).c_str() : "(null)", (int)pool); }
    if (file && IsMovieExt(file)) {
        HRESULT hr = MakeScreenTex(dev, file, info, tex);
        if (SUCCEEDED(hr)) return hr;
    }
    return o_TexExW(dev, file, w, h, mip, usage, fmt, pool, filt, mfilt, ck, info, pal, tex);
}
static HRESULT WINAPI h_TexExA(IDirect3DDevice9* dev, LPCSTR file, UINT w, UINT h, UINT mip, DWORD usage, D3DFORMAT fmt, D3DPOOL pool,
                               DWORD filt, DWORD mfilt, D3DCOLOR ck, KX_IMAGE_INFO* info, PALETTEENTRY* pal, IDirect3DTexture9** tex)
{
    std::wstring wf;
    if (file) {
        int n = MultiByteToWideChar(CP_ACP, 0, file, -1, nullptr, 0);
        if (n > 0) { wf.assign(n, 0); MultiByteToWideChar(CP_ACP, 0, file, -1, &wf[0], n); wf.resize(n - 1); }
    }
    if (g_texLog < 30) { ++g_texLog; LOG("TexFromFileExA %s (pool %d)", U8(wf).c_str(), (int)pool); }
    if (!wf.empty() && IsMovieExt(wf)) {
        HRESULT hr = MakeScreenTex(dev, wf, info, tex);
        if (SUCCEEDED(hr)) return hr;
    }
    return o_TexExA(dev, file, w, h, mip, usage, fmt, pool, filt, mfilt, ck, info, pal, tex);
}
static int g_memLog = 0;
static HRESULT WINAPI h_TexMemEx(IDirect3DDevice9* dev, LPCVOID data, UINT size, UINT w, UINT h, UINT mip, DWORD usage, D3DFORMAT fmt, D3DPOOL pool,
                                 DWORD filt, DWORD mfilt, D3DCOLOR ck, KX_IMAGE_INFO* info, PALETTEENTRY* pal, IDirect3DTexture9** tex)
{
    if (g_memLog < 10) { ++g_memLog; LOG("TexFromFileInMemoryEx size %u (pool %d)", size, (int)pool); }
    return o_TexMemEx(dev, data, size, w, h, mip, usage, fmt, pool, filt, mfilt, ck, info, pal, tex);
}

void KuroScreen_InstallHooks()
{
    o_TexExW = (PFN_TexExW)HookIAT("d3dx9_43.dll", "D3DXCreateTextureFromFileExW", (void*)h_TexExW);
    o_TexExA = (PFN_TexExA)HookIAT("d3dx9_43.dll", "D3DXCreateTextureFromFileExA", (void*)h_TexExA);
    o_TexMemEx = (PFN_TexMemEx)HookIAT("d3dx9_43.dll", "D3DXCreateTextureFromFileInMemoryEx", (void*)h_TexMemEx);
    g_getFrameTime = (PFN_GetFrameTime)GetProcAddress(GetModuleHandleW(nullptr), "ExpGetFrameTime");
    LOG("screen: ExpGetFrameTime %p", (void*)g_getFrameTime);
}

// ---------------------------------------------------------------- 「動画スクリーンを作る」
static bool WriteScreenX(const std::wstring& xPath, const std::string& texName, double aspect)
{
    // MMD は アクセサリの .x を 10倍で 表示する → 1.5 = MMD の 15 (モデルより 少し 小さめ)。下の はしが 床 (y=0)
    const double H = 1.5, W = H * aspect / 2.0;
    char v[64]; std::string vs;
    auto vert = [&](double x, double y) { snprintf(v, sizeof(v), " %.6f;%.6f;0.000000;", x, y); return std::string(v); };
    std::string quad = vert(-W, H) + ",\r\n" + vert(W, H) + ",\r\n" + vert(W, 0) + ",\r\n" + vert(-W, 0);
    std::string x =
        "xof 0302txt 0064\r\n\r\n"
        "Mesh {\r\n"
        " 8;\r\n" + quad + ",\r\n" + quad + ";\r\n"
        " 4;\r\n"
        " 3;0,1,2;,\r\n 3;0,2,3;,\r\n 3;4,6,5;,\r\n 3;4,7,6;;\r\n"
        " MeshMaterialList {\r\n"
        "  1;\r\n  4;\r\n  0,0,0,0;;\r\n"
        "  Material {\r\n"
        "   1.000000;1.000000;1.000000;1.000000;;\r\n"
        "   5.000000;\r\n"
        "   0.000000;0.000000;0.000000;;\r\n"
        "   1.000000;1.000000;1.000000;;\r\n"
        "   TextureFilename {\r\n"
        "    \"" + texName + "\";\r\n"
        "   }\r\n"
        "  }\r\n"
        " }\r\n"
        " MeshNormals {\r\n"
        "  2;\r\n  0.000000;0.000000;-1.000000;,\r\n  0.000000;0.000000;1.000000;;\r\n"
        "  4;\r\n  3;0,0,0;,\r\n  3;0,0,0;,\r\n  3;1,1,1;,\r\n  3;1,1,1;;\r\n"
        " }\r\n"
        " MeshTextureCoords {\r\n"
        "  8;\r\n"
        "  0.000000;0.000000;,\r\n  1.000000;0.000000;,\r\n  1.000000;1.000000;,\r\n  0.000000;1.000000;,\r\n"
        "  0.000000;0.000000;,\r\n  1.000000;0.000000;,\r\n  1.000000;1.000000;,\r\n  0.000000;1.000000;;\r\n"
        " }\r\n"
        "}\r\n";
    FILE* f = nullptr;
    if (_wfopen_s(&f, xPath.c_str(), L"wb") != 0 || !f) return false;
    fwrite(x.data(), 1, x.size(), f); fclose(f);
    return true;
}
static void DropFile(HWND mmd, const std::wstring& path)
{
    size_t bytes = sizeof(DROPFILES) + (path.size() + 2) * sizeof(wchar_t);
    HGLOBAL g = GlobalAlloc(GHND, bytes);
    if (!g) return;
    auto df = (DROPFILES*)GlobalLock(g);
    df->pFiles = sizeof(DROPFILES); df->fWide = TRUE;
    memcpy((BYTE*)df + sizeof(DROPFILES), path.c_str(), path.size() * sizeof(wchar_t));
    GlobalUnlock(g);
    if (!PostMessageW(mmd, WM_DROPFILES, (WPARAM)g, 0)) GlobalFree(g);
}

void KuroScreen_Create(HWND mmd)
{
    wchar_t file[MAX_PATH * 2] = {};
    OPENFILENAMEW ofn = { sizeof(ofn) };
    ofn.hwndOwner = mmd;
    ofn.lpstrFilter = L"動画 (*.mp4;*.m4v;*.mov;*.mkv;*.webm;*.wmv)\0*.mp4;*.m4v;*.mov;*.mkv;*.webm;*.wmv\0すべてのファイル (*.*)\0*.*\0";
    ofn.lpstrFile = file; ofn.nMaxFile = MAX_PATH * 2;
    ofn.lpstrTitle = L"動画スクリーンにする 動画を 選んでください (KuroMP4)";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&ofn)) return;
    std::wstring movie = file;
    if (!IsMovieExt(movie)) { MessageBoxW(mmd, L"mp4 / m4v / mov / mkv / webm / wmv の 動画を 選んでください。", L"KuroMP4", MB_ICONWARNING); return; }

    // テクスチャ名は .x の 中に Shift-JIS で 書く → 書けない 文字が あると 読めない
    std::wstring name = FileName(movie);
    BOOL lossy = FALSE;
    int n = WideCharToMultiByte(932, WC_NO_BEST_FIT_CHARS, name.c_str(), -1, nullptr, 0, nullptr, &lossy);
    std::string sj(n > 0 ? n : 1, 0);
    WideCharToMultiByte(932, WC_NO_BEST_FIT_CHARS, name.c_str(), -1, &sj[0], n, nullptr, &lossy);
    sj.resize(n > 0 ? n - 1 : 0);
    if (lossy || n <= 0 || sj.find('"') != std::string::npos) {
        MessageBoxW(mmd, L"動画の ファイル名に MMD で 使えない 文字が 入っています。\n名前を 変えてから もう一度 ためしてください。", L"KuroMP4", MB_ICONWARNING);
        return;
    }
    EnsureMF();
    double aspect = 16.0 / 9.0;
    {
        Movie probe;
        if (!g_mfReady || !probe.Open(movie)) { MessageBoxW(mmd, L"この 動画は 開けませんでした。", L"KuroMP4", MB_ICONWARNING); return; }
        aspect = (double)probe.w / probe.h;
    }
    std::wstring xPath = BasePath(movie) + L".screen.x";
    if (!WriteScreenX(xPath, sj, aspect)) { MessageBoxW(mmd, L"スクリーンの .x を 書けませんでした (フォルダーに 書きこめない?)。", L"KuroMP4", MB_ICONWARNING); return; }
    if (GetFileAttributesW(IniPath(movie).c_str()) == INVALID_FILE_ATTRIBUTES) SaveCfg(movie, ScreenCfg());
    LOG("screen: wrote %s (aspect %.4f), loading", U8(xPath).c_str(), aspect);
    DropFile(mmd, xPath);
}

// ---------------------------------------------------------------- 「動画スクリーンの設定」
enum { IDC_SCR = 1001, IDC_START, IDC_KEY, IDC_LOOP };
struct DlgState { std::vector<std::wstring> movies; std::map<std::wstring, ScreenCfg> backup; HFONT font = nullptr; HWND mmd = nullptr; bool loading = false; };

static void RedrawMmd(HWND mmd)
{
    std::lock_guard<std::recursive_mutex> lk(g_scrMx);
    float t = FrameTime();
    for (auto s : g_screens) Refresh(s, t, true);
    if (mmd) InvalidateRect(mmd, nullptr, FALSE);
}
static void LoadToDlg(HWND dlg, DlgState* st)
{
    int i = (int)SendDlgItemMessageW(dlg, IDC_SCR, CB_GETCURSEL, 0, 0);
    if (i < 0 || i >= (int)st->movies.size()) return;
    st->loading = true;
    ScreenCfg c;
    { std::lock_guard<std::recursive_mutex> lk(g_scrMx); c = CfgOf(st->movies[i]); }
    SetDlgItemInt(dlg, IDC_START, (UINT)c.startFrame, TRUE);
    SendDlgItemMessageW(dlg, IDC_KEY, CB_SETCURSEL, c.key, 0);
    CheckDlgButton(dlg, IDC_LOOP, c.loop ? BST_CHECKED : BST_UNCHECKED);
    st->loading = false;
}
static void ApplyFromDlg(HWND dlg, DlgState* st)
{
    if (st->loading) return;
    int i = (int)SendDlgItemMessageW(dlg, IDC_SCR, CB_GETCURSEL, 0, 0);
    if (i < 0 || i >= (int)st->movies.size()) return;
    BOOL ok = FALSE;
    int sf = (int)GetDlgItemInt(dlg, IDC_START, &ok, TRUE);
    {
        std::lock_guard<std::recursive_mutex> lk(g_scrMx);
        ScreenCfg& c = CfgOf(st->movies[i]);
        if (ok) c.startFrame = sf;
        int k = (int)SendDlgItemMessageW(dlg, IDC_KEY, CB_GETCURSEL, 0, 0);
        if (k >= 0 && k <= 2) c.key = k;
        c.loop = IsDlgButtonChecked(dlg, IDC_LOOP) == BST_CHECKED;
    }
    RedrawMmd(st->mmd);
}
static HWND Ctl(HWND dlg, DlgState* st, const wchar_t* cls, const wchar_t* text, DWORD style, int x, int y, int w, int h, int id)
{
    HWND c = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, x, y, w, h, dlg, (HMENU)(INT_PTR)id, GetModuleHandleW(nullptr), nullptr);
    SendMessageW(c, WM_SETFONT, (WPARAM)st->font, TRUE);
    return c;
}
static INT_PTR CALLBACK SettingsProc(HWND dlg, UINT msg, WPARAM wp, LPARAM lp)
{
    auto st = (DlgState*)GetWindowLongPtrW(dlg, DWLP_USER);
    switch (msg) {
    case WM_INITDIALOG: {
        st = (DlgState*)lp; SetWindowLongPtrW(dlg, DWLP_USER, (LONG_PTR)st);
        NONCLIENTMETRICSW ncm = { sizeof(ncm) };
        SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0);
        st->font = CreateFontIndirectW(&ncm.lfMessageFont);
        UINT dpi = GetDpiForWindow(dlg); if (!dpi) dpi = 96;
        auto S = [dpi](int v) { return MulDiv(v, (int)dpi, 96); };
        RECT rc = { 0, 0, S(420), S(236) };
        AdjustWindowRectEx(&rc, (DWORD)GetWindowLongW(dlg, GWL_STYLE), FALSE, (DWORD)GetWindowLongW(dlg, GWL_EXSTYLE));
        SetWindowPos(dlg, nullptr, 0, 0, rc.right - rc.left, rc.bottom - rc.top, SWP_NOMOVE | SWP_NOZORDER);
        int lx = S(16), cx = S(116), cw = S(286), rh = S(24);
        Ctl(dlg, st, L"STATIC", L"スクリーン:", SS_LEFT, lx, S(20), S(96), rh, -1);
        HWND cb = Ctl(dlg, st, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP | WS_VSCROLL, cx, S(16), cw, S(200), IDC_SCR);
        for (auto& m : st->movies) SendMessageW(cb, CB_ADDSTRING, 0, (LPARAM)FileName(m).c_str());
        SendMessageW(cb, CB_SETCURSEL, 0, 0);
        Ctl(dlg, st, L"STATIC", L"開始フレーム:", SS_LEFT, lx, S(58), S(96), rh, -1);
        Ctl(dlg, st, L"EDIT", L"0", ES_LEFT | WS_BORDER | WS_TABSTOP, cx, S(54), S(90), rh, IDC_START);
        Ctl(dlg, st, L"STATIC", L"(この フレームで 動画の 1コマ目)", SS_LEFT, cx + S(98), S(58), S(200), rh, -1);
        Ctl(dlg, st, L"STATIC", L"透過:", SS_LEFT, lx, S(96), S(96), rh, -1);
        HWND kc = Ctl(dlg, st, L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_TABSTOP, cx, S(92), cw, S(120), IDC_KEY);
        SendMessageW(kc, CB_ADDSTRING, 0, (LPARAM)L"なし");
        SendMessageW(kc, CB_ADDSTRING, 0, (LPARAM)L"グリーンバック (緑を抜く)");
        SendMessageW(kc, CB_ADDSTRING, 0, (LPARAM)L"黒を抜く (光の エフェクト向け)");
        Ctl(dlg, st, L"BUTTON", L"くり返し再生", BS_AUTOCHECKBOX | WS_TABSTOP, cx, S(128), S(200), rh, IDC_LOOP);
        Ctl(dlg, st, L"STATIC", L"※ 全体の 透明度は アクセサリの Tr で 変えられます。", SS_LEFT, lx, S(160), S(390), rh, -1);
        Ctl(dlg, st, L"BUTTON", L"OK", BS_DEFPUSHBUTTON | WS_TABSTOP, S(214), S(194), S(92), S(28), IDOK);
        Ctl(dlg, st, L"BUTTON", L"キャンセル", BS_PUSHBUTTON | WS_TABSTOP, S(312), S(194), S(92), S(28), IDCANCEL);
        LoadToDlg(dlg, st);
        return TRUE;
    }
    case WM_COMMAND: {
        int id = LOWORD(wp), code = HIWORD(wp);
        if (id == IDC_SCR && code == CBN_SELCHANGE) { LoadToDlg(dlg, st); return TRUE; }
        if ((id == IDC_START && code == EN_CHANGE) || (id == IDC_KEY && code == CBN_SELCHANGE) || (id == IDC_LOOP && code == BN_CLICKED)) {
            ApplyFromDlg(dlg, st); return TRUE;
        }
        if (id == IDOK) {
            ApplyFromDlg(dlg, st);
            std::lock_guard<std::recursive_mutex> lk(g_scrMx);
            for (auto& m : st->movies) SaveCfg(m, CfgOf(m));
            EndDialog(dlg, IDOK); return TRUE;
        }
        if (id == IDCANCEL) {
            { std::lock_guard<std::recursive_mutex> lk(g_scrMx); for (auto& b : st->backup) g_cfg[b.first] = b.second; }
            RedrawMmd(st->mmd);
            EndDialog(dlg, IDCANCEL); return TRUE;
        }
        break;
    }
    case WM_DESTROY:
        if (st && st->font) { DeleteObject(st->font); st->font = nullptr; }
        break;
    }
    return FALSE;
}

void KuroScreen_Settings(HWND mmd)
{
    DlgState st; st.mmd = mmd;
    {
        std::lock_guard<std::recursive_mutex> lk(g_scrMx);
        bool anyUsed = false;
        for (auto s : g_screens) if (s->usedPrev || s->usedCur) anyUsed = true;
        for (auto s : g_screens) {
            if (anyUsed && !(s->usedPrev || s->usedCur)) continue;      // 消された アクセサリの ぶんは 出さない
            bool dup = false;
            for (auto& m : st.movies) if (_wcsicmp(m.c_str(), s->path.c_str()) == 0) dup = true;
            if (!dup) st.movies.push_back(s->path);
        }
        for (auto& m : st.movies) st.backup[Lower(m)] = CfgOf(m);
    }
    if (st.movies.empty()) {
        MessageBoxW(mmd, L"動画スクリーンが まだ ありません。\n先に 「KuroMP4」→「動画スクリーンを作る」 で 作ってください。", L"KuroMP4", MB_ICONINFORMATION);
        return;
    }
    // ひな形 (中身の 部品は WM_INITDIALOG で 作る)
    std::vector<WORD> t(64, 0);
    auto dt = (DLGTEMPLATE*)t.data();
    dt->style = WS_POPUP | WS_CAPTION | WS_SYSMENU | DS_MODALFRAME | DS_CENTER;
    dt->cdit = 0; dt->cx = 200; dt->cy = 100;
    WORD* p = (WORD*)(dt + 1);
    *p++ = 0; *p++ = 0;                                       // menu, class
    const wchar_t* title = L"動画スクリーンの設定 (KuroMP4)";
    for (const wchar_t* c = title; *c; ++c) *p++ = *c;
    *p++ = 0;
    DialogBoxIndirectParamW(GetModuleHandleW(nullptr), dt, mmd, SettingsProc, (LPARAM)&st);
}
