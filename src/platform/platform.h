// Platform layer: all OS-specific code goes through here.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace plat {

// Returns the handle of a module already loaded in the process (tries each name), or nullptr.
void *find_loaded_module(const std::vector<std::string> &names);
// Resolves an exported symbol.
void *find_symbol(void *module, const char *name);

// File names of the engine modules for the current platform.
std::vector<std::string> lua_shared_names();
std::vector<std::string> tier0_names();
std::vector<std::string> engine_names();
std::vector<std::string> filesystem_names();

// Writes a pointer into read-only memory (a vtable slot), restoring the page protection afterwards.
bool patch_pointer(void **slot, void *value);

// Process command line (fallback if tier0 does not expose it).
std::string process_command_line();
// Executable name (without path), lowercased.
std::string process_exe_name();
// Path of the current working directory.
std::string current_directory();

// Asks this process to end cleanly, callable from any thread: `delay_ms` later (so the answer of a tool goes out first) it
// gets SIGTERM, which srcds handles as its own clean shutdown. False when the platform has no such path (nothing is scheduled).
bool request_quit(int delay_ms);

// Immediate process termination, callable from any thread.
[[noreturn]] void terminate_process(int code);

// Start stamp of a process (changes when a pid is reused): 0 = no such process, 1 = alive but unreadable.
uint64_t process_start_stamp(uint32_t pid);

// A handle on another process that outlives it: once the process has ended, its exit code and end time can still be read
// (and its pid cannot be mistaken for another process). Windows only; elsewhere open returns nullptr.
struct ProcInfo {
    bool exited = false;
    uint32_t exit_code = 0;  // valid when exited
    double start_unix = 0;   // seconds since the Unix epoch, 0 = unknown
    double exit_unix = 0;    // valid when exited, 0 = unknown
};
void *process_watch_open(uint32_t pid);                                       // nullptr: no such process, no access, or unsupported
bool process_watch_query(void *watch, ProcInfo &out, int wait_ms = 0);         // waits up to wait_ms for the process to end
void process_watch_close(void *watch);

// Memory of the machine (issue #8): free commit (what a new process can still reserve: RAM + page file; Windows
// ullAvailPageFile) and free RAM, in MB. Windows only: false elsewhere (lowmem::current() reads /proc/meminfo on Linux).
bool memory_status(uint64_t &free_commit_mb, uint64_t &free_ram_mb);

// Platform identifier ("win64", "linux64", "osx64").
const char *platform_tag();
// Current pid.
uint32_t process_id();

// Files: simple binary read/write.
bool read_file(const std::string &path, std::string &out);
bool write_file(const std::string &path, const std::string &data);
bool file_exists(const std::string &path);
bool make_dirs(const std::string &path);

// Cryptographically secure random bytes (for the token).
bool random_bytes(void *buf, size_t n);

// User configuration directory (%APPDATA% / $XDG_CONFIG_HOME or ~/.config).
std::string user_config_dir();
// Prevents the current module from being unloaded (active threads).
bool pin_self_module();
// Recursive list of files under a directory (relative paths, '/' separator).
std::vector<std::string> list_files(const std::string &dir, bool recursive);
bool remove_file(const std::string &path);
// Sleeps without blocking other threads.
void sleep_ms(int ms);

// Protected memory read: copies n bytes if the address is readable.
bool safe_read(const void *addr, void *out, size_t n);

// CPU time used by the calling thread so far, in seconds (issue #46: the benchmark mode check tells a busy main thread from a
// sleeping one). -1 when unknown.
double thread_cpu_seconds();

// IPv4 addresses of this machine's network interfaces (dotted strings, loopback excluded).
std::vector<std::string> local_ipv4_addresses();

// Window focus (Windows only). 1 = a window of this process is in the foreground, 0 = another process's window is,
// -1 = unknown (no foreground window, or not supported on this platform).
int process_has_foreground();
// Sends WM_ACTIVATE(WA_INACTIVE) to this process's main game window, as Windows does when another window takes the
// focus. Returns false if no such window was found (or on other platforms).
bool send_focus_lost();
// The foreground window as {handle, owning process id}; false when there is none (or not supported).
struct Foreground {
    unsigned long long hwnd = 0;
    unsigned pid = 0;
};
bool foreground_window(Foreground &out);
// Giving the foreground back (see launchopts::decide_return_focus): the facts about the window the bridge named, and the call that gives
// it the foreground. Only ever called from a test client. `usable` is false for a window of this process, a hidden or a minimized one.
void focus_target_state(unsigned long long hwnd, bool &exists, bool &usable);
bool return_focus_to(unsigned long long hwnd);  // SetForegroundWindow, true when that window is the foreground one afterwards
// Close guard (Windows only; false elsewhere and when no game window exists yet): subclasses this process's main game
// window so that a close request (the X button, Alt+F4, the taskbar: WM_SYSCOMMAND SC_CLOSE or WM_CLOSE) first calls
// `before` on the window's thread. When `before` returns true the request is held back and posted again `delay_ms`
// later from a helper thread (so it goes through even if the game is frozen); otherwise it goes through at once.
// Installed once; later calls return true without doing anything.
bool install_close_guard(bool (*before)(), int delay_ms);

// Window messages for ui_click / ui_key (Windows only; the pure part is src/uiinput.h). The game's main window is found
// by its process; messages are POSTED to it (never SetCursorPos/SendInput/SetForegroundWindow: the user's real cursor and
// focus are not touched).
struct UiWindow {
    bool found = false;
    bool minimized = false;
    bool unicode = true;
    uint64_t hwnd = 0;
    int client_w = 0, client_h = 0;  // GetClientRect (title bar and borders excluded)
    int origin_x = 0, origin_y = 0;  // the client area's top-left in screen coordinates
    int dpi = 96;                    // GetDpiForWindow
    std::string dpi_awareness;       // unaware | system | per_monitor | unknown
    std::string window_class;        // the engine's is "Valve001"
};
bool ui_supported();  // true on Windows
bool ui_window(UiWindow &out);  // false: no visible top-level window of this process
// Posts one message to `hwnd` (refused unless it is a window of this process). `err` says why not.
bool ui_post(uint64_t hwnd, unsigned msg, unsigned long long wparam, long long lparam, std::string &err);
unsigned ui_scan_code(unsigned vk);  // MapVirtualKey; 0 elsewhere
// The system ANSI code page (GetACP; 0 elsewhere) and whether one code point (UTF-32) goes through it unchanged: a
// WideCharToMultiByte round trip without best-fit (the engine narrows every typed WM_CHAR that way). True for all when the
// code page is UTF-8 and everywhere but Windows.
unsigned ui_ansi_code_page();
bool ui_ansi_keeps(unsigned cp);

}  // namespace plat
