// GameOverlay: controller-driven in-game menu. No injection, no runtime.
#define NOMINMAX
#define _WIN32_WINNT 0x0A00
#include <windows.h>
#include <windowsx.h>
#include <xinput.h>
#include <d2d1.h>
#include <dwrite.h>
#include <dwmapi.h>
#include <mmdeviceapi.h>
#include <endpointvolume.h>
#include <shellapi.h>
#include <algorithm>
#include <map>
#include <string>
#include <thread>
#include <vector>

using std::wstring;

// ---------- minimal JSON (objects, arrays, strings, bare words) ----------
struct Json {
    std::string s;                       // string or bare word (true, 12)
    std::vector<Json> a;
    std::map<std::string, Json> o;
    const Json& operator[](const char* k) const {
        static const Json none;
        auto i = o.find(k);
        return i == o.end() ? none : i->second;
    }
};
static void skipWs(const char*& p) { while (*p && strchr(" \t\r\n,:", *p)) p++; }
static std::string parseStr(const char*& p) {
    std::string r;
    for (p++; *p && *p != '"'; p++) {
        if (*p == '\\' && p[1]) p++;     // handles \\ \" \/ only
        r += *p;
    }
    if (*p) p++;
    return r;
}
static Json parse(const char*& p, int depth = 0) {
    Json j;
    skipWs(p);
    if (depth > 8) return j;
    if (*p == '{') {
        p++; skipWs(p);
        while (*p == '"') { std::string k = parseStr(p); j.o[k] = parse(p, depth + 1); skipWs(p); }
        if (*p == '}') p++;
    } else if (*p == '[') {
        p++; skipWs(p);
        while (*p && *p != ']') {
            const char* before = p;
            j.a.push_back(parse(p, depth + 1)); skipWs(p);
            if (p == before) break;
        }
        if (*p == ']') p++;
    } else if (*p == '"') {
        j.s = parseStr(p);
    } else {
        while (*p && !strchr(" \t\r\n,:]}", *p)) j.s += *p++;
    }
    return j;
}
static Json parseJson(const std::string& text) {
    const char* p = text.c_str();
    if (text.rfind("\xEF\xBB\xBF", 0) == 0) p += 3;
    return parse(p);
}
static wstring wide(const std::string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    wstring w(n, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
    return w;
}

// ---------- menu model ----------
enum Kind { RESUME, VOLUME, EXITGAME, FORCEQUIT, TOGGLE, BUTTON, QUIT };
struct Item { Kind kind; wstring label; std::string id; int addon = -1; bool on = false; };
struct Addon { wstring dir, run, name, status; };

static const UINT WM_ADDON = WM_APP + 1;
struct Reply { int generation, addon; std::string out; };

static HINSTANCE inst;
static HWND host, panel, game;
static DWORD gamePid;
static wstring gameExe, message;
static std::vector<Item> items;
static std::vector<Addon> addons;
static int sel, generation;
static bool confirmExit;
static float scale = 1;
static ID2D1Factory* d2d;
static IDWriteFactory* dw;
static ID2D1HwndRenderTarget* rt;
static ID2D1Bitmap* backdrop;
static HANDLE frozen;                    // suspended game process
static bool leaving;                     // close once all buttons are released
static int busy;                         // addon calls still running
static int pxW, pxH;
static bool animate = true;
static HWND back;                        // full-screen blur; `panel` is the menu
static ID2D1HwndRenderTarget* backRt;
static ID2D1Bitmap* backImage;
static int monX, monY;

typedef DWORD(WINAPI* PadFn)(DWORD, XINPUT_STATE*);
static PadFn getPad;
static const WORD GUIDE = 0x0400;
typedef LONG(NTAPI* ProcFn)(HANDLE);
static ProcFn suspendProc, resumeProc;

// ---------- volume ----------
static IAudioEndpointVolume* endpoint() {
    IMMDeviceEnumerator* en = nullptr; IMMDevice* dev = nullptr; IAudioEndpointVolume* vol = nullptr;
    if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL,
                                   __uuidof(IMMDeviceEnumerator), (void**)&en))) {
        if (SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eMultimedia, &dev))) {
            dev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, (void**)&vol);
            dev->Release();
        }
        en->Release();
    }
    return vol;
}
static int volume(int delta) {
    IAudioEndpointVolume* v = endpoint();
    if (!v) return -1;
    float level = 0;
    v->GetMasterVolumeLevelScalar(&level);
    if (delta) {
        level = std::min(1.f, std::max(0.f, level + delta / 100.f));
        v->SetMasterVolumeLevelScalar(level, nullptr);
    }
    v->Release();
    return (int)(level * 100 + .5f);
}

static void setVolume(float level) {
    IAudioEndpointVolume* v = endpoint();
    if (!v) return;
    v->SetMasterVolumeLevelScalar(std::min(1.f, std::max(0.f, level)), nullptr);
    v->Release();
}

