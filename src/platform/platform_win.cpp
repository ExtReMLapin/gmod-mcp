#ifdef _WIN32
#include "platform.h"

#include "../uiinput.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <bcrypt.h>
#include <direct.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <thread>

#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "iphlpapi.lib")
#pragma comment(lib, "user32.lib")

namespace plat {

void *find_loaded_module(const std::vector<std::string> &names) {
    for (const auto &n : names) {
        HMODULE h = GetModuleHandleA(n.c_str());
        if (h) return h;
    }
    return nullptr;
}

void *find_symbol(void *module, const char *name) {
    if (!module) return nullptr;
    return reinterpret_cast<void *>(GetProcAddress(static_cast<HMODULE>(module), name));
}

std::vector<std::string> lua_shared_names() { return {"lua_shared.dll"}; }
std::vector<std::string> tier0_names() { return {"tier0.dll"}; }
std::vector<std::string> engine_names() { return {"engine.dll"}; }
// The client loads filesystem_stdio.dll. A dedicated server does not (its filesystem lives elsewhere, not reachable
// through dedicated.dll's CreateInterface: seen live 2026-11-14), so the mounted folder is client only for now.
std::vector<std::string> filesystem_names() { return {"filesystem_stdio.dll"}; }

bool patch_pointer(void **slot, void *value) {
    DWORD old = 0;
    if (!VirtualProtect(slot, sizeof(void *), PAGE_READWRITE, &old)) return false;
    *slot = value;
    DWORD tmp = 0;
    VirtualProtect(slot, sizeof(void *), old, &tmp);
    return true;
}

// UTF-8 of the process's wide command line: the ANSI one loses every character outside the active code page (a folder
// passed with -mcp_lua_mount may be named in any script).
std::string process_command_line() {
    const wchar_t *w = GetCommandLineW();
    if (!w || !*w) return "";
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    if (n <= 1) return "";
    std::string out((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, -1, out.data(), n, nullptr, nullptr);
    out.resize((size_t)n - 1);
    return out;
}

std::string process_exe_name() {
    char buf[MAX_PATH] = {0};
    GetModuleFileNameA(nullptr, buf, MAX_PATH);
    std::string s = buf;
    auto p = s.find_last_of("\\/");
    if (p != std::string::npos) s = s.substr(p + 1);
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return (char)std::tolower(c); });
    return s;
}

std::string current_directory() {
    wchar_t buf[MAX_PATH] = {0};
    GetCurrentDirectoryW(MAX_PATH, buf);
    std::error_code ec;
    // canonical() resolves the actual case of the path (GetFinalPathNameByHandle).
    auto p = std::filesystem::canonical(std::filesystem::path(buf), ec);
    std::string out = (ec ? std::filesystem::path(buf) : p).u8string();
    return out;
}

// The console `quit` is blocked from server Lua and no other clean path to a Windows srcds is known: say so.
bool request_quit(int) { return false; }

void terminate_process(int code) {
    TerminateProcess(GetCurrentProcess(), (UINT)code);
    ExitProcess((UINT)code);
}

const char *platform_tag() { return "win64"; }
uint32_t process_id() { return (uint32_t)GetCurrentProcessId(); }

uint64_t process_start_stamp(uint32_t pid) {
    if (pid == 0) return 0;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, (DWORD)pid);
    if (!h) return GetLastError() == ERROR_ACCESS_DENIED ? 1 : 0;
    uint64_t r = 0;
    if (WaitForSingleObject(h, 0) == WAIT_TIMEOUT) {
        FILETIME c, e, k, u;
        r = GetProcessTimes(h, &c, &e, &k, &u) ? ((((uint64_t)c.dwHighDateTime << 32) | c.dwLowDateTime) | 2) : 1;
    }
    CloseHandle(h);
    return r;
}

static double filetime_unix(const FILETIME &ft) {
    uint64_t t = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    return t < 116444736000000000ull ? 0.0 : (double)(t - 116444736000000000ull) / 1e7;
}

void *process_watch_open(uint32_t pid) {
    if (pid == 0) return nullptr;
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, (DWORD)pid);
    return h;  // NULL on failure
}

bool process_watch_query(void *watch, ProcInfo &out, int wait_ms) {
    if (!watch) return false;
    HANDLE h = (HANDLE)watch;
    out = ProcInfo{};
    if (WaitForSingleObject(h, wait_ms < 0 ? 0 : (DWORD)wait_ms) == WAIT_OBJECT_0) {
        DWORD code = 0;
        if (!GetExitCodeProcess(h, &code)) return false;
        out.exited = true;
        out.exit_code = (uint32_t)code;
    }
    FILETIME c, e, k, u;
    if (GetProcessTimes(h, &c, &e, &k, &u)) {
        out.start_unix = filetime_unix(c);
        if (out.exited) out.exit_unix = filetime_unix(e);
    }
    return true;
}

