#pragma once
// Pure URL / search query resolution & AppInstance redirection helpers for Floating New Tab
// (no WinUI or Windows headers beyond guiddef.h; unit-tested standalone).

#include <guiddef.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cwctype>
#include <functional>
#include <map>
#include <string>
#include <vector>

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

// ---- Site search (Floating New Tab): type a site's name or shortcut, press Tab, and search there

struct Site {
    std::wstring name;               // as shown: "YouTube"
    std::vector<std::wstring> keys;  // what to type for it, in lower case
    std::wstring url;                // search template, with {searchTerms}
    bool ask = false;                // "Ask ChatGPT" rather than "Search YouTube"
};

// The sites known without a shortcut of yours. Yours (Dia's Settings) come first.
inline const std::vector<Site>& BuiltinSites() {
    static const std::vector<Site> sites = {
        {L"ChatGPT", {L"chatgpt", L"gpt"}, L"https://chatgpt.com/?q={searchTerms}", true},
        {L"Claude", {L"claude"}, L"https://claude.ai/new?q={searchTerms}", true},
        {L"Perplexity", {L"perplexity"}, L"https://www.perplexity.ai/search?q={searchTerms}", true},
        {L"YouTube", {L"youtube", L"yt"}, L"https://www.youtube.com/results?search_query={searchTerms}"},
        {L"Google", {L"google"}, L"https://www.google.com/search?q={searchTerms}"},
        {L"Google Maps", {L"maps", L"google maps"}, L"https://www.google.com/maps/search/{searchTerms}"},
        {L"Wikipedia", {L"wikipedia", L"wiki"}, L"https://en.wikipedia.org/w/index.php?search={searchTerms}"},
        {L"Reddit", {L"reddit"}, L"https://www.reddit.com/search/?q={searchTerms}"},
        {L"GitHub", {L"github"}, L"https://github.com/search?q={searchTerms}"},
    };
    return sites;
}

inline bool IsWebTemplate(const std::wstring& url) {
    return (StartsWithI(url, L"https://") || StartsWithI(url, L"http://") || StartsWithI(url, L"{google:baseURL}")) &&
           (url.find(L"{searchTerms}") != std::wstring::npos || url.find(L"%s") != std::wstring::npos);
}

// "https://chatgpt.com/?q={searchTerms}" -> "https://chatgpt.com/"
inline std::wstring SiteHome(const std::wstring& url) {
    if (StartsWithI(url, L"{google:baseURL}")) return L"https://www.google.com/";
    size_t scheme = url.find(L"://");
    if (scheme == std::wstring::npos) return L"";
    return url.substr(0, url.find_first_of(L"/?#", scheme + 3)) + L"/";
}

// One of your shortcuts, as Dia stores it.
inline Site ShortcutSite(const std::wstring& name, const std::wstring& keyword, const std::wstring& url) {
    Site s{name.empty() ? keyword : name, {LowerAscii(keyword)}, url};
    std::wstring home = SiteHome(url);
    for (auto const& b : BuiltinSites())
        if (b.ask && SiteHome(b.url) == home) s.ask = true;
    return s;
}

// What Dia writes beside the suggestion that asks its own chat ("\u2014 Chat"; a search has "\u2014 Google").
inline bool IsChatLabel(const std::wstring& text) {
    std::wstring t = LowerAscii(text);
    size_t from = t.find_first_not_of(L" \u2014\u2013-");
    if (from == std::wstring::npos) return false;
    t = Trim(t.substr(from));
    return t == L"chat" || t == L"dia" || t == L"ask dia";
}

// The site Tab would search for what's typed: its whole name or shortcut, or the start of one (from three
// letters: "you" is YouTube). Null when nothing fits.
inline const Site* MatchSite(const std::wstring& typed, const std::vector<Site>& shortcuts) {
    std::wstring t = LowerAscii(Trim(typed));
    if (t.empty()) return nullptr;
    // Its whole address will do too ("reddit.com").
    if (std::wstring site = t.compare(0, 4, L"www.") == 0 ? t.substr(4) : t; site.find(L'.') != std::wstring::npos) {
        if (site.back() == L'/') site.pop_back();
        for (auto* list : {&shortcuts, &BuiltinSites()})
            for (auto const& s : *list) {
                std::wstring home = LowerAscii(SiteHome(s.url));
                size_t from = home.find(L"://");
                if (from == std::wstring::npos) continue;
                home = home.substr(from + 3, home.size() - from - 4);
                if (home.compare(0, 4, L"www.") == 0) home = home.substr(4);
                if (home == site) return &s;
            }
    }
    const std::vector<Site>* lists[] = {&shortcuts, &BuiltinSites()};
    for (bool whole : {true, false}) {
        if (!whole && t.size() < 3) break;
        for (auto* list : lists)
            for (auto const& s : *list) {
                auto fits = [&](const std::wstring& k) { return whole ? k == t : k.compare(0, t.size(), t) == 0; };
                if (fits(LowerAscii(s.name))) return &s;
                for (auto const& k : s.keys)
                    if (fits(k)) return &s;
            }
    }
    return nullptr;
}