// ---------- addons ----------
static std::string readFile(const wstring& path) {
    HANDLE f = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return "";
    char buf[16384]; DWORD n = 0;
    ReadFile(f, buf, sizeof buf, &n, nullptr);
    CloseHandle(f);
    return std::string(buf, n);
}
static wstring baseDir() {
    wchar_t p[MAX_PATH];
    GetModuleFileNameW(nullptr, p, MAX_PATH);
    wstring s = p;
    return s.substr(0, s.find_last_of(L'\\'));
}
static bool elevated() {
    HANDLE token; TOKEN_ELEVATION e{}; DWORD n;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    GetTokenInformation(token, TokenElevation, &e, sizeof e, &n);
    CloseHandle(token);
    return e.TokenIsElevated != 0;
}
// Addons never get admin rights: when we are elevated, start them as a child of
// Explorer, so they inherit its normal rights. Fails rather than run elevated.
static BOOL startAddon(wstring& cmd, const wstring& dir, HANDLE in, HANDLE out, PROCESS_INFORMATION* pi) {
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof si.StartupInfo;
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdInput = in; si.StartupInfo.hStdOutput = out;
    if (!elevated())
        return CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                              nullptr, dir.c_str(), &si.StartupInfo, pi);
    DWORD pid = 0;
    GetWindowThreadProcessId(GetShellWindow(), &pid);
    HANDLE shell = pid ? OpenProcess(PROCESS_CREATE_PROCESS | PROCESS_DUP_HANDLE, FALSE, pid) : nullptr;
    if (!shell) return FALSE;
    HANDLE pipes[2] = {};               // the pipe ends, as handles inside Explorer
    BOOL ok = DuplicateHandle(GetCurrentProcess(), in, shell, &pipes[0], 0, TRUE, DUPLICATE_SAME_ACCESS) &&
              DuplicateHandle(GetCurrentProcess(), out, shell, &pipes[1], 0, TRUE, DUPLICATE_SAME_ACCESS);
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 2, 0, &size);
    std::vector<char> buf(size);
    si.lpAttributeList = (LPPROC_THREAD_ATTRIBUTE_LIST)buf.data();
    if (ok && InitializeProcThreadAttributeList(si.lpAttributeList, 2, 0, &size)) {
        si.StartupInfo.cb = sizeof si;
        si.StartupInfo.hStdInput = pipes[0]; si.StartupInfo.hStdOutput = pipes[1];
        ok = UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_PARENT_PROCESS,
                                       &shell, sizeof shell, nullptr, nullptr) &&
             UpdateProcThreadAttribute(si.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                       pipes, sizeof pipes, nullptr, nullptr) &&
             CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, TRUE,
                            CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT,
                            nullptr, dir.c_str(), &si.StartupInfo, pi);
        DeleteProcThreadAttributeList(si.lpAttributeList);
    } else ok = FALSE;
    for (HANDLE h : pipes)
        if (h) DuplicateHandle(shell, h, nullptr, nullptr, 0, FALSE, DUPLICATE_CLOSE_SOURCE);
    CloseHandle(shell);
    return ok;
}
// Runs the addon once: JSON request on stdin, JSON state on stdout.
static std::string runAddon(const wstring& dir, const wstring& run, const std::string& request) {
    SECURITY_ATTRIBUTES sa{ sizeof sa, nullptr, TRUE };
    HANDLE inR, inW, outR, outW;
    if (!CreatePipe(&inR, &inW, &sa, 0)) return "";
    if (!CreatePipe(&outR, &outW, &sa, 65536)) { CloseHandle(inR); CloseHandle(inW); return ""; }
    SetHandleInformation(inW, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(outR, HANDLE_FLAG_INHERIT, 0);
    wstring full = dir + L"\\" + run;
    wstring cmd = run.size() > 4 && !_wcsicmp(run.c_str() + run.size() - 4, L".ps1")
        ? L"powershell.exe -NoProfile -NonInteractive -ExecutionPolicy Bypass -File \"" + full + L"\""
        : L"\"" + full + L"\"";
    PROCESS_INFORMATION pi{};
    BOOL ok = startAddon(cmd, dir, inR, outW, &pi);
    CloseHandle(inR); CloseHandle(outW);
    std::string out;
    if (ok) {
        DWORD n;
        WriteFile(inW, request.data(), (DWORD)request.size(), &n, nullptr);
        CloseHandle(inW); inW = nullptr;
        // Poll the pipe: programs the addon launches may keep it open.
        for (ULONGLONG end = GetTickCount64() + 8000; GetTickCount64() < end;) {
            bool exited = WaitForSingleObject(pi.hProcess, 30) == WAIT_OBJECT_0;
            DWORD avail = 0;
            while (PeekNamedPipe(outR, nullptr, 0, nullptr, &avail, nullptr) && avail && out.size() < 16384) {
                char buf[1024];
                if (!ReadFile(outR, buf, std::min<DWORD>(avail, sizeof buf), &n, nullptr)) break;
                out.append(buf, n);
            }
            if (exited) break;
        }
        if (WaitForSingleObject(pi.hProcess, 0) != WAIT_OBJECT_0) TerminateProcess(pi.hProcess, 1);
        CloseHandle(pi.hThread); CloseHandle(pi.hProcess);
    }
    if (inW) CloseHandle(inW);
    CloseHandle(outR);
    return out;
}
static void callAddon(int index, const std::string& id, bool value) {
    Addon& a = addons[index];
    a.status = L"working...";
    busy++;
    std::string req = "{\"id\":\"" + id + "\",\"value\":" + (value ? "true" : "false") + "}\n";
    std::thread([=, dir = a.dir, run = a.run, gen = generation] {
        Reply* r = new Reply{ gen, index, runAddon(dir, run, req) };
        if (!PostMessageW(host, WM_ADDON, 0, (LPARAM)r)) delete r;
    }).detach();
}
static void loadAddons() {
    addons.clear();
    wstring root = baseDir() + L"\\addons\\";
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((root + L"*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || fd.cFileName[0] == L'.') continue;
        wstring dir = root + fd.cFileName;
        Json j = parseJson(readFile(dir + L"\\addon.json"));
        if (j["run"].s.empty()) continue;
        bool match = j["games"].a.empty();       // empty list = every game
        for (auto& g : j["games"].a)
            if (gameExe.find(wide(g.s)) != wstring::npos) match = true;
        if (!match) continue;
        int index = (int)addons.size();
        addons.push_back({ dir, wide(j["run"].s), wide(j["name"].s), L"" });
        for (auto& c : j["controls"].a)
            items.push_back({ c["type"].s == "toggle" ? TOGGLE : BUTTON,
                              wide(c["label"].s), c["id"].s, index });
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

// ---------- game ----------
static wstring exeName(DWORD pid) {
    wstring r;
    HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (p) {
        wchar_t path[MAX_PATH]; DWORD n = MAX_PATH;
        if (QueryFullProcessImageNameW(p, 0, path, &n)) r = wcsrchr(path, L'\\') + 1;
        CloseHandle(p);
    }
    CharLowerW(&r[0]);
    return r;
}
static bool closable() {
    // Never close the shell or the library front end.
    return game && !gameExe.empty() && gameExe != L"explorer.exe" &&
           gameExe.find(L"playnite") == wstring::npos;
}

// ---------- input mode (settings.ini, re-read on every open) ----------
// focus: only take window focus (default). pause: also suspend the game.
static bool wantsPause() {
    wstring ini = baseDir() + L"\\settings.ini";
    wchar_t mode[16], list[2048];
    GetPrivateProfileStringW(L"input", L"mode", L"focus", mode, 16, ini.c_str());
    if (!_wcsicmp(mode, L"pause")) return true;
    GetPrivateProfileStringW(L"input", L"pause_games", L"", list, 2048, ini.c_str());
    CharLowerW(list);
    wstring all = L"," + wstring(list) + L",";
    all.erase(std::remove(all.begin(), all.end(), L' '), all.end());
    wstring name = gameExe;
    name.erase(std::remove(name.begin(), name.end(), L' '), name.end());
    return all.find(L"," + name + L",") != wstring::npos;
}
static void thaw() {
    if (!frozen) return;
    resumeProc(frozen);
    CloseHandle(frozen);
    frozen = nullptr;
}
static void freeze() {
    if (!wantsPause() || !closable() || !suspendProc || !resumeProc) return;
    frozen = OpenProcess(PROCESS_SUSPEND_RESUME, FALSE, gamePid);
    if (frozen && suspendProc(frozen) < 0) { CloseHandle(frozen); frozen = nullptr; }
}
static LONG WINAPI onCrash(EXCEPTION_POINTERS*) { thaw(); return EXCEPTION_CONTINUE_SEARCH; }

// ---------- blurred backdrop: one tiny snapshot, stretched ----------
static const int BW = 160, BH = 90, BR = 3;
static void blurPass(std::vector<DWORD>& img, bool horizontal) {
    std::vector<DWORD> src = img;
    for (int y = 0; y < BH; y++)
        for (int x = 0; x < BW; x++) {
            int r = 0, g = 0, b = 0;
            for (int k = -BR; k <= BR; k++) {
                int sx = horizontal ? std::min(BW - 1, std::max(0, x + k)) : x;
                int sy = horizontal ? y : std::min(BH - 1, std::max(0, y + k));
                DWORD c = src[sy * BW + sx];
                r += (c >> 16) & 255; g += (c >> 8) & 255; b += c & 255;
            }
            const int n = BR * 2 + 1;
            img[y * BW + x] = 0xFF000000 | (r / n) << 16 | (g / n) << 8 | (b / n);
        }
}
static std::vector<DWORD> snapshot(const RECT& m) {
    std::vector<DWORD> img(BW * BH, 0xFF121214);
    BITMAPINFO bi{};
    bi.bmiHeader = { sizeof(BITMAPINFOHEADER), BW, -BH, 1, 32, BI_RGB };
    void* bits = nullptr;
    HDC screen = GetDC(nullptr), mem = CreateCompatibleDC(screen);
    HBITMAP bmp = CreateDIBSection(mem, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    if (bmp) {
        HGDIOBJ old = SelectObject(mem, bmp);
        SetStretchBltMode(mem, HALFTONE);
        if (StretchBlt(mem, 0, 0, BW, BH, screen, m.left, m.top, m.right - m.left, m.bottom - m.top, SRCCOPY)) {
            GdiFlush();
            memcpy(img.data(), bits, img.size() * 4);
        }
        SelectObject(mem, old);
        DeleteObject(bmp);
    }
    DeleteDC(mem); ReleaseDC(nullptr, screen);
    for (int i = 0; i < 2; i++) { blurPass(img, true); blurPass(img, false); }
    return img;
}

// ---------- overlay window ----------
static const float W = 460, ROW = 52, TOP = 110, SL = 130, SR = 370;
static void paint() {
    if (!rt) return;
    ID2D1SolidColorBrush *white = nullptr, *dim = nullptr, *sell = nullptr;
    IDWriteTextFormat *title = nullptr, *text = nullptr, *small = nullptr;
    auto font = [](float size, DWRITE_FONT_WEIGHT w, IDWriteTextFormat** f) {
        dw->CreateTextFormat(L"Segoe UI", nullptr, w, DWRITE_FONT_STYLE_NORMAL,
                             DWRITE_FONT_STRETCH_NORMAL, size, L"en-us", f);
        if (*f) (*f)->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    };
    font(26, DWRITE_FONT_WEIGHT_BOLD, &title);
    font(19, DWRITE_FONT_WEIGHT_SEMI_BOLD, &text);
    font(14, DWRITE_FONT_WEIGHT_NORMAL, &small);
    rt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1), &white);
    rt->CreateSolidColorBrush(D2D1::ColorF(.6f, .6f, .64f), &dim);
    rt->CreateSolidColorBrush(D2D1::ColorF(.77f, .05f, .1f), &sell);
    auto draw = [](const wstring& s, IDWriteTextFormat* f, ID2D1Brush* b, float x, float y) {
        rt->DrawTextW(s.c_str(), (UINT32)s.size(), f, D2D1::RectF(x, y, W - 20, y + 40), b,
                      D2D1_DRAW_TEXT_OPTIONS_CLIP);
    };
    rt->BeginDraw();
    rt->SetTransform(D2D1::Matrix3x2F::Scale(scale, scale));
    rt->Clear(D2D1::ColorF(.07f, .07f, .08f));
    float fullW = pxW / scale, fullH = pxH / scale;
    if (backdrop)
        rt->DrawBitmap(backdrop, D2D1::RectF(0, 0, fullW, fullH), 1,
                       D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    ID2D1SolidColorBrush *shade = nullptr, *glass = nullptr;
    rt->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, .35f), &shade);
    rt->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, .45f), &glass);
    rt->FillRectangle(D2D1::RectF(0, 0, fullW, fullH), shade);
    rt->FillRectangle(D2D1::RectF(0, 0, W, fullH), glass);
    if (shade) shade->Release();
    if (glass) glass->Release();
    SYSTEMTIME t; GetLocalTime(&t);
    wchar_t clock[8]; wsprintfW(clock, L"%02d:%02d", t.wHour, t.wMinute);
    draw(clock, title, white, 30, 30);
    draw(gameExe + (frozen ? L"  (paused)" : L""), small, dim, 30, 72);
    for (int i = 0; i < (int)items.size(); i++) {
        const Item& it = items[i];
        float y = TOP + i * ROW;
        if (i == sel) rt->FillRectangle(D2D1::RectF(16, y, W - 16, y + ROW - 6), sell);
        wstring label = it.label;
        if (it.addon >= 0) label = addons[it.addon].name + L": " + label;
        if (it.kind == TOGGLE) label += it.on ? L"   [ON]" : L"   [OFF]";
        if (i == sel && confirmExit) label = L"Press again to confirm";
        draw(label, text, white, 30, y + 9);
        if (it.kind == VOLUME) {
            int v = std::max(0, volume(0));
            float x = SL + (SR - SL) * v / 100.f, mid = y + 23;
            rt->FillRoundedRectangle({ D2D1::RectF(SL, mid - 3, SR, mid + 3), 3, 3 }, dim);
            rt->FillRoundedRectangle({ D2D1::RectF(SL, mid - 3, x, mid + 3), 3, 3 }, white);
            rt->FillEllipse({ { x, mid }, 9, 9 }, white);
            draw(std::to_wstring(v) + L"%", small, white, SR + 16, y + 13);
        }
    }
    float y = TOP + items.size() * ROW + 16;
    draw(message, small, white, 30, y);
    if (GetForegroundWindow() != panel)
        draw(L"No focus: the game still gets input. Click here.", small, white, 30, y += 24);
    for (int i = 0; i < (int)addons.size(); i++)
        if (!addons[i].status.empty())
            draw(addons[i].name + L": " + addons[i].status, small, dim, 30, y += 24);
    if (rt->EndDraw() == (HRESULT)D2DERR_RECREATE_TARGET) { rt->Release(); rt = nullptr; }
    for (IUnknown* u : { (IUnknown*)white, (IUnknown*)dim, (IUnknown*)sell,
                         (IUnknown*)title, (IUnknown*)text, (IUnknown*)small })
        if (u) u->Release();
}

