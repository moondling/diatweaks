#pragma once
// Pure URL / search query resolution & AppInstance redirection helpers for Floating New Tab
// (no WinUI or Windows headers beyond guiddef.h; unit-tested standalone).

#include <guiddef.h>

#include <cstdint>
#include <cwctype>
#include <functional>
#include <string>

namespace newtab {

inline std::wstring Trim(const std::wstring& in) {
    size_t a = 0, b = in.size();
    while (a < b && (std::iswspace(in[a]) || in[a] == L'\r' || in[a] == L'\n')) a++;
    while (b > a && (std::iswspace(in[b - 1]) || in[b - 1] == L'\r' || in[b - 1] == L'\n')) b--;
    return in.substr(a, b - a);
}

inline std::wstring LowerAscii(const std::wstring& s) {
    std::wstring out = s;
    for (auto& c : out)
        if (c >= L'A' && c <= L'Z') c = (wchar_t)(c - L'A' + L'a');
    return out;
}

inline bool StartsWithI(const std::wstring& s, const wchar_t* prefix) {
    size_t i = 0;
    for (; prefix[i]; i++) {
        if (i >= s.size()) return false;
        wchar_t a = s[i], b = prefix[i];
        if (a >= L'A' && a <= L'Z') a = (wchar_t)(a - L'A' + L'a');
        if (b >= L'A' && b <= L'Z') b = (wchar_t)(b - L'A' + L'a');
        if (a != b) return false;
    }
    return true;
}

inline std::wstring PercentEncodeQuery(const std::wstring& text) {
    static const wchar_t kHex[] = L"0123456789ABCDEF";
    auto emitByte = [](std::wstring& out, uint8_t b) {
        bool unreserved = (b >= 'A' && b <= 'Z') || (b >= 'a' && b <= 'z') || (b >= '0' && b <= '9') ||
                          b == '-' || b == '_' || b == '.' || b == '~';
        if (unreserved) {
            out.push_back((wchar_t)b);
        } else {
            out.push_back(L'%');
            out.push_back(kHex[b >> 4]);
            out.push_back(kHex[b & 0xF]);
        }
    };
    std::wstring out;
    out.reserve(text.size() * 2);
    for (size_t i = 0; i < text.size(); i++) {
        uint32_t cp = (uint16_t)text[i];
        if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < text.size()) {
            uint32_t lo = (uint16_t)text[i + 1];
            if (lo >= 0xDC00 && lo <= 0xDFFF) {
                cp = 0x10000 + (((cp - 0xD800) << 10) | (lo - 0xDC00));
                i++;
            }
        }
        if (cp < 0x80) {
            emitByte(out, (uint8_t)cp);
        } else if (cp < 0x800) {
            emitByte(out, (uint8_t)(0xC0 | (cp >> 6)));
            emitByte(out, (uint8_t)(0x80 | (cp & 0x3F)));
        } else if (cp < 0x10000) {
            emitByte(out, (uint8_t)(0xE0 | (cp >> 12)));
            emitByte(out, (uint8_t)(0x80 | ((cp >> 6) & 0x3F)));
            emitByte(out, (uint8_t)(0x80 | (cp & 0x3F)));
        } else {
            emitByte(out, (uint8_t)(0xF0 | (cp >> 18)));
            emitByte(out, (uint8_t)(0x80 | ((cp >> 12) & 0x3F)));
            emitByte(out, (uint8_t)(0x80 | ((cp >> 6) & 0x3F)));
            emitByte(out, (uint8_t)(0x80 | (cp & 0x3F)));
        }
    }
    return out;
}

inline bool IsValidPort(const std::wstring& s) {
    if (s.empty() || s.size() > 5) return false;
    int port = 0;
    for (wchar_t c : s) {
        if (c < L'0' || c > L'9') return false;
        port = port * 10 + (c - L'0');
    }
    return port >= 1 && port <= 65535;
}

inline bool IsIpv4(const std::wstring& host) {
    int parts = 0;
    size_t i = 0;
    while (i < host.size()) {
        if (parts >= 4) return false;
        size_t start = i;
        int val = 0;
        while (i < host.size() && host[i] >= L'0' && host[i] <= L'9') {
            val = val * 10 + (host[i] - L'0');
            if (val > 255) return false;
            i++;
        }
        if (i == start || i - start > 3) return false;
        parts++;
        if (i < host.size()) {
            if (host[i] != L'.') return false;
            i++;
            if (i == host.size()) return false;
        }
    }
    return parts == 4;
}

inline bool HasExplicitNavigationScheme(const std::wstring& s) {
    static const wchar_t* const kSchemes[] = {
        L"https://", L"http://", L"chrome://", L"dia://", L"file://", L"ftp://", L"about:", L"view-source:",
    };
    for (auto* p : kSchemes)
        if (StartsWithI(s, p)) return true;
    return false;
}

inline bool IsWindowsFilePath(const std::wstring& s) {
    return s.size() >= 3 && ((s[0] >= L'A' && s[0] <= L'Z') || (s[0] >= L'a' && s[0] <= L'z')) &&
           s[1] == L':' && (s[2] == L'\\' || s[2] == L'/');
}

