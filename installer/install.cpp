#include "install.h"
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <wrl/client.h>
#include <filesystem>
#include <vector>
namespace fs = std::filesystem;
using Microsoft::WRL::ComPtr;

#define WIDEN2(x) L##x
#define WIDEN(x) WIDEN2(x)
constexpr wchar_t kRun[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kApps[] = L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\Yuppi";

const wchar_t* T(const wchar_t* de, const wchar_t* en) {
    static const bool german = PRIMARYLANGID(GetUserDefaultUILanguage()) == LANG_GERMAN;
    return german ? de : en;
}

static fs::path known(REFKNOWNFOLDERID id) {
    PWSTR p = nullptr;
    fs::path out;
    if (SUCCEEDED(SHGetKnownFolderPath(id, KF_FLAG_CREATE, nullptr, &p))) out = p;
    CoTaskMemFree(p);
    return out;
}
// Not Program Files: Yuppi replaces its own exe when it updates.
static fs::path home() { static const fs::path p = known(FOLDERID_LocalAppData) / L"Programs\\Yuppi"; return p; }
static fs::path data() { static const fs::path p = known(FOLDERID_LocalAppData) / L"Yuppi"; return p; }
static fs::path app() { return home() / L"yuppi.exe"; }
static fs::path keeper() { return home() / L"YuppiSetup.exe"; } // stays behind for updates and removal
static fs::path shortcut() { return known(FOLDERID_Programs) / L"Yuppi.lnk"; }

static fs::path self() {
    std::wstring p(32768, 0);
    p.resize(GetModuleFileNameW(nullptr, p.data(), DWORD(p.size())));
    return p;
}
static bool same(const fs::path& a, const fs::path& b) { std::error_code e; return fs::equivalent(a, b, e); }

static Installed describe(DWORD ms, DWORD ls) {
    return {true, (unsigned long long)ms << 32 | ls,
            std::to_wstring(HIWORD(ms)) + L"." + std::to_wstring(LOWORD(ms)) + L"." + std::to_wstring(HIWORD(ls))};
}

static Installed version_of(const fs::path& exe) {
    DWORD n = GetFileVersionInfoSizeW(exe.c_str(), nullptr);
    std::vector<BYTE> b(n);
    VS_FIXEDFILEINFO* v = nullptr;
    UINT len = 0;
    if (!n || !GetFileVersionInfoW(exe.c_str(), 0, n, b.data()) || !VerQueryValueW(b.data(), L"\\", reinterpret_cast<void**>(&v), &len)) return {};
    return describe(v->dwFileVersionMS, v->dwFileVersionLS);
}

Installed installed() { return version_of(app()); }
Installed inside() { return version_of(self()); }

static std::wstring run_value() {
    wchar_t v[1024];
    DWORD n = sizeof v;
    return RegGetValueW(HKEY_CURRENT_USER, kRun, L"Yuppi", RRF_RT_REG_SZ, nullptr, v, &n) ? L"" : v;
}
bool autostart(bool fresh) { return fresh || !run_value().empty(); }

std::wstring hotkey() {
    switch (GetPrivateProfileIntW(L"yuppi", L"hotkey", 0, (data() / L"settings.ini").c_str())) {
    case 1: return T(L"Strg+Leertaste", L"Ctrl+Space");
    case 2: return T(L"Strg+Umschalt+Leertaste", L"Ctrl+Shift+Space");
    case 3: return T(L"Alt+Umschalt+Leertaste", L"Alt+Shift+Space");
    }
    return T(L"Alt+Leertaste", L"Alt+Space");
}

// Only names Yuppi itself writes.
static std::vector<fs::path> data_files() {
    std::vector<fs::path> out;
    for (auto p : {L"index-*.yuppi*", L"changes.yuppi*", L"usage.tsv*", L"settings.ini"}) {
        WIN32_FIND_DATAW fd;
        HANDLE f = FindFirstFileW((data() / p).c_str(), &fd);
        if (f == INVALID_HANDLE_VALUE) continue;
        do if (!(fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) out.push_back(data() / fd.cFileName);
        while (FindNextFileW(f, &fd));
        FindClose(f);
    }
    return out;
}

unsigned long long data_size() {
    unsigned long long n = 0;
    std::error_code e;
    for (auto& f : data_files()) if (auto s = fs::file_size(f, e); !e) n += s;
    return n;
}

static bool quit_yuppi() {
    HWND w = FindWindowW(L"YuppiLauncher", nullptr);
    if (!w) return true;
    DWORD pid = 0;
    GetWindowThreadProcessId(w, &pid);
    HANDLE p = OpenProcess(SYNCHRONIZE, FALSE, pid);
    PostMessageW(w, WM_CLOSE, 0, 0); // same as yuppi.exe --quit; it saves its index first
    bool gone = false;
    if (p) {
        gone = WaitForSingleObject(p, 10000) == WAIT_OBJECT_0;
        CloseHandle(p);
    } else for (int i = 0; i < 100 && !gone; i++) { Sleep(100); gone = !IsWindow(w); }
    return gone;
}

static fs::path plus(fs::path p, const wchar_t* end) { return p += end; }

static bool erase(const fs::path& p) { // a scanner may hold a file for a moment
    for (int i = 0; i < 30; i++) {
        if (DeleteFileW(p.c_str())) return true;
        DWORD e = GetLastError();
        if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) return true;
        Sleep(100);
    }
    return false;
}

static bool write_file(const fs::path& p, const void* data, DWORD size) {
    HANDLE f = CreateFileW(p.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return false;
    DWORD n = 0;
    bool ok = WriteFile(f, data, size, &n, nullptr) && n == size && FlushFileBuffers(f);
    CloseHandle(f);
    return ok;
}

// p.new takes the place of p. A running exe can be renamed, just not overwritten. Puts the old one back if that fails.
static bool swap_in(const fs::path& p) {
    auto fresh = plus(p, L".new"), old = plus(p, L".old");
    bool had = GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES;
    if (had && !MoveFileExW(p.c_str(), old.c_str(), MOVEFILE_REPLACE_EXISTING)) return false;
    if (!MoveFileExW(fresh.c_str(), p.c_str(), 0)) {
        if (had) MoveFileExW(old.c_str(), p.c_str(), 0);
        return false;
    }
    DeleteFileW(old.c_str());
    return true;
}

static void set(const wchar_t* key, const wchar_t* name, const std::wstring& v) {
    RegSetKeyValueW(HKEY_CURRENT_USER, key, name, REG_SZ, v.c_str(), DWORD((v.size() + 1) * 2));
}
static void set(const wchar_t* key, const wchar_t* name, DWORD v) { RegSetKeyValueW(HKEY_CURRENT_USER, key, name, REG_DWORD, &v, sizeof v); }

static void make_shortcut() {
    ComPtr<IShellLinkW> l;
    ComPtr<IPersistFile> f;
    if (FAILED(CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&l)))) return;
    l->SetPath(app().c_str());
    l->SetWorkingDirectory(home().c_str());
    l->SetDescription(T(L"Apps, Dateien und Ordner finden", L"Find apps, files and folders"));
    if (SUCCEEDED(l.As(&f))) f->Save(shortcut().c_str(), TRUE);
}