// Both windows are painted once; the animation only moves and fades them,
// so the compositor does the work and no frame is redrawn.
static void place(float v) {             // 0 hidden .. 1 open
    int slide = (int)((1 - v) * W * scale * .4f);
    SetWindowPos(panel, nullptr, monX - slide, monY, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
    SetLayeredWindowAttributes(back, 0, (BYTE)(255 * v), LWA_ALPHA);
    SetLayeredWindowAttributes(panel, 0, (BYTE)(255 * v), LWA_ALPHA);
}
static void slideOverlay(bool in) {
    if (animate) {
        LARGE_INTEGER freq, start, now;  // GetTickCount is too coarse for frames
        QueryPerformanceFrequency(&freq);
        QueryPerformanceCounter(&start);
        const float ms = in ? 140.f : 110.f;
        for (;;) {
            if (DwmFlush() != S_OK) Sleep(8);      // one step per screen refresh
            QueryPerformanceCounter(&now);
            float t = std::min(1.f, (now.QuadPart - start.QuadPart) * 1000.f / freq.QuadPart / ms);
            float left = in ? 1 - t : t;
            place(1 - left * left * left);         // cubic ease
            if (t >= 1) break;
        }
    }
    place(in ? 1.f : 0.f);
}
static void destroyOverlay(bool refocus) {
    if (!panel) return;
    thaw();                              // resume before handing focus back
    if (refocus && IsWindow(game)) SetForegroundWindow(game);
    HWND p = panel; panel = nullptr;
    leaving = false;
    if (backdrop) { backdrop->Release(); backdrop = nullptr; }
    if (backImage) { backImage->Release(); backImage = nullptr; }
    if (rt) { rt->Release(); rt = nullptr; }
    if (backRt) { backRt->Release(); backRt = nullptr; }
    if (d2d) { d2d->Release(); d2d = nullptr; }
    if (dw) { dw->Release(); dw = nullptr; }
    DestroyWindow(p);
    DestroyWindow(back); back = nullptr;
    generation++;
    SetTimer(host, 1, 30, nullptr);
}
static void closeOverlay(bool refocus) {
    if (!panel) return;
    if (refocus) slideOverlay(false);
    destroyOverlay(refocus);
}

static void paintBack() {
    if (!backRt) return;
    backRt->BeginDraw();
    backRt->Clear(D2D1::ColorF(.07f, .07f, .08f));
    D2D1_SIZE_F size = backRt->GetSize();
    if (backImage)
        backRt->DrawBitmap(backImage, D2D1::RectF(0, 0, size.width, size.height), 1,
                           D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
    ID2D1SolidColorBrush* shade = nullptr;
    backRt->CreateSolidColorBrush(D2D1::ColorF(0, 0, 0, .35f), &shade);
    if (shade) {
        backRt->FillRectangle(D2D1::RectF(0, 0, size.width, size.height), shade);
        shade->Release();
    }
    backRt->EndDraw();
}
static LRESULT CALLBACK backProc(HWND w, UINT m, WPARAM wp, LPARAM lp) {
    if (m == WM_ERASEBKGND) return 1;
    if (m == WM_PAINT) { PAINTSTRUCT ps; BeginPaint(w, &ps); paintBack(); EndPaint(w, &ps); return 0; }
    return DefWindowProcW(w, m, wp, lp);
}

static void openOverlay() {
    game = GetForegroundWindow();
    gamePid = 0;
    GetWindowThreadProcessId(game, &gamePid);
    gameExe = exeName(gamePid);
    items = { { RESUME, L"Resume" }, { VOLUME, L"Volume" }, { EXITGAME, L"Exit game (Alt+F4)" },
              { FORCEQUIT, L"Force quit" } };
    if (!closable()) items.resize(2);
    loadAddons();
    items.push_back({ QUIT, L"Quit overlay helper" });
    sel = 0; confirmExit = false; message.clear(); generation++;

    MONITORINFO mi{ sizeof mi };
    GetMonitorInfoW(MonitorFromWindow(game, MONITOR_DEFAULTTOPRIMARY), &mi);
    int h = mi.rcMonitor.bottom - mi.rcMonitor.top;
    scale = h / 1080.f;
    pxW = mi.rcMonitor.right - mi.rcMonitor.left;
    pxH = h;
    std::vector<DWORD> snap = snapshot(mi.rcMonitor);   // before our window covers it
    monX = mi.rcMonitor.left;
    monY = mi.rcMonitor.top;
    const DWORD ex = WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_LAYERED;
    back = CreateWindowExW(ex | WS_EX_NOACTIVATE, L"OvBack", L"", WS_POPUP, monX, monY, pxW, pxH,
                           nullptr, nullptr, inst, nullptr);
    panel = CreateWindowExW(ex, L"OvPanel", L"Overlay", WS_POPUP, monX, monY, (int)(W * scale), pxH,
                            back, nullptr, inst, nullptr);   // owned: always above `back`
    D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, &d2d);
    DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory), (IUnknown**)&dw);
    auto target = [&](HWND w, ID2D1HwndRenderTarget** t, ID2D1Bitmap** image) {
        RECT rc; GetClientRect(w, &rc);
        if (!d2d || FAILED(d2d->CreateHwndRenderTarget(
                D2D1::RenderTargetProperties(D2D1_RENDER_TARGET_TYPE_SOFTWARE, D2D1::PixelFormat(), 96, 96),
                D2D1::HwndRenderTargetProperties(w, D2D1::SizeU(rc.right, rc.bottom)), t))) return;
        (*t)->CreateBitmap(D2D1::SizeU(BW, BH), snap.data(), BW * 4,
                           D2D1::BitmapProperties(D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,
                                                                    D2D1_ALPHA_MODE_IGNORE)), image);
    };
    target(back, &backRt, &backImage);
    target(panel, &rt, &backdrop);
    animate = GetPrivateProfileIntW(L"ui", L"animate", 1, (baseDir() + L"\\settings.ini").c_str()) != 0;
    // Paint both while fully transparent, then only move and fade them.
    place(0);
    ShowWindow(back, SW_SHOWNOACTIVATE);
    ShowWindow(panel, SW_SHOW);
    UpdateWindow(back);
    UpdateWindow(panel);
    // Take focus without attaching to the game's thread. If Windows refuses,
    // tapping an unused key code makes us the last input source; try again.
    if (!SetForegroundWindow(panel)) {
        INPUT tap[2] = {};
        tap[0].type = tap[1].type = INPUT_KEYBOARD;
        tap[0].ki.wVk = tap[1].ki.wVk = 0xE8;     // unassigned: no program reacts
        tap[1].ki.dwFlags = KEYEVENTF_KEYUP;
        SendInput(2, tap, sizeof(INPUT));
        SetForegroundWindow(panel);
    }
    freeze();                            // only after the focus change is done
    SetTimer(host, 1, 33, nullptr);
    for (int i = 0; i < (int)addons.size(); i++) callAddon(i, "state", false);
    slideOverlay(true);
}

