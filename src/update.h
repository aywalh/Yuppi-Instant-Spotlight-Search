// Self-update from GitHub Releases.
#pragma once
#include <string>

struct Update {
    std::wstring version, url, sha256;
};

enum class Check { Newer, Current, Failed };

Check check_update(Update& out);               // blocking
bool install_update(const Update& u);          // blocking; swaps the exe, caller restarts
void clean_old_update();                       // removes the exe a previous update left behind
bool version_newer(std::wstring_view a, std::wstring_view b); // a > b
std::wstring sha256_hex(const std::string& data);
std::wstring exe_path();
