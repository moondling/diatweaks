#include "../src/newtab_url.h"

#include <cassert>
#include <cstdio>
#include <string>
#include <vector>

int main() {
    using namespace newtab;

    // Explicit schemes pass through untouched.
    assert(ResolveCommandBarInput(L"https://youtube.com/watch?v=123") == L"https://youtube.com/watch?v=123");
    assert(ResolveCommandBarInput(L"  http://example.com  ") == L"http://example.com");
    assert(ResolveCommandBarInput(L"chrome://settings") == L"chrome://settings");
    assert(ResolveCommandBarInput(L"dia://newtab") == L"dia://newtab");
    assert(ResolveCommandBarInput(L"about:blank") == L"about:blank");

    // Bare domains normalize to https://
    assert(ResolveCommandBarInput(L"youtube.com") == L"https://youtube.com");
    assert(ResolveCommandBarInput(L"github.com/moondling/diatweaks") == L"https://github.com/moondling/diatweaks");
    assert(ResolveCommandBarInput(L"docs.rs/tokio/latest") == L"https://docs.rs/tokio/latest");
    assert(ResolveCommandBarInput(L"sub.example.co.uk:8443/a?b=1#top") == L"https://sub.example.co.uk:8443/a?b=1#top");

    // Localhost, IPv4, IPv6 normalize to http://
    assert(ResolveCommandBarInput(L"localhost") == L"http://localhost");
    assert(ResolveCommandBarInput(L"localhost:5173/app") == L"http://localhost:5173/app");
    assert(ResolveCommandBarInput(L"127.0.0.1:8080") == L"http://127.0.0.1:8080");
    assert(ResolveCommandBarInput(L"192.168.1.1/login") == L"http://192.168.1.1/login");
    assert(ResolveCommandBarInput(L"[::1]:3000/test") == L"http://[::1]:3000/test");

    // Windows file paths normalize to file:///
    assert(ResolveCommandBarInput(L"C:\\Users\\Darius\\test.html") == L"file:///C:/Users/Darius/test.html");

    // Non-URLs (numbers, versions, words, multi-word queries) become searches.
    assert(ResolveCommandBarInput(L"youtube") == L"https://www.google.com/search?q=youtube");
    assert(ResolveCommandBarInput(L"3.14") == L"https://www.google.com/search?q=3.14");
    assert(ResolveCommandBarInput(L"v1.2") == L"https://www.google.com/search?q=v1.2");
    assert(ResolveCommandBarInput(L"rust borrow checker") == L"https://www.google.com/search?q=rust%20borrow%20checker");
    assert(ResolveCommandBarInput(L"c++ & winrt") == L"https://www.google.com/search?q=c%2B%2B%20%26%20winrt");
    assert(ResolveCommandBarInput(L"   \r\n  ").empty());

    // Chromium Preferences Google template with {google:baseURL} and optional macros.
    std::wstring googleTpl = L"{google:baseURL}search?q={searchTerms}&{google:RLZ}{google:originalQueryForSuggestion}ie=UTF-8";
    assert(ResolveCommandBarInput(L"hello world", googleTpl) == L"https://www.google.com/search?q=hello%20world&ie=UTF-8");

    // Custom search engine template (DuckDuckGo / Kagi / %s).
    assert(ResolveCommandBarInput(L"dia browser", L"https://duckduckgo.com/?q={searchTerms}") ==
           L"https://duckduckgo.com/?q=dia%20browser");
    assert(ResolveCommandBarInput(L"dia browser", L"https://kagi.com/search?q=%s") ==
           L"https://kagi.com/search?q=dia%20browser");

    // Site search: your shortcuts first, then the built-in sites; whole words, then starts from three letters.
    {
        std::vector<Site> mine = {ShortcutSite(L"Youtube", L"YT", L"https://www.youtube.com/results?search_query={searchTerms}"),
                                  ShortcutSite(L"My GPT", L"g", L"https://chatgpt.com/?q={searchTerms}&m=1")};
        assert(!mine[0].ask && mine[1].ask);
        assert(MatchSite(L"yt", mine) == &mine[0]);
        assert(MatchSite(L" YouTube ", mine) == &mine[0]);
        assert(MatchSite(L"you", mine) == &mine[0]);
        assert(MatchSite(L"g", mine) == &mine[1]);
        assert(MatchSite(L"gpt", mine)->name == L"ChatGPT");
        assert(MatchSite(L"yt", {})->name == L"YouTube");
        assert(MatchSite(L"google", mine)->name == L"Google");
        assert(MatchSite(L"google m", mine)->name == L"Google Maps");
        assert(MatchSite(L"youtube.com", mine) == &mine[0]);
        assert(MatchSite(L"www.reddit.com/", mine)->name == L"Reddit");
        assert(!MatchSite(L"reddit.com/r/dia", mine) && !MatchSite(L"example.com", mine));
        assert(IsChatLabel(L"\u2014 Chat") && IsChatLabel(L"Ask Dia") && !IsChatLabel(L"\u2014 ChatGPT"));
        assert(!IsChatLabel(L"\u2014 Google") && !IsChatLabel(L"chat.com") && !IsChatLabel(L""));
        assert(!MatchSite(L"yo", mine) && !MatchSite(L"", mine) && !MatchSite(L"yt cats", mine));

        std::wstring q;
        assert(TypedShortcut(L"yt cats", mine, q) == &mine[0] && q == L"cats");
        assert(FormatSearchUrl(mine[0].url, q) == L"https://www.youtube.com/results?search_query=cats");
        assert(TypedShortcut(L"Yt  two words ", mine, q) == &mine[0] && q == L"two words");
        assert(!TypedShortcut(L"yt", mine, q) && !TypedShortcut(L"yt ", mine, q) && !TypedShortcut(L"claude monet", mine, q));

        // In a site's search an address is still searched for; a picked suggestion with an address opens it.
        assert(FormatSearchUrl(L"https://chatgpt.com/?q={searchTerms}", L"what is youtube.com?") ==
               L"https://chatgpt.com/?q=what%20is%20youtube.com%3F");
        assert(SiteHome(L"https://chatgpt.com/?q={searchTerms}") == L"https://chatgpt.com/");
        assert(SiteHome(L"https://a.b?q=%s") == L"https://a.b/");
        for (auto const& s : BuiltinSites()) assert(IsWebTemplate(s.url));
        assert(!IsWebTemplate(L"chrome://history/?q={searchTerms}") && !IsWebTemplate(L"https://a.b/"));
    }

    // Top and recent sites, from a made-up history.
    {
        std::vector<Visited> h = {
            {L"https://www.google.com/search?q=cats", L"cats - Google Search", 90, 0, 0},
            {L"https://accounts.google.com/v3/signin", L"Sign in", 80, 0, 0},
            {L"https://news.example/story/1", L"Story one", 1, 0, 0.1},
            {L"https://news.example/story/2", L"Story two", 1, 0, 0.2},
            {L"https://www.video.example/watch?v=1", L"A video", 30, 0, 1},
            {L"https://www.video.example/", L"Video", 5, 0, 1},
            {L"https://mail.example/inbox", L"Inbox", 40, 5, 0.5},
            {L"https://old.example/", L"Old", 50, 20, 400},
            {L"https://plain.example/a/", L" ", 1, 0, 0.3},
        };
        auto s = PickSites(h, 2, 2);
        assert(s.size() == 4);
        assert(s[0].title == L"Inbox");                         // most, lately
        assert(s[1].url == L"https://www.video.example/");      // the front page stands for the site
        assert(s[2].title == L"Story one");                     // latest from elsewhere, one per site
        assert(s[3].title == L"plain.example");                 // no title: its host
        assert(PickSites({}, 3, 2).empty());
        {  // pinned icons
            std::vector<uint8_t> red, blue, none(64, 0);
            for (int i = 0; i < 16; i++) red.insert(red.end(), {0, 0, 255, 255}), blue.insert(blue.end(), {255, 0, 0, 255});
            auto nearly = red;
            for (int i = 0; i < 64; i += 4) nearly[i] = 20;
            assert(IconDifference(red, red) == 0);
            assert(IconDifference(red, nearly) == 5);
            assert(IconDifference(red, blue) > 100);
            assert(IconDifference(none, none) == 255);  // nothing drawn yet
            assert(IconDifference(red, std::vector<uint8_t>(32, 255)) == 255);
            assert((PairIcons({{9, 200}, {2, 200}, {}}, 16) == std::vector<int>{-1, 0, -1}));
            assert((PairIcons({{3, 9}, {2, 200}}, 16) == std::vector<int>{1, 0}));
            assert((PairIcons({{16.5}}, 16) == std::vector<int>{-1}));
            assert(PairIcons({}, 16).empty());
        }
        assert(PickSites(h, 3, 0).size() == 3);
        {  // a site hidden with its x: the next one takes its place
            auto left = PickSites(h, 1, 0, {L"video.example"}), all = PickSites(h, 1, 0);
            std::wstring first, path;
            SplitUrl(all[0].url, first, path);
            auto next = PickSites(h, 1, 0, {first});
            assert(left.size() == 1 && left[0].url == all[0].url);
            assert(next.size() == 1 && next[0].url == L"https://www.video.example/");
        }
        assert(WindowShows(L"home: New Tab", L"New Tab") && WindowShows(L"New Tab", L"New Tab"));
        assert(WindowShows(L"home: A long page title that goes o\u2026", L"A long page title that goes on and on"));
        assert(WindowShows(L"home: Dia: a browser that thin\u2026", L"Dia: a browser that thinks with you"));
        assert(!WindowShows(L"home: A long page title that goes o\u2026", L"A long page") && !WindowShows(L"home: New Tab", L""));
        assert(!WindowShows(L"home: Inbox | Example", L"Example") && !WindowShows(L"home: A\u2026", L"Another page"));
        assert(PlainTitle(L" (12) Inbox ") == L"inbox" && PlainTitle(L"(a long remark) Hi") == L"(a long remark) hi");
        assert(TellingTitle(h[6], h) == L"inbox");
        assert(TellingTitle(h[8], h).empty());
        auto twice = h;
        twice.push_back({L"https://other.example/", L"(2) Inbox", 1, 0, 9});
        assert(TellingTitle(h[6], twice).empty());               // another site's page has it too
        assert(ShownAddress(L"https://www.video.example/") == L"video.example");
        assert(ShownAddress(L"https://a.example/b/c/?d=1#e") == L"a.example/b/c");
        assert(ShownAddress(L"http://localhost:5173?x") == L"localhost:5173");
    }

    // UTF-8 percent encoding (non-ASCII characters).
    assert(PercentEncodeQuery(L"caf\u00E9") == L"caf%C3%A9");

    // AppInstance prefix: the running Dia 1.12.0.524 registered "App.9593c0422c936e58_<pid>_..." (seen live).
    const std::wstring diaExe =
        L"C:\\Program Files\\WindowsApps\\TheBrowserCompany.Dia_1.12.0.524_x64__ttt1ap7aakyb4\\Dia.exe";
    assert(WinAppSdkAppId(diaExe) == L"App.9593c0422c936e58");
    assert(WinAppSdkAppId(LowerAscii(diaExe)) == L"App.9593c0422c936e58");

    // Launch redirect URI: byte-for-byte what a second `Dia.exe https://example.com/` sent (captured live).
    assert(BuildLaunchRedirectUri(diaExe, L"https://example.com/") ==
           L"ms-encodedlaunch:App?ContractId=Windows.Launch&Arguments=%22C%3A%5CProgram%20Files%5CWindowsApps%5C"
           L"TheBrowserCompany.Dia_1.12.0.524_x64__ttt1ap7aakyb4%5CDia.exe%22%20%22https%3A%2F%2Fexample.com%2F%22");

    // Redirection queue: FIFO linked by offsets from the data start; head offset 0 = empty.
    {
        std::vector<uint8_t> mem(kRedirectionQueueDataSize, 0);
        GUID a{1}, b{2}, c{3};
        assert(RedirectionQueueEnqueue(mem.data(), a));
        assert(RedirectionQueueEnqueue(mem.data(), b));
        auto* items = reinterpret_cast<RedirectionQueueItem*>(mem.data() + sizeof(size_t));
        assert(*reinterpret_cast<size_t*>(mem.data()) == sizeof(size_t));
        assert(items[0].inUse && items[0].id.Data1 == 1 && items[0].next == sizeof(size_t) + sizeof(RedirectionQueueItem));
        assert(items[1].inUse && items[1].id.Data1 == 2 && items[1].next == 0);
        // Dequeue the head the way WindowsAppSDK does, then a new item reuses its slot at the tail.
        *reinterpret_cast<size_t*>(mem.data()) = items[0].next;
        items[0].inUse = false;
        items[0].next = 0;
        assert(RedirectionQueueEnqueue(mem.data(), c));
        assert(items[0].id.Data1 == 3 && items[1].next == sizeof(size_t));
        // Damaged links are refused rather than followed.
        items[0].next = 5;
        assert(!RedirectionQueueEnqueue(mem.data(), a));
    }

    std::puts("PASS: URL normalization, localhost/IP, search templates, UTF-8 encoding, AppInstance redirect");
    return 0;
}