static void redraw() { if (panel) InvalidateRect(panel, nullptr, FALSE); }

// Keys go to whatever has focus, so send them only once the game really does.
static void sendKeys(const std::vector<WORD>& keys) {
    for (int i = 0; i < 25 && GetForegroundWindow() != game; i++) Sleep(20);
    if (keys.empty() || GetForegroundWindow() != game) { MessageBeep(MB_ICONWARNING); return; }
    std::vector<INPUT> in(keys.size() * 2);
    for (size_t i = 0; i < in.size(); i++) {
        bool up = i >= keys.size();
        WORD vk = keys[up ? in.size() - 1 - i : i];   // release in reverse order
        in[i].type = INPUT_KEYBOARD;
        in[i].ki.wVk = vk;
        in[i].ki.wScan = (WORD)MapVirtualKeyW(vk, MAPVK_VK_TO_VSC);
        if (up) in[i].ki.dwFlags = KEYEVENTF_KEYUP;
    }
    SendInput((UINT)keys.size(), in.data(), sizeof(INPUT));
    Sleep(60);                           // some programs poll the keyboard
    SendInput((UINT)keys.size(), in.data() + keys.size(), sizeof(INPUT));
}
// "ctrl+alt+s" to key codes; empty if any part is unknown.
static std::vector<WORD> parseKeys(const std::string& text) {
    std::vector<WORD> keys;
    std::string part;
    for (char c : text + "+") {
        if (c != '+') { if (c != ' ') part += (char)tolower((unsigned char)c); continue; }
        WORD vk = 0;
        if (part == "ctrl") vk = VK_CONTROL;
        else if (part == "alt") vk = VK_MENU;
        else if (part == "shift") vk = VK_SHIFT;
        else if (part == "win") vk = VK_LWIN;
        else if (part.size() == 1 && isalnum((unsigned char)part[0])) vk = (WORD)toupper((unsigned char)part[0]);
        else if (part.size() > 1 && part[0] == 'f') {
            int n = atoi(part.c_str() + 1);
            if (n >= 1 && n <= 24) vk = (WORD)(VK_F1 + n - 1);
        }
        if (!vk) return {};
        keys.push_back(vk);
        part.clear();
    }
    return keys;
}

