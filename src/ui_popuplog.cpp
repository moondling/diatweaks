// ui_popuplog.cpp - TEMPORARY: records what happens around menus and the address box closing by themselves
// shortly after Dia starts (HANDOFF-fixes.md, 6). To remove: this file, its entry in build.cmd, and every
// PopupLog... call. Lines in tap.log start with "popup:". Only element types and names, window classes and
// program names are written: no page text, titles or addresses.

#include "ui_common.h"

static constexpr ULONGLONG kLogForMs = 20 * 60 * 1000;
static constexpr int kMaxLines = 5000;
static std::atomic<int> g_lines{0};

static bool Recording() {
    static const ULONGLONG start = GetTickCount64();
    return GetTickCount64() - start < kLogForMs && g_lines < kMaxLines;
}

static void Line(const std::string& s) {
    if (g_lines++ < kMaxLines) Log("popup: %s", s.c_str());
}

// Type and name only.
static std::string Describe(const wf::IInspectable& o) {
    if (!o) return "none";
    std::wstring type(winrt::get_class_name(o));
    std::string s = N(type.substr(type.find_last_of(L'.') + 1));
    if (auto fe = o.try_as<mux::FrameworkElement>(); fe && !fe.Name().empty()) s += " " + N(std::wstring(fe.Name()));
    return s;
}

static std::string OpenPopups() {
    std::vector<mux::XamlRoot> roots;
    int count = 0;
    std::string what;
    for (auto h : FindNodes(L"ContentGroup")) try {
        auto fe = Obj<mux::FrameworkElement>(h);
        auto root = fe ? fe.XamlRoot() : nullptr;
        if (!root || std::find(roots.begin(), roots.end(), root) != roots.end()) continue;
        roots.push_back(root);
        for (auto const& p : muxm::VisualTreeHelper::GetOpenPopupsForXamlRoot(root))
            count++, what += (what.empty() ? "" : ", ") + Describe(p.Child());
    } catch (...) {
    }
    return std::to_string(count) + " open" + (what.empty() ? "" : " (" + what + ")");
}

static std::string WindowText(HWND w) {
    wchar_t cls[96] = L"?";
    GetClassNameW(w, cls, ARRAYSIZE(cls));
    DWORD pid = 0;
    GetWindowThreadProcessId(w, &pid);
    std::wstring exe = L"?";
    if (HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)) {
        wchar_t path[MAX_PATH];
        DWORD n = ARRAYSIZE(path);
        if (QueryFullProcessImageNameW(p, 0, path, &n)) exe = path, exe = exe.substr(exe.find_last_of(L'\\') + 1);
        CloseHandle(p);
    }
    return N(exe) + " " + N(cls);
}

// Delivered through the UI thread's message loop, so possibly late: the delay is written along.
static void CALLBACK OnWinEvent(HWINEVENTHOOK, DWORD ev, HWND w, LONG obj, LONG, DWORD, DWORD time) {
    if (!Recording()) return;
    const char* what = nullptr;
    switch (ev) {
        case EVENT_SYSTEM_FOREGROUND: what = "foreground"; break;
        case EVENT_SYSTEM_MENUPOPUPSTART: what = "native menu opened"; break;
        case EVENT_SYSTEM_MENUPOPUPEND: what = "native menu closed"; break;
        case EVENT_OBJECT_SHOW: what = "window shown"; break;
        case EVENT_OBJECT_HIDE: what = "window hidden"; break;
        case EVENT_OBJECT_FOCUS: what = "window focus"; break;
    }
    if (!what || ((ev == EVENT_OBJECT_SHOW || ev == EVENT_OBJECT_HIDE) && obj != OBJID_WINDOW)) return;
    Line(std::string(what) + ": " + (w ? WindowText(w) : "none") + ", " + std::to_string(GetTickCount() - time) + " ms ago");
}

static void Start() {
    auto hook = [](DWORD from, DWORD to, DWORD pid) {
        SetWinEventHook(from, to, nullptr, OnWinEvent, pid, 0, WINEVENT_OUTOFCONTEXT);
    };
    DWORD self = GetCurrentProcessId();
    hook(EVENT_SYSTEM_FOREGROUND, EVENT_SYSTEM_FOREGROUND, 0);
    hook(EVENT_SYSTEM_MENUPOPUPSTART, EVENT_SYSTEM_MENUPOPUPEND, self);
    hook(EVENT_OBJECT_SHOW, EVENT_OBJECT_HIDE, self);
    hook(EVENT_OBJECT_FOCUS, EVENT_OBJECT_FOCUS, self);
    mux::Input::FocusManager::GotFocus([](auto&&, mux::Input::FocusManagerGotFocusEventArgs const& e) {
        try {
            if (Recording()) Line("focus: " + Describe(e.NewFocusedElement()));
        } catch (...) {
        }
    });
    Line("recording for 20 minutes");
}

void PopupLogTick() {
    if (!Recording()) return;
    try {
        static std::atomic<bool> started{false};
        if (!started.exchange(true)) Start();
        static thread_local std::string last;
        auto now = OpenPopups();
        if (now != last) Line(now), last = now;
    } catch (...) {
    }
}

void PopupLogMark(const char* what) {
    if (!Recording()) return;
    try {
        Line(std::string(what) + ", " + OpenPopups());
    } catch (...) {
    }
}
