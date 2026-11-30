// dota 2 external hero esp. no injection, no writes to game memory.
// use in bot / practice / local lobbies only.
// build (msvc): cl /EHsc /O2 /std:c++17 main.cpp user32.lib gdi32.lib
// build (mingw): x86_64-w64-mingw32-g++ -O2 -std=c++17 -static -o dota2_esp.exe main.cpp -lgdi32 -luser32
#include <windows.h>
#include <tlhelp32.h>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

// ---- config ---------------------------------------------------------------
constexpr int      kExitKey      = VK_END;
constexpr DWORD    kTickMs       = 4;
constexpr int      kLocalTeam    = 2;      // 2 = radiant, 3 = dire. enemies = the other one
constexpr bool     kTeamCheck    = true;   // hide allies
constexpr float    kHeroHeight   = 160.f;  // world units above origin used for box height
constexpr int      kMaxEntities  = 16384;
constexpr const wchar_t* kWindow = L"Dota 2";
constexpr const wchar_t* kModule = L"client.dll";

// ---- offsets --------------------------------------------------------------
// FILL: dump with source2gen (or any Source 2 dumper) against the current client.dll.
// values below are CS2-era defaults for the structural ones, verify all of them.
namespace off {
    constexpr uintptr_t dwGameEntitySystem = 0x0;   // FILL: client.dll -> CGameEntitySystem*   (sig scan / dumper)
    constexpr uintptr_t dwViewMatrix       = 0x0;   // FILL: client.dll -> float[16] view-projection
    constexpr uintptr_t entList            = 0x10;  // FILL: CGameEntitySystem -> chunk table
    constexpr uintptr_t entStride          = 0x78;  // FILL: sizeof(CEntityIdentity)
    constexpr uintptr_t instIdentity       = 0x10;  // FILL: CEntityInstance::m_pEntity
    constexpr uintptr_t identDesigner      = 0x20;  // FILL: CEntityIdentity::m_designerName (char*)
    constexpr uintptr_t m_iHealth          = 0x0;   // FILL: C_BaseEntity::m_iHealth
    constexpr uintptr_t m_iTeamNum         = 0x0;   // FILL: C_BaseEntity::m_iTeamNum
    constexpr uintptr_t m_pGameSceneNode   = 0x0;   // FILL: C_BaseEntity::m_pGameSceneNode
    constexpr uintptr_t m_vecAbsOrigin     = 0x0;   // FILL: CGameSceneNode::m_vecAbsOrigin
}

// ---- memory ---------------------------------------------------------------
static HANDLE g_proc;
static uintptr_t g_client;

template <class T> static T rpm(uintptr_t a) {
    T v{}; ReadProcessMemory(g_proc, (LPCVOID)a, &v, sizeof(T), nullptr); return v;
}

static bool findProc(const wchar_t* wnd, DWORD& pid, HWND& hwnd) {
    hwnd = FindWindowW(nullptr, wnd);
    if (!hwnd) return false;
    GetWindowThreadProcessId(hwnd, &pid);
    return pid != 0;
}

static uintptr_t moduleBase(DWORD pid, const wchar_t* name) {
    HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPMODULE | TH32CS_SNAPMODULE32, pid);
    if (s == INVALID_HANDLE_VALUE) return 0;
    MODULEENTRY32W m{ sizeof(m) };
    uintptr_t base = 0;
    for (BOOL ok = Module32FirstW(s, &m); ok; ok = Module32NextW(s, &m))
        if (!_wcsicmp(m.szModule, name)) { base = (uintptr_t)m.modBaseAddr; break; }
    CloseHandle(s);
    return base;
}

// ---- game -----------------------------------------------------------------
struct Hero { float x, y, z; int hp, team; };

static bool isHero(uintptr_t ent) {
    uintptr_t ident = rpm<uintptr_t>(ent + off::instIdentity);
    if (!ident) return false;
    uintptr_t p = rpm<uintptr_t>(ident + off::identDesigner);
    if (!p) return false;
    char buf[20]{};
    ReadProcessMemory(g_proc, (LPCVOID)p, buf, sizeof(buf) - 1, nullptr);
    return !strncmp(buf, "npc_dota_hero_", 14);
}

static std::vector<Hero> readHeroes() {
    std::vector<Hero> out;
    uintptr_t sys = rpm<uintptr_t>(g_client + off::dwGameEntitySystem);
    if (!sys) return out;
    for (int i = 1; i < kMaxEntities; ++i) {
        uintptr_t chunk = rpm<uintptr_t>(sys + off::entList + 8 * (uintptr_t)(i >> 9));
        if (!chunk) { i |= 0x1FF; continue; }
        uintptr_t ent = rpm<uintptr_t>(chunk + off::entStride * (uintptr_t)(i & 0x1FF));
        if (!ent || !isHero(ent)) continue;
        int hp = rpm<int>(ent + off::m_iHealth);
        int team = rpm<int>(ent + off::m_iTeamNum);
        if (hp <= 0 || hp > 100000) continue;
        if (kTeamCheck && team == kLocalTeam) continue;
        uintptr_t node = rpm<uintptr_t>(ent + off::m_pGameSceneNode);
        if (!node) continue;
        float v[3]; ReadProcessMemory(g_proc, (LPCVOID)(node + off::m_vecAbsOrigin), v, sizeof(v), nullptr);
        out.push_back({ v[0], v[1], v[2], hp, team });
    }
    return out;
}

