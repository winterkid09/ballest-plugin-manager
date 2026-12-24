#include "gameusersettings.hpp"

#include <windows.h>

#include <cctype>
#include <cstdlib>
#include <fstream>
#include <map>
#include <string>

namespace gameusersettings {
namespace {

std::wstring IniPath() {
    wchar_t buf[MAX_PATH];
    const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH);
    std::wstring dir = n ? std::wstring(buf, n) : L".";
    return dir + L"\\Ballest\\Saved\\Config\\Windows\\GameUserSettings.ini";
}

std::string Trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

// A plain line scan for "Key=Value" lines, ignoring section headers ("[...]") and comments (";"). The last value of
// a repeated key wins, as Unreal's own ini parser does. No section-name assumption: the file is small and flat
// enough that scanning every line for the few keys we want is simpler and more robust than parsing sections.
// Only read again once the file has changed (a plugin asks every second). Game thread only.
const std::map<std::string, std::string>& ReadKeys() {
    static std::map<std::string, std::string> values;
    static WIN32_FILE_ATTRIBUTE_DATA read{};
    const std::wstring path = IniPath();
    WIN32_FILE_ATTRIBUTE_DATA now{};
    const bool there = GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &now) != FALSE;
    if (there && CompareFileTime(&now.ftLastWriteTime, &read.ftLastWriteTime) == 0 && now.nFileSizeLow == read.nFileSizeLow) return values;
    read = now;
    values.clear();
    if (!there) return values;
    std::ifstream in(path.c_str());
    if (!in) read = {};         // the game has it open: read it next time
    for (std::string line; std::getline(in, line);) {
        const std::string trimmed = Trim(line);
        if (trimmed.empty() || trimmed[0] == '[' || trimmed[0] == ';') continue;
        const size_t eq = trimmed.find('=');
        if (eq == std::string::npos) continue;
        values[Trim(trimmed.substr(0, eq))] = Trim(trimmed.substr(eq + 1));
    }
    return values;
}

}  // namespace

bool FrameRateLimit(double& fps) {
    fps = 0;
    const auto& values = ReadKeys();
    const auto it = values.find("FrameRateLimit");
    if (it == values.end()) return false;
    char* end = nullptr;
    const double parsed = std::strtod(it->second.c_str(), &end);
    if (end == it->second.c_str()) return false;
    fps = parsed;
    return true;
}

bool Resolution(int& width, int& height) {
    width = height = 0;
    const auto& values = ReadKeys();
    const auto x = values.find("ResolutionSizeX");
    const auto y = values.find("ResolutionSizeY");
    if (x == values.end() || y == values.end()) return false;
    const int w = std::atoi(x->second.c_str());
    const int h = std::atoi(y->second.c_str());
    if (w <= 0 || h <= 0) return false;
    width = w;
    height = h;
    return true;
}

}  // namespace gameusersettings