// "yt cats", with yt a shortcut of yours: Dia searches YouTube for "cats" (its button then says YouTube).
// Only your own shortcuts: "claude monet" typed without Tab stays an ordinary search.
inline const Site* TypedShortcut(const std::wstring& typed, const std::vector<Site>& shortcuts, std::wstring& query) {
    std::wstring t = Trim(typed);
    size_t space = 0;
    while (space < t.size() && !std::iswspace(t[space])) space++;
    if (space == t.size()) return nullptr;
    std::wstring key = LowerAscii(t.substr(0, space));
    for (auto const& s : shortcuts)
        for (auto const& k : s.keys)
            if (k == key) {
                query = Trim(t.substr(space));
                return &s;
            }
    return nullptr;
}

// ---- Top and recent sites (Floating New Tab, while nothing is typed)

struct Visited {
    std::wstring url, title;
    int visits = 0, typed = 0;
    double daysAgo = 0;  // the last visit
};

// "https://www.youtube.com/watch?v=1" -> host "youtube.com", path "/watch?v=1"
inline void SplitUrl(const std::wstring& url, std::wstring& host, std::wstring& path) {
    size_t from = url.find(L"://");
    from = from == std::wstring::npos ? 0 : from + 3;
    size_t end = url.find_first_of(L"/?#", from);
    host = LowerAscii(url.substr(from, end == std::wstring::npos ? end : end - from));
    path = end == std::wstring::npos ? L"/" : url.substr(end);
    if (host.compare(0, 4, L"www.") == 0) host.erase(0, 4);
}

// Pages that aren't places to go back to: search results, sign-ins, redirects.
inline bool PassingPage(const std::wstring& host, const std::wstring& path) {
    std::wstring p = LowerAscii(path.substr(0, path.find_first_of(L"?#")));
    auto has = [](const std::wstring& s, const wchar_t* what) { return s.find(what) != std::wstring::npos; };
    if (host.empty() || host.find(L"accounts.") == 0 || host.find(L"login.") == 0 || host.find(L"auth.") == 0) return true;
    if (has(p, L"/login") || has(p, L"/signin") || has(p, L"/oauth") || has(p, L"/logout") || has(p, L"/callback")) return true;
    bool engine = host.find(L"google.") == 0 || host == L"bing.com" || host == L"duckduckgo.com" || host == L"search.brave.com" ||
                  host == L"ecosia.org";
    return engine && (p == L"/search" || p == L"/url" || (path.find(L"?q=") != std::wstring::npos));
}

// The sites visited most (lately counting for more), then the latest pages from elsewhere. A site is shown by
// its front page when that was visited, else by its page visited most.
inline std::vector<Visited> PickSites(const std::vector<Visited>& history, size_t top, size_t recent,
                                      const std::vector<std::wstring>& hidden = {}) {
    struct Host {
        double score = 0, best = -1;
        const Visited* page = nullptr;
        bool front = false;
    };
    std::map<std::wstring, Host> hosts;
    std::vector<std::pair<const Visited*, std::wstring>> pages;  // with their host
    for (auto const& v : history) {
        std::wstring host, path;
        SplitUrl(v.url, host, path);
        if (PassingPage(host, path) || std::find(hidden.begin(), hidden.end(), host) != hidden.end()) continue;
        pages.push_back({&v, host});
        double score = ((std::min)(v.visits, 50) + 2.0 * (std::min)(v.typed, 20)) * std::pow(0.5, v.daysAgo / 14);
        auto& h = hosts[host];
        h.score += score;
        bool front = path == L"/";
        if ((front && !h.front) || (front == h.front && score > h.best)) h.page = &v, h.best = score, h.front = front;
    }
    std::vector<std::pair<std::wstring, Host>> ranked(hosts.begin(), hosts.end());
    std::stable_sort(ranked.begin(), ranked.end(), [](auto& a, auto& b) { return a.second.score > b.second.score; });
    std::vector<Visited> out;
    std::vector<std::wstring> used;
    for (size_t i = 0; i < ranked.size() && i < top; i++) {
        out.push_back(*ranked[i].second.page);
        used.push_back(ranked[i].first);
    }
    std::stable_sort(pages.begin(), pages.end(), [](auto& a, auto& b) { return a.first->daysAgo < b.first->daysAgo; });
    size_t want = out.size() + recent;
    for (auto const& [page, host] : pages) {
        if (out.size() >= want) break;
        if (std::find(used.begin(), used.end(), host) != used.end()) continue;
        out.push_back(*page);
        used.push_back(host);
    }
    for (auto& v : out)
        if (Trim(v.title).empty()) {
            std::wstring path;
            SplitUrl(v.url, v.title, path);
        }
    return out;
}