static void activate() {
    Item& it = items[sel];
    if (it.kind != EXITGAME && it.kind != FORCEQUIT) confirmExit = false;
    switch (it.kind) {
    case RESUME: closeOverlay(true); return;
    case QUIT: destroyOverlay(true); DestroyWindow(host); return;
    case EXITGAME:
        if (!confirmExit) { confirmExit = true; break; }
        closeOverlay(true);
        sendKeys({ VK_MENU, VK_F4 });
        return;
    case FORCEQUIT: {
        if (!confirmExit) { confirmExit = true; break; }
        HANDLE p = OpenProcess(PROCESS_TERMINATE, FALSE, gamePid);
        bool done = p && TerminateProcess(p, 1);
        if (p) CloseHandle(p);
        if (done) { closeOverlay(false); return; }
        message = L"Cannot force quit this game.";
        break;
    }
    case TOGGLE: callAddon(it.addon, it.id, !it.on); break;
    case BUTTON: callAddon(it.addon, it.id, true); break;
    default: break;
    }
    redraw();
}
static void move(int d) {
    sel = (sel + d + (int)items.size()) % (int)items.size();
    confirmExit = false;
    redraw();
}
static void adjust(int d) {
    if (items[sel].kind == VOLUME) { volume(d * 5); redraw(); }
}

