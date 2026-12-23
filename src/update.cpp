#include "update.h"
#include <windows.h>
#include <bcrypt.h>
#include <winhttp.h>
#include <winrt/Windows.Data.Json.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <vector>
namespace fs = std::filesystem;
namespace json = winrt::Windows::Data::Json;

#define WIDEN2(x) L##x
#define WIDEN(x) WIDEN2(x)
// By number, so renaming the repo never cuts off installed copies.
static constexpr wchar_t kLatest[] = L"https://api.github.com/repositories/1508115464/releases/latest";
static constexpr size_t kMaxDownload = 64 << 20;

struct HttpClose { void operator()(void* h) const { WinHttpCloseHandle(h); } };
using Http = std::unique_ptr<void, HttpClose>;

static std::optional<std::string> get(std::wstring url, const wchar_t* accept) {
    // Only needed while the repo is private.
    wchar_t token[256] = {};
    if (GetEnvironmentVariableW(L"YUPPI_GITHUB_TOKEN", token, 256) >= 256) token[0] = 0;

    Http session(WinHttpOpen(L"yuppi/" WIDEN(YUPPI_VERSION), WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, nullptr, nullptr, 0));
    if (!session) return {};
    WinHttpSetTimeouts(session.get(), 10000, 10000, 15000, 30000);
    for (int hop = 0; hop < 5; hop++) {
        wchar_t host[256], path[4096];
        URL_COMPONENTS c{sizeof c};
        c.lpszHostName = host; c.dwHostNameLength = 256;
        c.lpszUrlPath = path; c.dwUrlPathLength = 4096;
        if (!WinHttpCrackUrl(url.c_str(), 0, 0, &c) || c.nScheme != INTERNET_SCHEME_HTTPS) return {};
        Http conn(WinHttpConnect(session.get(), host, c.nPort, 0));
        if (!conn) return {};
        Http req(WinHttpOpenRequest(conn.get(), L"GET", path, nullptr, nullptr, nullptr, WINHTTP_FLAG_SECURE));
        if (!req) return {};
        // Redirects are followed by hand so the token never leaves api.github.com.
        DWORD off = WINHTTP_DISABLE_REDIRECTS;
        WinHttpSetOption(req.get(), WINHTTP_OPTION_DISABLE_FEATURE, &off, sizeof off);
        std::wstring head = std::wstring(L"Accept: ") + accept;
        if (token[0] && !wcscmp(host, L"api.github.com")) head += std::wstring(L"\r\nAuthorization: Bearer ") + token;
        DWORD status = 0, size = sizeof status;
        if (!WinHttpSendRequest(req.get(), head.c_str(), DWORD(-1), nullptr, 0, 0, 0) ||
            !WinHttpReceiveResponse(req.get(), nullptr) ||
            !WinHttpQueryHeaders(req.get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &status, &size, nullptr)) return {};
        if (status >= 301 && status <= 308) {
            wchar_t next[4096];
            size = sizeof next;
            if (!WinHttpQueryHeaders(req.get(), WINHTTP_QUERY_LOCATION, nullptr, next, &size, nullptr)) return {};
            url = next;
            continue;
        }
        if (status != 200) return {};
        std::string body;
        std::vector<char> buf(64 << 10);
        for (DWORD n = 0;;) {
            if (!WinHttpReadData(req.get(), buf.data(), DWORD(buf.size()), &n)) return {};
            if (!n) return body;
            body.append(buf.data(), n);
            if (body.size() > kMaxDownload) return {};
        }
    }
    return {};
}

std::wstring sha256_hex(const std::string& data) {
    UCHAR h[32];
    if (BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, PUCHAR(data.data()), ULONG(data.size()), h, sizeof h) != 0) return {};
    std::wstring out;
    for (UCHAR b : h) { out += L"0123456789abcdef"[b >> 4]; out += L"0123456789abcdef"[b & 15]; }
    return out;
}

bool version_newer(std::wstring_view a, std::wstring_view b) {
    int x[3]{}, y[3]{};
    swscanf_s(std::wstring(a).c_str(), L"%d.%d.%d", &x[0], &x[1], &x[2]);
    swscanf_s(std::wstring(b).c_str(), L"%d.%d.%d", &y[0], &y[1], &y[2]);
    return std::lexicographical_compare(y, y + 3, x, x + 3);
}

Check check_update(Update& out) {
    auto body = get(kLatest, L"application/vnd.github+json");
    if (!body) return Check::Failed;
    try {
        auto rel = json::JsonObject::Parse(winrt::to_hstring(*body));
        std::wstring tag(rel.GetNamedString(L"tag_name"));
        if (tag.starts_with(L"v")) tag.erase(0, 1);
        if (!version_newer(tag, WIDEN(YUPPI_VERSION))) return Check::Current;
        for (auto v : rel.GetNamedArray(L"assets")) {
            auto a = v.GetObject();
            if (a.GetNamedString(L"name") != L"yuppi.exe") continue;
            std::wstring digest(a.GetNamedString(L"digest", L""));
            if (!digest.starts_with(L"sha256:")) return Check::Failed;
            out = {tag, std::wstring(a.GetNamedString(L"url")), digest.substr(7)};
            return Check::Newer;
        }
    } catch (const winrt::hresult_error&) {}
    return Check::Failed;
}

std::wstring exe_path() {
    std::wstring p(32768, 0);
    p.resize(GetModuleFileNameW(nullptr, p.data(), DWORD(p.size())));
    return p;
}

bool install_update(const Update& u) {
    // ponytail: the hash comes from GitHub like the file does, so it proves integrity, not authorship. Sign the exe for that.
    auto data = get(u.url, L"application/octet-stream");
    if (!data || sha256_hex(*data) != u.sha256) return false;
    std::wstring exe = exe_path(), fresh = exe + L".new", old = exe + L".old";
    {
        std::ofstream f(fs::path(fresh), std::ios::binary);
        f.write(data->data(), std::streamsize(data->size()));
        if (!f.flush()) return false;
    }
    // A running exe can be renamed, just not overwritten.
    if (!MoveFileExW(exe.c_str(), old.c_str(), MOVEFILE_REPLACE_EXISTING)) return false;
    if (MoveFileExW(fresh.c_str(), exe.c_str(), 0)) return true;
    MoveFileExW(old.c_str(), exe.c_str(), 0);
    return false;
}

void clean_old_update() { DeleteFileW((exe_path() + L".old").c_str()); }
