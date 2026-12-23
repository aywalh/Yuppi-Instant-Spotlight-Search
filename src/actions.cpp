#include "actions.h"
#include <shellapi.h>
#include <shlobj.h>
#include <wrl/client.h>
#include <filesystem>
using Microsoft::WRL::ComPtr;

static ComPtr<IFileOperation> operation(HWND owner, const std::wstring& path, ComPtr<IShellItem>& item, DWORD flags = FOF_ALLOWUNDO | FOFX_ADDUNDORECORD) {
    ComPtr<IFileOperation> op;
    if (FAILED(SHCreateItemFromParsingName(path.c_str(), nullptr, IID_PPV_ARGS(&item))) ||
        FAILED(CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&op)))) return {};
    op->SetOwnerWindow(owner);
    // Never deletes for good without asking: drives without a recycle bin bring up Windows' own warning.
    if (FAILED(op->SetOperationFlags(flags | FOF_WANTNUKEWARNING))) return {};
    return op;
}

static bool perform(IFileOperation* op) {
    BOOL aborted = FALSE;
    return SUCCEEDED(op->PerformOperations()) && SUCCEEDED(op->GetAnyOperationsAborted(&aborted)) && !aborted;
}

bool delete_item(HWND owner, const std::wstring& path, bool for_good) {
    ComPtr<IShellItem> item;
    auto op = for_good ? operation(owner, path, item, 0) : operation(owner, path, item);
    return op && SUCCEEDED(op->DeleteItem(item.Get(), nullptr)) && perform(op.Get()) &&
           GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES;
}

std::wstring rename_item(HWND owner, const std::wstring& path, const std::wstring& name) {
    ComPtr<IShellItem> item;
    auto op = operation(owner, path, item);
    if (!op || FAILED(op->RenameItem(item.Get(), name.c_str(), nullptr)) || !perform(op.Get())) return {};
    std::wstring to = (std::filesystem::path(path).parent_path() / name).native();
    return GetFileAttributesW(to.c_str()) == INVALID_FILE_ATTRIBUTES ? L"" : to;
}

void copy_file(HWND owner, const std::wstring& path, bool cut) {
    size_t bytes = sizeof(DROPFILES) + (path.size() + 2) * sizeof(wchar_t); // list ends with two zeros
    HGLOBAL files = GlobalAlloc(GHND, bytes), effect = GlobalAlloc(GHND, sizeof(DWORD));
    if (files && effect && OpenClipboard(owner)) {
        auto* d = static_cast<DROPFILES*>(GlobalLock(files));
        d->pFiles = sizeof(DROPFILES);
        d->fWide = TRUE;
        memcpy(d + 1, path.c_str(), path.size() * sizeof(wchar_t));
        GlobalUnlock(files);
        *static_cast<DWORD*>(GlobalLock(effect)) = cut ? DROPEFFECT_MOVE : DROPEFFECT_COPY;
        GlobalUnlock(effect);
        EmptyClipboard();
        if (SetClipboardData(CF_HDROP, files)) files = nullptr; // the clipboard owns it now
        if (SetClipboardData(RegisterClipboardFormatW(CFSTR_PREFERREDDROPEFFECT), effect)) effect = nullptr;
        CloseClipboard();
    }
    GlobalFree(files);
    GlobalFree(effect);
}

void open_with(HWND owner, const std::wstring& path) {
    OPENASINFO i{path.c_str(), nullptr, OAIF_EXEC | OAIF_ALLOW_REGISTRATION};
    SHOpenWithDialog(owner, &i);
}

void open_terminal(const std::wstring& folder) {
    for (auto [exe, args] : {std::pair(L"wt.exe", L"-d ."), std::pair(L"powershell.exe", L"")}) {
        SHELLEXECUTEINFOW x{sizeof x};
        x.fMask = SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
        x.lpFile = exe;
        x.lpParameters = args;
        x.lpDirectory = folder.c_str();
        x.nShow = SW_SHOWNORMAL;
        if (ShellExecuteExW(&x)) return;
    }
}

void show_properties(const std::wstring& path) { SHObjectProperties(nullptr, SHOP_FILEPATH, path.c_str(), nullptr); }

void dark_menus() {
    // Undocumented, but what Explorer and Notepad use; without it the menus just stay light.
    if (HMODULE ux = LoadLibraryExW(L"uxtheme.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32))
        if (auto set = reinterpret_cast<int(WINAPI*)(int)>(GetProcAddress(ux, MAKEINTRESOURCEA(135)))) set(2); // force dark
}
