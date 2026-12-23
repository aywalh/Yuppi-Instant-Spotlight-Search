// What the right-click menu does to files. The blocking ones belong on a thread of their own with COM (STA).
#pragma once
#include <windows.h>
#include <string>

bool delete_item(HWND owner, const std::wstring& path, bool for_good);               // Windows asks before anything is gone for good
std::wstring rename_item(HWND owner, const std::wstring& path, const std::wstring& name); // new path, empty if it did not happen
void copy_file(HWND owner, const std::wstring& path, bool cut);                      // for pasting in Explorer
void open_with(HWND owner, const std::wstring& path);
void open_terminal(const std::wstring& folder);
void show_properties(const std::wstring& path);                                      // needs the caller's message loop
void dark_menus();