void note_version() {
    if (auto v = installed(); v.there && !RegGetValueW(HKEY_CURRENT_USER, kApps, L"DisplayName", RRF_RT_REG_SZ, nullptr, nullptr, nullptr))
        set(kApps, L"DisplayVersion", v.name);
}

Result install(bool with_windows) {
    HRSRC r = FindResourceW(nullptr, L"YUPPI", RT_RCDATA);
    if (!r) return Result::NoAccess;
    quit_yuppi(); // if it can't be closed, renaming its exe still works
    std::error_code e;
    fs::create_directories(home(), e);
    if (!write_file(plus(app(), L".new"), LockResource(LoadResource(nullptr, r)), SizeofResource(nullptr, r)) || !swap_in(app())) {
        DeleteFileW(plus(app(), L".new").c_str());
        return Result::NoAccess;
    }
    if (!same(self(), keeper()) && (!CopyFileW(self().c_str(), plus(keeper(), L".new").c_str(), FALSE) || !swap_in(keeper()))) return Result::NoAccess;
    DeleteFileW((keeper().wstring() + L":Zone.Identifier").c_str()); // the user already agreed to run it

    make_shortcut();
    if (with_windows) set(kRun, L"Yuppi", L"\"" + app().wstring() + L"\" --background");
    else RegDeleteKeyValueW(HKEY_CURRENT_USER, kRun, L"Yuppi");

    std::wstring me = L"\"" + keeper().wstring() + L"\" --uninstall";
    set(kApps, L"DisplayName", L"Yuppi");
    set(kApps, L"DisplayVersion", inside().name);
    set(kApps, L"DisplayIcon", app().wstring());
    set(kApps, L"Publisher", L"aywalh");
    set(kApps, L"URLInfoAbout", L"https://github.com/aywalh/yuppi");
    set(kApps, L"InstallLocation", home().wstring());
    set(kApps, L"UninstallString", me);
    set(kApps, L"QuietUninstallString", me + L" /S");
    set(kApps, L"EstimatedSize", DWORD((fs::file_size(app(), e) + fs::file_size(keeper(), e)) / 1024));
    set(kApps, L"NoModify", 1);
    set(kApps, L"NoRepair", 1);
    return Result::Ok;
}