static void poll() {
    static WORD last[4];
    static DWORD retry[4];
    static bool guideAlone[4];
    static int ticks;
    ticks++;
    bool anyHeld = false;
    for (DWORD i = 0; i < 4; i++) {
        // Querying empty slots is slow, so retry those rarely.
        if (retry[i]) { retry[i]--; continue; }
        struct { XINPUT_STATE s; DWORD spare; } st{};
        if (getPad(i, &st.s) != ERROR_SUCCESS) { retry[i] = 40; last[i] = 0; guideAlone[i] = false; continue; }
        const XINPUT_GAMEPAD& g = st.s.Gamepad;
        WORD b = g.wButtons;
        if (b) anyHeld = true;
        if (g.sThumbLY > 20000) b |= XINPUT_GAMEPAD_DPAD_UP;
        if (g.sThumbLY < -20000) b |= XINPUT_GAMEPAD_DPAD_DOWN;
        if (g.sThumbLX < -20000) b |= XINPUT_GAMEPAD_DPAD_LEFT;
        if (g.sThumbLX > 20000) b |= XINPUT_GAMEPAD_DPAD_RIGHT;
        WORD down = b & ~last[i];
        const WORD combo = XINPUT_GAMEPAD_BACK | XINPUT_GAMEPAD_START;
        // The Xbox button counts only when pressed by itself, and acts on release,
        // so Select+Xbox and Start+Xbox stay free for Joyxoff and emulators.
        if (down & GUIDE) guideAlone[i] = true;
        if ((g.wButtons & GUIDE) && (g.wButtons & ~GUIDE)) guideAlone[i] = false;
        bool guideTap = !(g.wButtons & GUIDE) && guideAlone[i];
        if (guideTap) guideAlone[i] = false;
        bool toggle = guideTap || ((b & combo) == combo && (down & combo));
        last[i] = b;
        if (toggle) {
            if (panel) leaving = true; else openOverlay();
            return;
        }
        if (!panel || leaving) continue;
        if (down & XINPUT_GAMEPAD_DPAD_UP) move(-1);
        if (down & XINPUT_GAMEPAD_DPAD_DOWN) move(1);
        if (down & XINPUT_GAMEPAD_DPAD_LEFT) adjust(-1);
        if (down & XINPUT_GAMEPAD_DPAD_RIGHT) adjust(1);
        if (down & XINPUT_GAMEPAD_B) leaving = true;
        if (down & XINPUT_GAMEPAD_A) {
            if (items[sel].kind == RESUME) leaving = true;
            else { activate(); return; }
        }
    }
    // Resume only after release, so the closing press never reaches the game.
    if (leaving && !anyHeld) { closeOverlay(true); return; }
    if (panel) {
        if (ticks % 300 == 0) redraw();   // clock
    }
}