// Formats a search query into a URL using a Chromium Preferences search template
// (e.g. "{google:baseURL}search?q={searchTerms}&..." or "https://duckduckgo.com/?q={searchTerms}")
// or a "%s" template. Falls back safely to Google if the template is empty or malformed.
inline std::wstring FormatSearchUrl(const std::wstring& templateUrl, const std::wstring& query) {
    const std::wstring encoded = PercentEncodeQuery(query);
    if (templateUrl.empty()) return L"https://www.google.com/search?q=" + encoded;

    std::wstring out = templateUrl;
    auto replaceAll = [](std::wstring& str, const std::wstring& from, const std::wstring& to) {
        size_t pos = 0;
        bool replaced = false;
        while ((pos = str.find(from, pos)) != std::wstring::npos) {
            str.replace(pos, from.size(), to);
            pos += to.size();
            replaced = true;
        }
        return replaced;
    };

    replaceAll(out, L"{google:baseURL}", L"https://www.google.com/");
    bool hasTerm = replaceAll(out, L"{searchTerms}", encoded);
    if (!hasTerm) hasTerm = replaceAll(out, L"%s", encoded);
    if (!hasTerm) return L"https://www.google.com/search?q=" + encoded;

    // Strip any remaining Chromium TemplateURL macros like {google:RLZ}, {inputEncoding}, etc.
    std::wstring cleaned;
    cleaned.reserve(out.size());
    for (size_t i = 0; i < out.size();) {
        if (out[i] == L'{') {
            size_t close = out.find(L'}', i + 1);
            if (close != std::wstring::npos) {
                i = close + 1;
                continue;
            }
        }
        cleaned.push_back(out[i++]);
    }
    // Collapse empty query parameters left by stripped macros (e.g. "&&", "?&", trailing "&").
    while (replaceAll(cleaned, L"&&", L"&")) {}
    replaceAll(cleaned, L"?&", L"?");
    while (!cleaned.empty() && (cleaned.back() == L'&' || cleaned.back() == L'?')) cleaned.pop_back();

    if (!StartsWithI(cleaned, L"https://") && !StartsWithI(cleaned, L"http://"))
        return L"https://www.google.com/search?q=" + encoded;
    return cleaned;
}

// Resolves omnibox input into a navigable URL (direct URL or formatted search URL).
// Returns empty string if input is whitespace-only.
inline std::wstring ResolveCommandBarInput(const std::wstring& rawInput, const std::wstring& searchTemplate = L"") {
    std::wstring s = Trim(rawInput);
    if (s.empty()) return L"";

    if (HasExplicitNavigationScheme(s)) return s;

    if (IsWindowsFilePath(s)) {
        std::wstring fileUrl = L"file:///";
        for (wchar_t c : s) fileUrl.push_back(c == L'\\' ? L'/' : c);
        return fileUrl;
    }

    // Any whitespace means it's a search query (not a bare URL).
    bool hasSpace = false;
    for (wchar_t c : s)
        if (std::iswspace(c)) { hasSpace = true; break; }
    if (hasSpace) return FormatSearchUrl(searchTemplate, s);

    // Split off authority (before first '/', '?', '#').
    size_t endAuth = s.find_first_of(L"/?#");
    std::wstring auth = endAuth == std::wstring::npos ? s : s.substr(0, endAuth);

    // Strip optional userinfo (user@host).
    if (size_t at = auth.rfind(L'@'); at != std::wstring::npos) auth = auth.substr(at + 1);
    if (auth.empty()) return FormatSearchUrl(searchTemplate, s);

    // IPv6 bracketed literal: [::1] or [::1]:3000
    if (auth.front() == L'[') {
        size_t close = auth.find(L']');
        if (close != std::wstring::npos && close > 1) {
            if (close + 1 == auth.size()) return L"http://" + s;
            if (auth[close + 1] == L':' && IsValidPort(auth.substr(close + 2))) return L"http://" + s;
        }
        return FormatSearchUrl(searchTemplate, s);
    }

    // Split optional :port.
    std::wstring host = auth;
    if (size_t colon = auth.rfind(L':'); colon != std::wstring::npos) {
        std::wstring port = auth.substr(colon + 1);
        if (!IsValidPort(port)) return FormatSearchUrl(searchTemplate, s);
        host = auth.substr(0, colon);
    }
    if (host.empty()) return FormatSearchUrl(searchTemplate, s);

    std::wstring lowHost = LowerAscii(host);
    if (lowHost == L"localhost") return L"http://" + s;
    if (IsIpv4(host)) return L"http://" + s;

    // Bare domain: must contain a dot, valid hostname labels, and an alphabetic (or xn--) TLD of length >= 2.
    size_t lastDot = host.rfind(L'.');
    if (lastDot == std::wstring::npos || lastDot == 0 || lastDot + 1 >= host.size())
        return FormatSearchUrl(searchTemplate, s);
    if (host.front() == L'.' || host.find(L"..") != std::wstring::npos)
        return FormatSearchUrl(searchTemplate, s);

    for (wchar_t c : host) {
        bool ok = (c >= L'a' && c <= L'z') || (c >= L'A' && c <= L'Z') ||
                  (c >= L'0' && c <= L'9') || c == L'-' || c == L'.' || c >= 0x80;
        if (!ok) return FormatSearchUrl(searchTemplate, s);
    }
    std::wstring tld = lowHost.substr(lastDot + 1);
    bool validTld = false;
    if (tld.size() >= 2) {
        if (tld.rfind(L"xn--", 0) == 0 && tld.size() > 4) {
            validTld = true;
        } else {
            validTld = true;
            for (wchar_t c : tld)
                if (!(c >= L'a' && c <= L'z')) { validTld = false; break; }
        }
    }
    if (!validTld) return FormatSearchUrl(searchTemplate, s);

    return L"https://" + s;
}