// A title as compared: lower case, without the unread count some sites put in front ("(3) Inbox").
inline std::wstring PlainTitle(const std::wstring& title) {
    std::wstring t = Trim(title);
    if (t.size() > 3 && t[0] == L'(')
        if (size_t close = t.find(L") "); close != std::wstring::npos && close < 8) t = t.substr(close + 2);
    for (auto& c : t) c = (wchar_t)std::towlower(c);
    return t;
}

// Whether a window named `name` shows the tab with this title. Dia names it "<space>: <tab title>" and cuts a long
// title short ("home: A long page title that goes o\u2026").
inline bool WindowShows(const std::wstring& name, const std::wstring& title) {
    if (title.empty()) return false;
    if (name == title || name.ends_with(L": " + title)) return true;
    if (name.empty() || name.back() != L'\u2026') return false;
    size_t colon = name.find(L": "), from = colon == std::wstring::npos ? 0 : colon + 2;
    std::wstring start = name.substr(from, name.size() - 1 - from);
    return start.size() >= 12 && title.starts_with(start);
}

// The title an open tab of this page would have, or empty when another site has pages with the same one (Dia's
// tab list tells tabs only by title).
inline std::wstring TellingTitle(const Visited& page, const std::vector<Visited>& history) {
    std::wstring title = PlainTitle(page.title), host, path;
    SplitUrl(page.url, host, path);
    if (title.empty() || title == host) return L"";
    for (auto const& v : history) {
        if (PlainTitle(v.title) != title) continue;
        std::wstring other;
        SplitUrl(v.url, other, path);
        if (other != host) return L"";
    }
    return title;
}

// How different two drawn icons are (premultiplied BGRA of the same size): 0 the same, 255 nothing alike or
// nothing to go by, as one is still (nearly) blank.
inline double IconDifference(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
    if (a.empty() || a.size() != b.size() || a.size() % 4) return 255;
    double diff = 0, inkA = 0, inkB = 0;
    for (size_t i = 0; i < a.size(); i++) {
        diff += a[i] > b[i] ? a[i] - b[i] : b[i] - a[i];
        if (i % 4 == 3) inkA += a[i], inkB += b[i];
    }
    double full = 255.0 * (a.size() / 4);
    if (inkA < full * 0.05 || inkB < full * 0.05) return 255;
    return diff / a.size();
}

// Pairs icons that are the same: for each row the tile it goes with, or -1. diff[row][tile] as above. A tile goes
// to one row, the closest.
inline std::vector<int> PairIcons(const std::vector<std::vector<double>>& diff, double most) {
    std::vector<int> out(diff.size(), -1);
    std::vector<size_t> taken;
    for (;;) {
        double best = most;
        int row = -1, tile = -1;
        for (size_t r = 0; r < diff.size(); r++)
            for (size_t t = 0; out[r] < 0 && t < diff[r].size(); t++)
                if (diff[r][t] <= best && std::find(taken.begin(), taken.end(), t) == taken.end())
                    if (row < 0 || diff[r][t] < best) best = diff[r][t], row = (int)r, tile = (int)t;
        if (row < 0) return out;
        out[row] = tile;
        taken.push_back((size_t)tile);
    }
}

// The address as shown beside a title: no scheme, "www.", query or closing slash.
inline std::wstring ShownAddress(const std::wstring& url) {
    std::wstring host, path;
    SplitUrl(url, host, path);
    path = path.substr(0, path.find_first_of(L"?#"));
    while (!path.empty() && path.back() == L'/') path.pop_back();
    return host + path;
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