static LRESULT CALLBACK panelProc(HWND w, UINT m, WPARAM wp, LPARAM lp) {
    switch (m) {
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: { PAINTSTRUCT ps; BeginPaint(w, &ps); paint(); EndPaint(w, &ps); return 0; }
    case WM_KEYDOWN:
        if (!panel) break;
        if (wp == VK_UP) move(-1);
        else if (wp == VK_DOWN) move(1);
        else if (wp == VK_LEFT) adjust(-1);
        else if (wp == VK_RIGHT) adjust(1);
        else if (wp == VK_RETURN) activate();
        else if (wp == VK_ESCAPE) closeOverlay(true);
        return 0;
    case WM_LBUTTONDOWN:
    case WM_MOUSEMOVE:
    case WM_LBUTTONUP: {
        float x = GET_X_LPARAM(lp) / scale, y = GET_Y_LPARAM(lp) / scale;
        int i = (int)((y - TOP) / ROW);
        if (!panel || x > W || y < TOP || i >= (int)items.size()) return 0;
        if (items[i].kind == VOLUME) {
            if (m == WM_LBUTTONDOWN || (m == WM_MOUSEMOVE && (wp & MK_LBUTTON))) {
                sel = i; setVolume((x - SL) / (SR - SL)); redraw();
            }
        } else if (m == WM_LBUTTONUP) { sel = i; activate(); }
        return 0;
    }
    case WM_ACTIVATE:
        InvalidateRect(w, nullptr, FALSE);   // update the focus warning
        break;
    case WM_ACTIVATEAPP:
        // Alt-Tab away: never leave the game suspended behind the user's back.
        if (!wp && panel == w) SetTimer(host, 2, 400, nullptr);
        return 0;
    case WM_CLOSE: closeOverlay(true); return 0;
    }
    return DefWindowProcW(w, m, wp, lp);
}
static LRESULT CALLBACK hostProc(HWND w, UINT m, WPARAM wp, LPARAM lp) {
    switch (m) {
    case WM_TIMER:
        if (wp == 2) {
            KillTimer(w, 2);
            DWORD pid = 0;
            GetWindowThreadProcessId(GetForegroundWindow(), &pid);
            if (panel && pid != GetCurrentProcessId() && !busy) closeOverlay(false);
        } else poll();
        return 0;
    case WM_HOTKEY: panel ? closeOverlay(true) : openOverlay(); return 0;
    case WM_ADDON: {
        Reply* r = (Reply*)lp;
        busy--;
        if (panel && r->generation == generation) {
            Json j = parseJson(r->out);
            addons[r->addon].status = j.o.empty() ? L"no reply" : wide(j["status"].s);
            for (auto& it : items)
                if (it.addon == r->addon && it.kind == TOGGLE && !j[it.id.c_str()].s.empty())
                    it.on = j[it.id.c_str()].s == "true";
            redraw();
            // An addon may ask for a hotkey to be pressed in the game.
            std::string hotkey = j["sendKeys"].s;
            if (!hotkey.empty()) {
                closeOverlay(true);
                sendKeys(parseKeys(hotkey));
            }
        }
        delete r;
        return 0;
    }
    case WM_DESTROY: thaw(); PostQuitMessage(0); return 0;
    }
    return DefWindowProcW(w, m, wp, lp);
}