void process_watch_close(void *watch) {
    if (watch) CloseHandle((HANDLE)watch);
}

bool read_file(const std::string &path, std::string &out) {
    FILE *f = nullptr;
    if (fopen_s(&f, path.c_str(), "rb") != 0 || !f) return false;
    out.clear();
    char buf[65536];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) out.append(buf, n);
    fclose(f);
    return true;
}

bool write_file(const std::string &path, const std::string &data) {
    FILE *f = nullptr;
    if (fopen_s(&f, path.c_str(), "wb") != 0 || !f) return false;
    bool ok = fwrite(data.data(), 1, data.size(), f) == data.size();
    fclose(f);
    return ok;
}

bool file_exists(const std::string &path) {
    DWORD a = GetFileAttributesA(path.c_str());
    return a != INVALID_FILE_ATTRIBUTES;
}

bool make_dirs(const std::string &path) {
    std::error_code ec;
    std::filesystem::create_directories(path, ec);
    return !ec;
}

bool random_bytes(void *buf, size_t n) {
    return BCryptGenRandom(nullptr, static_cast<PUCHAR>(buf), (ULONG)n, BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0;
}

double thread_cpu_seconds() {
    FILETIME c, e, k, u;
    if (!GetThreadTimes(GetCurrentThread(), &c, &e, &k, &u)) return -1;
    auto v = [](const FILETIME &f) { return (double)(((unsigned long long)f.dwHighDateTime << 32) | f.dwLowDateTime) / 1e7; };
    return v(k) + v(u);
}

bool safe_read(const void *addr, void *out, size_t n) {
    SIZE_T got = 0;
    return ReadProcessMemory(GetCurrentProcess(), addr, out, n, &got) && got == n;
}

std::string user_config_dir() {
    const char *a = std::getenv("APPDATA");
    return a ? a : current_directory();
}

bool pin_self_module() {
    HMODULE h = nullptr;
    return GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                              reinterpret_cast<LPCSTR>(&pin_self_module), &h) != 0;
}

std::vector<std::string> list_files(const std::string &dir, bool recursive) {
    std::vector<std::string> out;
    std::error_code ec;
    std::filesystem::path base(std::filesystem::u8path(dir));
    if (recursive) {
        for (auto it = std::filesystem::recursive_directory_iterator(base, ec); !ec && it != std::filesystem::recursive_directory_iterator(); it.increment(ec))
            if (it->is_regular_file()) out.push_back(std::filesystem::relative(it->path(), base, ec).generic_u8string());
    } else {
        for (auto it = std::filesystem::directory_iterator(base, ec); !ec && it != std::filesystem::directory_iterator(); it.increment(ec))
            if (it->is_regular_file()) out.push_back(it->path().filename().generic_u8string());
    }
    return out;
}

bool remove_file(const std::string &path) {
    std::error_code ec;
    return std::filesystem::remove(std::filesystem::u8path(path), ec);
}

void sleep_ms(int ms) { Sleep((DWORD)ms); }

std::vector<std::string> local_ipv4_addresses() {
    std::vector<std::string> out;
    ULONG size = 16 * 1024;
    std::vector<unsigned char> buf(size);
    ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    ULONG rc = GetAdaptersAddresses(AF_INET, flags, nullptr, reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data()), &size);
    if (rc == ERROR_BUFFER_OVERFLOW) {
        buf.resize(size);
        rc = GetAdaptersAddresses(AF_INET, flags, nullptr, reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data()), &size);
    }
    if (rc != NO_ERROR) return out;
    for (auto *a = reinterpret_cast<PIP_ADAPTER_ADDRESSES>(buf.data()); a; a = a->Next) {
        for (auto *u = a->FirstUnicastAddress; u; u = u->Next) {
            if (!u->Address.lpSockaddr || u->Address.lpSockaddr->sa_family != AF_INET) continue;
            char ip[INET_ADDRSTRLEN] = {0};
            auto *sin = reinterpret_cast<sockaddr_in *>(u->Address.lpSockaddr);
            if (inet_ntop(AF_INET, &sin->sin_addr, ip, sizeof ip) && std::string(ip).rfind("127.", 0) != 0) out.push_back(ip);
        }
    }
    return out;
}

bool memory_status(uint64_t &free_commit_mb, uint64_t &free_ram_mb) {
    MEMORYSTATUSEX m{};
    m.dwLength = sizeof m;
    if (!GlobalMemoryStatusEx(&m)) return false;
    free_commit_mb = (uint64_t)(m.ullAvailPageFile / (1024 * 1024));
    free_ram_mb = (uint64_t)(m.ullAvailPhys / (1024 * 1024));
    return true;
}

