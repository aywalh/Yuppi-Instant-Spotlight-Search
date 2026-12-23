// What the installer does to the PC. Everything stays inside the user's profile, so no admin rights.
#pragma once
#include <string>

struct Installed {
    bool there = false;
    unsigned long long version = 0; // comparable
    std::wstring name;              // "0.3.1"
};

Installed installed();
Installed inside();                                  // the version this setup carries
bool autostart(bool fresh);                          // what the check box should show
std::wstring hotkey();
unsigned long long data_size();                      // search index and settings, in bytes

enum class Result { Ok, Running, NoAccess };
Result install(bool with_windows);
Result uninstall(bool data_too);
void note_version();                                 // after Yuppi updated itself: correct the entry in Windows' app list
bool open_yuppi();
void remove_self();                                  // last call before exit after an uninstall
const wchar_t* T(const wchar_t* de, const wchar_t* en);