static bool w2s(const float* m, float x, float y, float z, int W, int H, float& sx, float& sy) {
    float w = m[12] * x + m[13] * y + m[14] * z + m[15];
    if (w < 0.01f) return false;
    sx = (W * 0.5f) * (1.f + (m[0] * x + m[1] * y + m[2] * z + m[3]) / w);
    sy = (H * 0.5f) * (1.f - (m[4] * x + m[5] * y + m[6] * z + m[7]) / w);
    return true;
}

// ---- overlay --------------------------------------------------------------
static LRESULT CALLBACK wndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_DESTROY) { PostQuitMessage(0); return 0; }
    return DefWindowProcW(h, m, w, l);
}

static void draw(HDC dc, int W, int H) {
    RECT all{ 0, 0, W, H };
    HBRUSH bg = CreateSolidBrush(RGB(0, 0, 0));
    FillRect(dc, &all, bg); DeleteObject(bg);

    float vm[16];
    ReadProcessMemory(g_proc, (LPCVOID)(g_client + off::dwViewMatrix), vm, sizeof(vm), nullptr);

    HPEN red = CreatePen(PS_SOLID, 2, RGB(255, 60, 60)), grn = CreatePen(PS_SOLID, 3, RGB(60, 255, 60));
    HGDIOBJ oldBrush = SelectObject(dc, GetStockObject(NULL_BRUSH));
    HGDIOBJ oldPen = SelectObject(dc, red);

    for (const Hero& h : readHeroes()) {
        float fx, fy, tx, ty;
        if (!w2s(vm, h.x, h.y, h.z, W, H, fx, fy)) continue;
        if (!w2s(vm, h.x, h.y, h.z + kHeroHeight, W, H, tx, ty)) continue;
        float bh = fy - ty, bw = bh * 0.5f;
        if (bh < 4.f) continue;
        SelectObject(dc, red);
        Rectangle(dc, (int)(fx - bw / 2), (int)ty, (int)(fx + bw / 2), (int)fy);
        float frac = h.hp / 1000.f; if (frac > 1.f) frac = 1.f;   // hp bar scaled to 1000 hp
        SelectObject(dc, grn);
        MoveToEx(dc, (int)(fx - bw / 2) - 4, (int)fy, nullptr);
        LineTo(dc, (int)(fx - bw / 2) - 4, (int)(fy - bh * frac));
    }
    SelectObject(dc, oldPen); SelectObject(dc, oldBrush);
    DeleteObject(red); DeleteObject(grn);
}

int WINAPI WinMain(HINSTANCE inst, HINSTANCE, LPSTR, int) {
    DWORD pid; HWND game;
    if (!findProc(kWindow, pid, game)) { MessageBoxW(nullptr, L"dota 2 window not found", L"esp", 0); return 1; }
    g_proc = OpenProcess(PROCESS_VM_READ | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    g_client = moduleBase(pid, kModule);
    if (!g_proc || !g_client) { MessageBoxW(nullptr, L"open process / client.dll failed (run as admin?)", L"esp", 0); return 1; }

    WNDCLASSW wc{}; wc.lpfnWndProc = wndProc; wc.hInstance = inst; wc.lpszClassName = L"d2ov";
    RegisterClassW(&wc);
    HWND ov = CreateWindowExW(WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
        L"d2ov", L"", WS_POPUP, 0, 0, 100, 100, nullptr, nullptr, inst, nullptr);
    SetLayeredWindowAttributes(ov, RGB(0, 0, 0), 0, LWA_COLORKEY);
    ShowWindow(ov, SW_SHOWNOACTIVATE);

    HDC scr = GetDC(nullptr);
    HDC mem = CreateCompatibleDC(scr);
    HBITMAP bmp = nullptr; int bw = 0, bh = 0;

    MSG msg;
    while (!(GetAsyncKeyState(kExitKey) & 1)) {
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessageW(&msg); }
        if (!IsWindow(game)) break;

        RECT rc; GetClientRect(game, &rc);
        POINT p{ 0, 0 }; ClientToScreen(game, &p);
        int W = rc.right, H = rc.bottom;
        SetWindowPos(ov, HWND_TOPMOST, p.x, p.y, W, H, SWP_NOACTIVATE);

        if (W != bw || H != bh) {
            if (bmp) DeleteObject(bmp);
            bmp = CreateCompatibleBitmap(scr, W, H);
            SelectObject(mem, bmp); bw = W; bh = H;
        }
        draw(mem, W, H);
        HDC wdc = GetDC(ov);
        BitBlt(wdc, 0, 0, W, H, mem, 0, 0, SRCCOPY);
        ReleaseDC(ov, wdc);
        Sleep(kTickMs);
    }
    DestroyWindow(ov);
    CloseHandle(g_proc);
    return 0;
}
