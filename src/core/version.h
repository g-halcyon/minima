// version.h — Minima's version, and comparing it with a release tag. Keep in step with
// src/app.rc, installer/minima.iss and scripts/install.ps1.
#pragma once

#include <cstdlib>
#include <string>

namespace minima {

inline const wchar_t* const kMinimaVersion = L"1.1.0";
inline const wchar_t* const kMinimaRepo = L"g-halcyon/minima";

/// True if `tag` ("v1.2.0" or "1.2") names a later version than `current`. Anything that
/// doesn't start like a version is never "newer".
inline bool IsNewerVersion(const std::wstring& tag, const std::wstring& current) {
    auto parse = [](const std::wstring& s, int out[3]) {
        size_t i = !s.empty() && (s[0] == L'v' || s[0] == L'V') ? 1 : 0;
        if (i >= s.size() || s[i] < L'0' || s[i] > L'9') return false;
        for (int n = 0; n < 3; n++) {
            out[n] = 0;
            while (i < s.size() && s[i] >= L'0' && s[i] <= L'9' && out[n] < 100000) out[n] = out[n] * 10 + (s[i++] - L'0');
            if (i < s.size() && s[i] == L'.') i++;
            else i = s.size();
        }
        return true;
    };
    int a[3], b[3];
    if (!parse(tag, a) || !parse(current, b)) return false;
    for (int n = 0; n < 3; n++)
        if (a[n] != b[n]) return a[n] > b[n];
    return false;
}

} // namespace minima
