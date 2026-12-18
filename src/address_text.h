#pragma once
#include <cstdint>
#include <cwchar>
#include <cwctype>
#include <string>

// "%20" etc. decoded as UTF-8; the text unchanged if it isn't valid.
inline std::wstring PercentDecoded(const std::wstring& text) {
    auto hex = [](wchar_t c) -> int {
        if (c >= L'0' && c <= L'9') return c - L'0';
        if (c >= L'a' && c <= L'f') return c - L'a' + 10;
        if (c >= L'A' && c <= L'F') return c - L'A' + 10;
        return -1;
    };
    std::wstring out;
    for (size_t i = 0; i < text.size();) {
        if (text[i] != L'%') {
            out += text[i++];
            continue;
        }
        // A run of %XX: one UTF-8 sequence or more.
        std::string bytes;
        while (i + 2 < text.size() && text[i] == L'%' && hex(text[i + 1]) >= 0 && hex(text[i + 2]) >= 0) {
            bytes += (char)(hex(text[i + 1]) * 16 + hex(text[i + 2]));
            i += 3;
        }
        if (bytes.empty()) {
            out += text[i++];
            continue;
        }
        for (size_t j = 0; j < bytes.size();) {
            unsigned char c = (unsigned char)bytes[j];
            int n = c < 0x80 ? 0 : (c >> 5) == 6 ? 1 : (c >> 4) == 14 ? 2 : (c >> 3) == 30 ? 3 : -1;
            if (n < 0 || j + n >= bytes.size()) return text;
            uint32_t cp = n == 0 ? c : n == 1 ? (c & 0x1f) : n == 2 ? (c & 0x0f) : (c & 0x07);
            for (int k = 1; k <= n; k++) {
                unsigned char cc = (unsigned char)bytes[j + k];
                if ((cc >> 6) != 2) return text;
                cp = (cp << 6) | (cc & 0x3f);
            }
            if (cp < 0x20 || cp > 0x10ffff) return text;
            if (cp >= 0x10000) {
                cp -= 0x10000;
                out += (wchar_t)(0xd800 + (cp >> 10));
                out += (wchar_t)(0xdc00 + (cp & 0x3ff));
            } else {
                out += (wchar_t)cp;
            }
            j += n + 1;
        }
    }
    return out;
}

// A local file (file:///C:/a%20b/x.html, C:/a/x.html, file://server/share/x) as Windows writes its path:
// C:\a b\x.html, \\server\share\x. Empty if the text isn't one.
inline std::wstring FilePathOf(const std::wstring& text) {
    auto drive = [](const std::wstring& t, size_t at) {
        return t.size() >= at + 3 && iswalpha(t[at]) && t[at + 1] == L':' && (t[at + 2] == L'/' || t[at + 2] == L'\\');
    };
    std::wstring path;
    if (text.size() > 5 && _wcsnicmp(text.c_str(), L"file:", 5) == 0) {
        std::wstring rest = text.substr(5);
        rest = rest.substr(0, rest.find_first_of(L"?#"));
        if (rest.rfind(L"//", 0) == 0) {
            rest.erase(0, 2);
            // file://host/path: a share, unless the host is empty or this machine.
            size_t slash = rest.find(L'/');
            std::wstring host = rest.substr(0, slash);
            rest = slash == std::wstring::npos ? L"" : rest.substr(slash);
            if (!host.empty() && _wcsicmp(host.c_str(), L"localhost") != 0) rest = L"//" + host + rest;
        }
        if (rest.size() > 1 && rest[0] == L'/' && drive(rest, 1)) rest.erase(0, 1);  // /C:/ -> C:/
        path = PercentDecoded(rest);
    } else if (drive(text, 0)) {
        path = text;
    } else {
        return L"";
    }
    for (auto& c : path)
        if (c == L'/') c = L'\\';
    return path == L"\\" ? L"" : path;
}

// Dia alternates between "site / title" and a URL while the pointer moves over the field.
inline std::wstring SiteOf(std::wstring text) {
    while (!text.empty() && iswspace(text.back())) text.pop_back();
    while (!text.empty() && iswspace(text.front())) text.erase(0, 1);
    if (auto title = text.find(L" / "); title != std::wstring::npos) text.resize(title);
    // A local file has no site: its path instead.
    if (auto path = FilePathOf(text); !path.empty()) return path;
    if (text.find_first_of(L" \t\r\n") == std::wstring::npos) {
        auto scheme = text.find(L"://");
        bool address = scheme != std::wstring::npos || text.find_first_of(L".:") != std::wstring::npos ||
                       text.rfind(L"localhost", 0) == 0;
        if (scheme != std::wstring::npos) text.erase(0, scheme + 3);
        else if (text.rfind(L"//", 0) == 0) text.erase(0, 2), address = true;
        if (address) {
            text = text.substr(0, text.find_first_of(L"/?#"));
            if (auto at = text.find(L'@'); at != std::wstring::npos) text.erase(0, at + 1);
        }
    }
    if (text.rfind(L"www.", 0) == 0) text.erase(0, 4);
    return text;
}
