#include "apps.h"
#include <windows.h>
#include <shlobj.h>
#include <wrl/client.h>
#include <algorithm>
#include <cwctype>
#include <filesystem>
#include <fstream>
using Microsoft::WRL::ComPtr;

std::wstring fold(std::wstring_view s) {
    if (s.empty()) return {};
    std::wstring out(s.size(), 0); // LCMAP_LOWERCASE never changes the length
    LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE, s.data(), int(s.size()), out.data(), int(out.size()), nullptr, nullptr, 0);
    return out;
}

std::vector<App> list_apps() {
    std::vector<App> apps;
    ComPtr<IShellItem> folder;
    ComPtr<IEnumShellItems> items;
    if (FAILED(SHGetKnownFolderItem(FOLDERID_AppsFolder, KF_FLAG_DEFAULT, nullptr, IID_PPV_ARGS(&folder))) ||
        FAILED(folder->BindToHandler(nullptr, BHID_EnumItems, IID_PPV_ARGS(&items)))) return apps;
    for (ComPtr<IShellItem> it; items->Next(1, &it, nullptr) == S_OK; it.Reset()) {
        PWSTR name = nullptr, id = nullptr;
        if (SUCCEEDED(it->GetDisplayName(SIGDN_NORMALDISPLAY, &name)) &&
            SUCCEEDED(it->GetDisplayName(SIGDN_PARENTRELATIVEPARSING, &id)))
            apps.push_back({name, fold(name), std::wstring(L"shell:AppsFolder\\") + id});
        CoTaskMemFree(name);
        CoTaskMemFree(id);
    }
    return apps;
}

static int match_term(std::wstring_view name, std::wstring_view f, std::wstring_view t) {
    if (f == t) return 1000;
    if (f.starts_with(t)) return 800;
    auto starts_word = [&](size_t i) {
        return i == 0 || !iswalnum(f[i - 1]) || (iswupper(name[i]) && iswlower(name[i - 1]));
    };
    bool found = false;
    for (size_t p = f.find(t); p != f.npos; p = f.find(t, p + 1)) {
        if (starts_word(p)) return 600;
        found = true;
    }
    if (t.size() > 1) { // initials: "vsc" -> Visual Studio Code
        std::wstring ini;
        for (size_t i = 0; i < f.size(); i++)
            if (iswalnum(f[i]) && starts_word(i)) ini += f[i];
        if (ini.starts_with(t)) return 500;
    }
    return found ? 300 : 0;
}

int match_name(std::wstring_view name, std::wstring_view f, std::wstring_view q) {
    int len = int(std::min<size_t>(f.size(), 99));
    if (int whole = match_term(name, f, q)) return whole + 100 - len;
    int worst = 0;
    for (size_t i = 0; i < q.size();) {
        size_t e = std::min(q.find(L' ', i), q.size());
        if (e > i) {
            int s = match_term(name, f, q.substr(i, e - i));
            if (!s) return 0;
            worst = worst ? std::min(worst, s) : s;
        }
        i = e + 1;
    }
    return worst ? worst + 100 - len : 0;
}

void Usage::load(std::wstring file) {
    file_ = std::move(file);
    std::ifstream in(std::filesystem::path(file_), std::ios::binary);
    for (std::string line; std::getline(in, line);) {
        size_t tab = line.find('\t');
        if (tab == line.npos) continue;
        int len = MultiByteToWideChar(CP_UTF8, 0, line.data() + tab + 1, int(line.size() - tab - 1), nullptr, 0);
        std::wstring w(len, 0);
        MultiByteToWideChar(CP_UTF8, 0, line.data() + tab + 1, int(line.size() - tab - 1), w.data(), len);
        if (int n = atoi(line.c_str()); n > 0) n_[w] = n;
    }
}

void Usage::bump(const std::wstring& target) {
    n_[target]++;
    std::wstring tmp = file_ + L".tmp";
    {
        std::ofstream out(std::filesystem::path(tmp), std::ios::binary);
        for (auto& [t, n] : n_) {
            int len = WideCharToMultiByte(CP_UTF8, 0, t.data(), int(t.size()), nullptr, 0, nullptr, nullptr);
            std::string u(len, 0);
            WideCharToMultiByte(CP_UTF8, 0, t.data(), int(t.size()), u.data(), len, nullptr, nullptr);
            out << n << '\t' << u << '\n';
        }
        if (!out.flush()) return;
    }
    MoveFileExW(tmp.c_str(), file_.c_str(), MOVEFILE_REPLACE_EXISTING);
}

int Usage::count(const std::wstring& target) const {
    auto it = n_.find(target);
    return it == n_.end() ? 0 : it->second;
}
