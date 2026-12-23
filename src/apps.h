// Installed apps (Start menu + Store), their matching, and how often things were opened.
#pragma once
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

struct App {
    std::wstring name;
    std::wstring folded;
    std::wstring target;   // "shell:AppsFolder\<id>", usable with ShellExecute and SHCreateItem*
};

std::wstring fold(std::wstring_view s);          // lower-case, any language
std::vector<App> list_apps();                    // needs COM on the calling thread
int match_name(std::wstring_view name, std::wstring_view folded, std::wstring_view folded_query); // 0 = no match

class Usage {
public:
    void load(std::wstring file);
    void bump(const std::wstring& target);
    int count(const std::wstring& target) const;
private:
    std::wstring file_;
    std::unordered_map<std::wstring, int> n_;
};