int WINAPI wWinMain(HINSTANCE h, HINSTANCE, PWSTR, int) {
    // Admin rights let Alt+F4 reach games that run as admin.
    if (!elevated() &&
        GetPrivateProfileIntW(L"system", L"admin", 0, (baseDir() + L"\\settings.ini").c_str())) {
        wchar_t self[MAX_PATH];
        GetModuleFileNameW(nullptr, self, MAX_PATH);
        // If the prompt is declined, carry on without admin rights.
        if ((INT_PTR)ShellExecuteW(nullptr, L"runas", self, nullptr, nullptr, SW_SHOWNORMAL) > 32) return 0;
    }
    CreateMutexW(nullptr, TRUE, L"GameOverlayHelper");
    if (GetLastError() == ERROR_ALREADY_EXISTS) return 0;
    inst = h;
    SetProcessDPIAware();
    SetUnhandledExceptionFilter(onCrash);
    // Ordinal 100 is the XInput call that also reports the Xbox button.
    HMODULE xi = LoadLibraryW(L"xinput1_4.dll");
    if (xi) getPad = (PadFn)(void*)GetProcAddress(xi, (LPCSTR)100);
    if (!getPad) getPad = XInputGetState;
    HMODULE nt = GetModuleHandleW(L"ntdll.dll");
    suspendProc = (ProcFn)(void*)GetProcAddress(nt, "NtSuspendProcess");
    resumeProc = (ProcFn)(void*)GetProcAddress(nt, "NtResumeProcess");
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    WNDCLASSW wc{};
    wc.hInstance = h;
    wc.lpfnWndProc = hostProc; wc.lpszClassName = L"OvHost";
    RegisterClassW(&wc);
    wc.lpfnWndProc = panelProc; wc.lpszClassName = L"OvPanel";
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    RegisterClassW(&wc);
    wc.lpfnWndProc = backProc; wc.lpszClassName = L"OvBack";
    RegisterClassW(&wc);
    host = CreateWindowExW(0, L"OvHost", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, h, nullptr);
    RegisterHotKey(host, 1, MOD_CONTROL | MOD_SHIFT, 'O');
    SetTimer(host, 1, 30, nullptr);
    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
    CoUninitialize();
    return 0;
}