int process_has_foreground() {
    HWND fg = GetForegroundWindow();
    if (!fg) return -1;
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    return pid == GetCurrentProcessId() ? 1 : 0;
}

// Main game window: a visible, unowned top-level window of this process (the engine's class is "Valve001").
static BOOL CALLBACK find_main_window(HWND w, LPARAM lp) {
    DWORD pid = 0;
    GetWindowThreadProcessId(w, &pid);
    if (pid != GetCurrentProcessId() || !IsWindowVisible(w) || GetWindow(w, GW_OWNER)) return TRUE;
    HWND *best = reinterpret_cast<HWND *>(lp);
    char cls[64] = {};
    GetClassNameA(w, cls, sizeof cls);
    if (std::strcmp(cls, "Valve001") == 0) {
        *best = w;
        return FALSE;
    }
    if (!*best) *best = w;
    return TRUE;
}

bool send_focus_lost() {
    HWND w = nullptr;
    EnumWindows(find_main_window, reinterpret_cast<LPARAM>(&w));
    if (!w) return false;
    SendMessageA(w, WM_ACTIVATE, WA_INACTIVE, 0);
    return true;
}

bool foreground_window(Foreground &out) {
    out = Foreground{};
    HWND fg = GetForegroundWindow();
    if (!fg) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    out.hwnd = static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(fg));
    out.pid = pid;
    return true;
}

void focus_target_state(unsigned long long hwnd, bool &exists, bool &usable) {
    HWND w = reinterpret_cast<HWND>(static_cast<uintptr_t>(hwnd));
    exists = usable = false;
    if (!hwnd || !IsWindow(w)) return;
    exists = true;
    DWORD pid = 0;
    GetWindowThreadProcessId(w, &pid);
    usable = pid != GetCurrentProcessId() && IsWindowVisible(w) && !IsIconic(w);
}

bool return_focus_to(unsigned long long hwnd) {
    HWND w = reinterpret_cast<HWND>(static_cast<uintptr_t>(hwnd));
    if (!IsWindow(w)) return false;
    SetForegroundWindow(w);
    return GetForegroundWindow() == w;
}

// --- Close guard ---
static WNDPROC g_orig_proc = nullptr;
static bool (*g_guard_before)() = nullptr;
static int g_guard_delay_ms = 0;
static bool g_guard_installed = false;
static bool g_guard_pending = false;    // a close request is held back (read and written on the window's thread)
static volatile LONG g_guard_pass = 0;  // the next close request is our own re-post: let it through

static LRESULT CALLBACK close_guard_proc(HWND h, UINT msg, WPARAM wp, LPARAM lp) {
    bool close_request = msg == WM_CLOSE || (msg == WM_SYSCOMMAND && (wp & 0xFFF0) == SC_CLOSE);
    if (close_request) {
        if (InterlockedExchange(&g_guard_pass, 0)) {
            g_guard_pending = false;
        } else if (g_guard_pending) {
            return 0;  // already held back: a second click changes nothing
        } else {
            bool hold = false;
            try {
                hold = g_guard_before && g_guard_before();
            } catch (...) {
            }
            if (hold) {
                g_guard_pending = true;
                int delay = g_guard_delay_ms;
                // The very message again (the engine quits on SC_CLOSE, and ignores a bare WM_CLOSE: seen live).
                std::thread([h, delay, msg, wp, lp] {
                    Sleep(delay);
                    InterlockedExchange(&g_guard_pass, 1);
                    PostMessageW(h, msg, wp, lp);
                }).detach();
                return 0;
            }
        }
    }
    return CallWindowProcW(g_orig_proc, h, msg, wp, lp);
}

bool install_close_guard(bool (*before)(), int delay_ms) {
    if (g_guard_installed) return true;
    HWND w = nullptr;
    EnumWindows(find_main_window, reinterpret_cast<LPARAM>(&w));
    if (!w || !IsWindowUnicode(w)) return false;  // an ANSI window would need the A variants
    g_guard_before = before;
    g_guard_delay_ms = delay_ms;
    g_orig_proc = reinterpret_cast<WNDPROC>(SetWindowLongPtrW(w, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(close_guard_proc)));
    g_guard_installed = g_orig_proc != nullptr;
    return g_guard_installed;
}

