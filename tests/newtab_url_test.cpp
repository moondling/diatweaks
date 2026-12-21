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