static fs::path g_leftover; // this exe, once it has been moved out of the way

Result uninstall(bool data_too) {
    if (!quit_yuppi()) return Result::Running;
    for (auto end : {L".new", L".old", L""}) if (!erase(plus(app(), end))) return Result::NoAccess;
    DeleteFileW(shortcut().c_str());
    if (_wcsnicmp(run_value().c_str(), (L"\"" + app().wstring() + L"\"").c_str(), app().wstring().size() + 2) == 0) // a portable copy keeps its own
        RegDeleteKeyValueW(HKEY_CURRENT_USER, kRun, L"Yuppi");
    if (data_too) {
        for (auto& f : data_files()) erase(f);
        RemoveDirectoryW(data().c_str()); // only if nothing else is in there
    }
    RegDeleteKeyW(HKEY_CURRENT_USER, kApps);
    for (auto end : {L".new", L".old"}) erase(plus(keeper(), end));
    if (same(self(), keeper())) {
        // A running exe can't be deleted, but it can be moved out of the folder.
        g_leftover = fs::temp_directory_path() / (L"YuppiSetup-" + std::to_wstring(GetCurrentProcessId()) + L".exe");
        if (!MoveFileExW(keeper().c_str(), g_leftover.c_str(), 0)) g_leftover = keeper();
    } else erase(keeper());
    RemoveDirectoryW(home().c_str());
    return Result::Ok;
}

void remove_self() {
    if (g_leftover.empty()) return;
    wchar_t sys[MAX_PATH];
    GetSystemDirectoryW(sys, MAX_PATH);
    std::wstring cmd = std::wstring(L"\"") + sys + L"\\cmd.exe\" /d /c ping -n 3 127.0.0.1 >nul & del /f /q \"" + g_leftover.wstring() + L"\"";
    if (g_leftover == keeper()) cmd += L" & rmdir \"" + home().wstring() + L"\"";
    STARTUPINFOW si{sizeof si};
    PROCESS_INFORMATION pi{};
    if (CreateProcessW((std::wstring(sys) + L"\\cmd.exe").c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, sys, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
}

bool open_yuppi() {
    SHELLEXECUTEINFOW x{sizeof x};
    auto exe = app();
    x.lpFile = exe.c_str();
    x.lpParameters = L"--restarted"; // waits for an old one that is still saving
    x.nShow = SW_SHOWNORMAL;
    return ShellExecuteExW(&x);
}