// --- UI input (ui_click, ui_key) ---
static_assert(uiinput::kWmKeyDown == WM_KEYDOWN && uiinput::kWmKeyUp == WM_KEYUP && uiinput::kWmChar == WM_CHAR &&
                  uiinput::kWmMouseMove == WM_MOUSEMOVE && uiinput::kWmLButtonDown == WM_LBUTTONDOWN &&
                  uiinput::kWmLButtonUp == WM_LBUTTONUP && uiinput::kWmLButtonDblClk == WM_LBUTTONDBLCLK &&
                  uiinput::kWmRButtonDown == WM_RBUTTONDOWN && uiinput::kWmRButtonUp == WM_RBUTTONUP &&
                  uiinput::kWmRButtonDblClk == WM_RBUTTONDBLCLK && uiinput::kWmMButtonDown == WM_MBUTTONDOWN &&
                  uiinput::kWmMButtonUp == WM_MBUTTONUP && uiinput::kWmMButtonDblClk == WM_MBUTTONDBLCLK &&
                  uiinput::kWmMouseWheel == WM_MOUSEWHEEL,
              "uiinput message numbers must be the Win32 ones");
static_assert(uiinput::kMkLButton == MK_LBUTTON && uiinput::kMkRButton == MK_RBUTTON && uiinput::kMkMButton == MK_MBUTTON &&
                  uiinput::kWheelDelta == WHEEL_DELTA,
              "uiinput flags must be the Win32 ones");

bool ui_supported() { return true; }

bool ui_window(UiWindow &out) {
    out = UiWindow{};
    HWND w = nullptr;
    EnumWindows(find_main_window, reinterpret_cast<LPARAM>(&w));
    if (!w) return false;
    out.found = true;
    out.hwnd = reinterpret_cast<uint64_t>(w);
    out.minimized = IsIconic(w) != 0;
    out.unicode = IsWindowUnicode(w) != 0;
    char cls[64] = {};
    GetClassNameA(w, cls, sizeof cls);
    out.window_class = cls;
    RECT rc{};
    if (!out.minimized && GetClientRect(w, &rc)) {
        out.client_w = rc.right - rc.left;
        out.client_h = rc.bottom - rc.top;
    }
    POINT origin{0, 0};
    if (!out.minimized && ClientToScreen(w, &origin)) {
        out.origin_x = origin.x;
        out.origin_y = origin.y;
    }
    UINT dpi = GetDpiForWindow(w);
    out.dpi = dpi ? (int)dpi : 96;
    out.dpi_awareness = "unknown";
    DPI_AWARENESS_CONTEXT ctx = GetWindowDpiAwarenessContext(w);
    if (ctx) {
        switch (GetAwarenessFromDpiAwarenessContext(ctx)) {
            case DPI_AWARENESS_UNAWARE: out.dpi_awareness = "unaware"; break;
            case DPI_AWARENESS_SYSTEM_AWARE: out.dpi_awareness = "system"; break;
            case DPI_AWARENESS_PER_MONITOR_AWARE: out.dpi_awareness = "per_monitor"; break;
            default: break;
        }
    }
    return true;
}

bool ui_post(uint64_t hwnd, unsigned msg, unsigned long long wparam, long long lparam, std::string &err) {
    HWND w = reinterpret_cast<HWND>(hwnd);
    DWORD pid = 0;
    if (!IsWindow(w) || !GetWindowThreadProcessId(w, &pid) || pid != GetCurrentProcessId()) {
        err = "the game window is gone";
        return false;
    }
    if (!PostMessageW(w, msg, (WPARAM)wparam, (LPARAM)lparam)) {
        err = "PostMessage failed (error " + std::to_string(GetLastError()) + ")";
        return false;
    }
    return true;
}

unsigned ui_scan_code(unsigned vk) { return MapVirtualKeyW(vk, MAPVK_VK_TO_VSC); }

unsigned ui_ansi_code_page() { return GetACP(); }

bool ui_ansi_keeps(unsigned cp) {
    if (cp < 0x80) return true;
    UINT acp = GetACP();
    if (acp == CP_UTF8) return true;  // every character; the no-best-fit flag is not allowed for it
    wchar_t w[2];
    int wn = 1;
    if (cp >= 0x10000) {
        cp -= 0x10000;
        w[0] = (wchar_t)(0xD800 + (cp >> 10));
        w[1] = (wchar_t)(0xDC00 + (cp & 0x3FF));
        wn = 2;
    } else {
        w[0] = (wchar_t)cp;
    }
    char narrow[8] = {};
    BOOL used_default = FALSE;
    int n = WideCharToMultiByte(acp, WC_NO_BEST_FIT_CHARS, w, wn, narrow, (int)sizeof narrow, nullptr, &used_default);
    if (n <= 0 || used_default) return false;
    wchar_t back[4] = {};
    int bn = MultiByteToWideChar(acp, 0, narrow, n, back, 4);
    return bn == wn && back[0] == w[0] && (wn == 1 || back[1] == w[1]);
}

}  // namespace plat
#endif