// ---- Windows App SDK AppInstance redirection (what a second `Dia.exe <url>` does to hand its URL over)
// A second Dia.exe finds the running instance under the AppInstance key "Arc" and calls
// RedirectActivationToAsync, which (WindowsAppSDK release/2.0, dev/AppLifecycle) writes a named
// "<module>_<pid>_RedirectionRequest_{GUID}" mapping holding an encoded launch URI, queues the GUID in
// "<module>_<pid>_RedirectionQueue" under "<module>_<pid>_Mutex" and sets "<module>_<pid>_ActivatedEvent".
// Dia then opens the URL through its own launch handler. These helpers rebuild those pieces so Dia can
// send the same request to itself without starting a second Dia.exe (~0.5 s).

// AppInstance's named-object prefix: ComputeAppId() in Association.cpp, i.e. "App." + std::hash of the
// lowercased exe path in hex.
inline std::wstring WinAppSdkAppId(const std::wstring& exePath) {
    std::wstring seed = exePath;
    for (auto& c : seed) c = (wchar_t)std::towlower(c);
    uint64_t hash = (uint64_t)std::hash<std::wstring>{}(seed);
    static const wchar_t kHex[] = L"0123456789abcdef";
    std::wstring hex;
    do {
        hex.insert(hex.begin(), kHex[hash & 0xF]);
        hash >>= 4;
    } while (hash);
    return L"App." + hex;
}

// LaunchActivatedEventArgs::Serialize(): the launch arguments are the full command line,
// as `"<exe>" "<url>"`, exactly what a second Dia.exe started with that URL sends.
inline std::wstring BuildLaunchRedirectUri(const std::wstring& exePath, const std::wstring& url) {
    std::wstring cmdLine = L"\"" + exePath + L"\" \"" + url + L"\"";
    return L"ms-encodedlaunch:App?ContractId=Windows.Launch&Arguments=" + PercentEncodeQuery(cmdLine);
}

// RedirectionRequestQueue's shared memory, after SharedMemory's leading size_t: a head offset (size_t),
// then kRedirectionQueueItems items. Offsets count from the start of that data; 0 means none.
struct RedirectionQueueItem {
    bool inUse;
    size_t next;
    GUID id;
};
static_assert(sizeof(RedirectionQueueItem) == 32, "matches WindowsAppSDK x64 QueueItem");
constexpr size_t kRedirectionQueueItems = 4096;
constexpr size_t kRedirectionQueueDataSize = sizeof(size_t) + sizeof(RedirectionQueueItem) * kRedirectionQueueItems;

// RedirectionRequestQueue::Enqueue on the queue's data (the caller holds the instance's mutex).
// False when the queue is full or its links are damaged.
inline bool RedirectionQueueEnqueue(void* data, const GUID& id) {
    auto* base = static_cast<uint8_t*>(data);
    auto* items = reinterpret_cast<RedirectionQueueItem*>(base + sizeof(size_t));
    auto valid = [&](size_t off) {
        return off >= sizeof(size_t) && off < kRedirectionQueueDataSize &&
               (off - sizeof(size_t)) % sizeof(RedirectionQueueItem) == 0;
    };
    RedirectionQueueItem* item = nullptr;
    for (size_t i = 0; i < kRedirectionQueueItems; i++)
        if (!items[i].inUse) { item = &items[i]; break; }
    if (!item) return false;
    size_t itemOff = (size_t)(reinterpret_cast<uint8_t*>(item) - base);
    size_t& head = *reinterpret_cast<size_t*>(base);
    if (head == 0) {
        head = itemOff;
    } else {
        if (!valid(head)) return false;
        auto* cur = reinterpret_cast<RedirectionQueueItem*>(base + head);
        for (size_t steps = 0; cur->next != 0; steps++) {
            if (!valid(cur->next) || steps > kRedirectionQueueItems) return false;
            cur = reinterpret_cast<RedirectionQueueItem*>(base + cur->next);
        }
        cur->next = itemOff;
    }
    item->inUse = true;
    item->id = id;
    item->next = 0;
    return true;
}

}  // namespace newtab
