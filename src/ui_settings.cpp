// ui_settings.cpp - the "Patches" page in Dia's own Settings window, and its Updates section.

#include "ui_common.h"

// ---------------------------------------------------------------- the Patches page

struct NavHook {
    winrt::weak_ref<muxc::NavigationView> nav;
    muxc::NavigationViewItem item{nullptr};
    mux::FrameworkElement page{nullptr};
    muxc::Border updatesHost{nullptr};
    wf::IInspectable saved{nullptr};
    InstanceHandle handle = 0;
};
static thread_local std::vector<NavHook> t_navs;

struct CardLook {
    muxm::Brush background{nullptr}, border{nullptr};
    mux::CornerRadius radius{8, 8, 8, 8};
    bool fromDia = false;
};
static thread_local CardLook t_card;

// Borrow the look of Dia's own settings cards so the page matches whatever theme Dia is in.
static void CaptureCardLook(const mux::DependencyObject& root) {
    auto found = FindVisual(root, [](const mux::DependencyObject& d) {
        auto b = d.try_as<muxc::Border>();
        return b && b.BorderThickness().Left == 1 && b.MinHeight() == 40 && b.Background() != nullptr;
    });
    if (auto b = found.try_as<muxc::Border>()) {
        t_card.background = b.Background();
        t_card.border = b.BorderBrush();
        t_card.radius = b.CornerRadius();
        t_card.fromDia = true;
    }
}

static void EnsureCardLook() {
    if (t_card.background) return;
    t_card.background = BrushRes(L"CardBackgroundFillColorDefaultBrush", Rgba(0x2b, 0x2b, 0x2b));
    t_card.border = BrushRes(L"CardStrokeColorDefaultBrush", Rgba(0x1c, 0x1c, 0x1c));
}

static thread_local bool t_syncing = false;  // true while we set controls from the config
struct BoundToggle {
    std::wstring key;
    winrt::weak_ref<muxc::ToggleSwitch> sw;
};
static thread_local std::vector<BoundToggle> t_toggles;
// Drop-downs that are the tweak's switch: their "off" choice turns the tweak off.
struct BoundChoice {
    std::wstring key;
    winrt::weak_ref<muxc::ComboBox> box;
};
static thread_local std::vector<BoundChoice> t_choiceSwitches;

// "Reopen Dia" buttons of tweaks that apply when Dia next opens: shown once the setting changes.
struct BoundRestart {
    std::wstring key;
    winrt::weak_ref<muxc::Button> button;
};
static thread_local std::vector<BoundRestart> t_restartButtons;
static void SyncRestartButtons() {
    for (auto& r : t_restartButtons)
        if (auto b = r.button.get())
            b.Visibility(Engine_NeedsRestart(r.key) ? mux::Visibility::Visible : mux::Visibility::Collapsed);
}
static bool RunToolWindow(const std::wstring& args, bool hidden = false);

// A tweak whose choices include "off" is switched by its drop-down alone (no On/Off switch).
static bool ChoiceIsSwitch(const TweakInfo& t) {
    for (auto& [val, label] : t.choices)
        if (val == L"off") return true;
    return false;
}

// The choice a drop-down shows: "off" while the tweak is off.
static int ChoiceIndex(const std::wstring& key) {
    for (auto& t : Engine_Tweaks()) {
        if (t.key != key) continue;
        std::wstring want = t.enabled ? t.value : L"off";
        for (size_t i = 0; i < t.choices.size(); i++)
            if (t.choices[i].first == want) return (int)i;
    }
    return 0;
}

static mux::FrameworkElement Row(const TweakInfo& t) {
    muxc::Grid row;
    row.Padding({12, 8, 12, 8});
    row.MinHeight(40);
    row.ColumnSpacing(12);
    muxc::ColumnDefinition c0, c1, c2;
    c0.Width(mux::GridLengthHelper::Auto());
    c1.Width({1, mux::GridUnitType::Star});
    c2.Width(mux::GridLengthHelper::Auto());
    row.ColumnDefinitions().Append(c0);
    row.ColumnDefinitions().Append(c1);
    row.ColumnDefinitions().Append(c2);

    muxc::FontIcon icon;
    std::wstring glyph = L"";
    if (!t.icon.empty()) glyph = std::wstring(1, (wchar_t)wcstoul(t.icon.c_str(), nullptr, 16));
    icon.Glyph(glyph);
    icon.FontSize(16);
    icon.VerticalAlignment(mux::VerticalAlignment::Center);
    muxc::Grid::SetColumn(icon, 0);
    row.Children().Append(icon);

    muxc::StackPanel text;
    text.VerticalAlignment(mux::VerticalAlignment::Center);
    muxc::TextBlock title;
    title.Text(t.title.empty() ? t.key : t.title);
    title.TextWrapping(mux::TextWrapping::Wrap);
    text.Children().Append(title);
    if (!t.desc.empty()) {
        muxc::TextBlock d;
        d.Text(t.desc);
        d.FontSize(12);
        d.TextWrapping(mux::TextWrapping::Wrap);
        d.Foreground(BrushRes(L"TextFillColorSecondaryBrush", Rgba(0xc5, 0xc5, 0xc5)));
        text.Children().Append(d);
    }
    if (!t.note.empty() && t.key == L"titleBar") {
        muxc::TextBlock note;
        note.Text(t.note);
        note.FontSize(12);
        note.TextWrapping(mux::TextWrapping::Wrap);
        note.Foreground(BrushRes(L"TextFillColorSecondaryBrush", Rgba(0xc5, 0xc5, 0xc5)));
        note.Margin({0, 4, 0, 0});
        text.Children().Append(note);
    } else if (!t.note.empty()) {  // a caution: warning icon and text in the caution color
        muxc::Grid n;  // (a grid, so the text wraps)
        n.ColumnSpacing(6);
        n.Margin({0, 4, 0, 0});
        muxc::ColumnDefinition n0, n1;
        n0.Width(mux::GridLengthHelper::Auto());
        n1.Width({1, mux::GridUnitType::Star});
        n.ColumnDefinitions().Append(n0);
        n.ColumnDefinitions().Append(n1);
        auto color = BrushRes(L"SystemFillColorCautionBrush", Rgba(0xfc, 0xe1, 0x00));
        muxc::FontIcon w;
        w.Glyph(L"\xE7BA");  // (warning)
        w.FontSize(12);
        w.Foreground(color);
        w.VerticalAlignment(mux::VerticalAlignment::Top);
        w.Margin({0, 2, 0, 0});
        n.Children().Append(w);
        muxc::TextBlock d;
        d.Text(t.note);
        d.FontSize(12);
        d.TextWrapping(mux::TextWrapping::Wrap);
        d.Foreground(color);
        muxc::Grid::SetColumn(d, 1);
        n.Children().Append(d);
        text.Children().Append(n);
    }
    muxc::Grid::SetColumn(text, 1);
    row.Children().Append(text);

    muxc::StackPanel controls;
    controls.Orientation(muxc::Orientation::Horizontal);
    controls.Spacing(12);
    controls.VerticalAlignment(mux::VerticalAlignment::Center);
    std::wstring key = t.key;

    bool choiceSwitch = ChoiceIsSwitch(t);
    if (!t.choices.empty()) {
        muxc::ComboBox box;
        box.MinWidth(130);
        int sel = 0, i = 0;
        std::wstring shown = choiceSwitch && !t.enabled ? std::wstring(L"off") : t.value;
        for (auto& [val, label] : t.choices) {
            muxc::ComboBoxItem ci;
            ci.Content(box_value(label));
            ci.Tag(box_value(val));
            box.Items().Append(ci);
            if (val == shown) sel = i;
            i++;
        }
        box.SelectedIndex(sel);
        bool keepOn = t.noSwitch;  // (an option of another tweak: always on)
        box.SelectionChanged([key, choiceSwitch, keepOn](wf::IInspectable const& s, auto&&) {
            if (t_syncing) return;
            auto ci = s.as<muxc::ComboBox>().SelectedItem().try_as<muxc::ComboBoxItem>();
            if (!ci) return;
            std::wstring v(unbox_value_or<winrt::hstring>(ci.Tag(), L""));
            // Address bar: Sidebar (Arc for Mac) hides the toolbar above the page; Hide toolbar going on with
            // it brings it down on hover. Toolbar (Dia) or Centered turns Hide toolbar off again. (It stays
            // its own switch.)
            if (key == L"arcUrlBar") {
                std::vector<std::pair<std::wstring, std::wstring>> values;
                if (v != L"off") values.push_back({key, v});
                return Engine_SetMany({{key, v != L"off"}, {L"hideToolbar", v == L"sidebar"}}, values);
            }
            if (choiceSwitch && v == L"off") Engine_SetTweak(key, false, nullptr);
            else Engine_SetTweak(key, choiceSwitch || keepOn || Engine_TweakOn(key), &v);
            SyncRestartButtons();
        });
        if (choiceSwitch) {
            box.IsEnabled(!Engine_SafeMode() && !Engine_Disabled());
            winrt::Microsoft::UI::Xaml::Automation::AutomationProperties::SetAutomationId(box, L"patch_" + key);
            winrt::Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(box, t.title.empty() ? key : t.title);
            t_choiceSwitches.push_back({key, winrt::make_weak(box)});
        }
        controls.Children().Append(box);
    } else if (key == L"profileEmoji") {
        // (its option holds every profile's emoji: chosen in Settings > Profiles and the profile menu, not here)
    } else if (t.rangeMax > t.rangeMin) {
        // A number on a slider, with its value beside it. Written to tweaks.conf once the slider rests
        // (not on every step of a drag).
        muxc::Slider slider;
        slider.Minimum(t.rangeMin);
        slider.Maximum(t.rangeMax);
        slider.StepFrequency(t.rangeStep);
        slider.SmallChange(t.rangeStep);
        slider.Width(160);
        slider.VerticalAlignment(mux::VerticalAlignment::Center);
        double v = t.rangeMin;
        try {
            v = std::stod(t.value);
        } catch (...) {
        }
        slider.Value((std::clamp)(v, t.rangeMin, t.rangeMax));
        winrt::Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(slider, t.title.empty() ? key : t.title);
        muxc::TextBlock shown;
        shown.MinWidth(28);
        shown.VerticalAlignment(mux::VerticalAlignment::Center);
        shown.TextAlignment(mux::TextAlignment::Right);
        auto text = [](double x) {
            wchar_t buf[32];
            swprintf(buf, 32, L"%g", std::round(x * 100) / 100);
            return std::wstring(buf);
        };
        shown.Text(text(slider.Value()));
        auto timer = winrt::Microsoft::UI::Dispatching::DispatcherQueue::GetForCurrentThread().CreateTimer();
        timer.Interval(std::chrono::milliseconds(350));
        timer.IsRepeating(false);
        auto ws = winrt::make_weak(slider);
        timer.Tick([key, ws, text](auto&&, auto&&) {
            auto s = ws.get();
            if (!s) return;
            std::wstring val = text(s.Value());
            if (val != Engine_TweakValue(key)) Engine_SetTweak(key, Engine_TweakOn(key), &val);
        });
        auto wt = winrt::make_weak(shown);
        slider.ValueChanged([timer, wt, text](auto&&, muxc::Primitives::RangeBaseValueChangedEventArgs const& e) {
            if (auto tb = wt.get()) tb.Text(text(e.NewValue()));
            if (t_syncing) return;
            timer.Stop();
            timer.Start();
        });
        slider.IsEnabled(!Engine_SafeMode() && !Engine_Disabled());
        controls.Children().Append(shown);
        controls.Children().Append(slider);
    } else if (!t.value.empty()) {
        muxc::TextBox box;
        box.Text(t.value);
        box.MinWidth(64);
        box.MaxLength(16);
        box.TextAlignment(mux::TextAlignment::Center);
        box.LostFocus([key](wf::IInspectable const& s, auto&&) {
            std::wstring v(s.as<muxc::TextBox>().Text());
            if (v.empty() || v == Engine_TweakValue(key)) return;
            Engine_SetTweak(key, Engine_TweakOn(key), &v);
        });
        controls.Children().Append(box);
    }

    if (t.restart) {
        muxc::Button reopen;
        reopen.Content(box_value(L"Reopen Dia"));
        if (auto style = Resource(L"AccentButtonStyle").try_as<mux::Style>()) reopen.Style(style);
        reopen.Visibility(Engine_NeedsRestart(key) ? mux::Visibility::Visible : mux::Visibility::Collapsed);
        reopen.Click([](wf::IInspectable const& s, auto&&) {
            auto b = s.as<muxc::Button>();
            if (!RunToolWindow(L"restart", true)) return;
            b.Content(box_value(L"Reopening..."));
            b.IsEnabled(false);
        });
        reopen.Name(L"diatweaksReopen_" + key);
        winrt::Microsoft::UI::Xaml::Automation::AutomationProperties::SetAutomationId(reopen, L"reopen_" + key);
        controls.Children().InsertAt(0, reopen);
        t_restartButtons.push_back({key, winrt::make_weak(reopen)});
    }

    if (choiceSwitch || t.noSwitch) {
        muxc::Grid::SetColumn(controls, 2);
        row.Children().Append(controls);
        return row;
    }
    muxc::ToggleSwitch sw;
    sw.MinWidth(0);
    sw.OnContent(box_value(L"On"));
    sw.OffContent(box_value(L"Off"));
    winrt::Microsoft::UI::Xaml::Automation::AutomationProperties::SetAutomationId(sw, L"patch_" + key);
    winrt::Microsoft::UI::Xaml::Automation::AutomationProperties::SetName(sw, t.title.empty() ? key : t.title);
    bool paused = Engine_SafeMode() || Engine_Disabled();
    sw.IsOn(t.enabled && !paused);
    sw.IsEnabled(!paused);
    sw.Toggled([key](wf::IInspectable const& s, auto&&) {
        if (t_syncing) return;
        Engine_SetTweak(key, s.as<muxc::ToggleSwitch>().IsOn(), nullptr);
        SyncRestartButtons();
    });
    t_toggles.push_back({key, winrt::make_weak(sw)});
    controls.Children().Append(sw);
    muxc::Grid::SetColumn(controls, 2);
    row.Children().Append(controls);
    return row;
}

static mux::FrameworkElement Section(const std::wstring& name, const std::vector<mux::FrameworkElement>& rows) {
    muxc::StackPanel sec;
    muxc::Border head;
    head.Height(38);
    head.Padding({12, 0, 12, 0});
    muxc::TextBlock ht;
    ht.Text(name);
    ht.FontSize(16);
    ht.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
    ht.VerticalAlignment(mux::VerticalAlignment::Center);
    head.Child(ht);
    sec.Children().Append(head);

    muxc::Border card;
    card.MinHeight(40);
    card.Background(t_card.background);
    card.BorderBrush(t_card.border);
    card.BorderThickness({1, 1, 1, 1});
    card.CornerRadius(t_card.radius);
    muxc::StackPanel list;
    for (size_t i = 0; i < rows.size(); i++) {
        if (i) {
            muxc::Border line;
            line.Height(1);
            line.Background(t_card.border);
            list.Children().Append(line);
        }
        list.Children().Append(rows[i]);
    }
    card.Child(list);
    sec.Children().Append(card);
    return sec;
}

static mux::FrameworkElement ShortcutsSection();  // (with the Shortcuts patch, further down)

static mux::FrameworkElement ButtonRow(const wchar_t* glyph, const std::wstring& title, const std::wstring& desc,
                                       const std::wstring& button, std::function<void()> onClick) {
    TweakInfo fake;
    fake.title = title;
    fake.desc = desc;
    auto row = Row(fake).as<muxc::Grid>();
    t_toggles.pop_back();  // Row() made a switch; replace it with a button
    row.Children().RemoveAtEnd();
    row.Children().GetAt(0).as<muxc::FontIcon>().Glyph(glyph);
    muxc::Button b;
    b.Content(box_value(button));
    b.VerticalAlignment(mux::VerticalAlignment::Center);
    b.Click([onClick](auto&&, auto&&) { onClick(); });
    muxc::Grid::SetColumn(b, 2);
    row.Children().Append(b);
    return row;
}

// ---- Updates: newest Dia and diatweaks (moondling/diatweaks).
struct UpdateState {
    std::map<std::string, std::wstring> found;
    bool checking = false, checked = false;
    std::wstring when;
};
static std::mutex g_updMx;
static UpdateState g_upd;
static std::atomic<int> g_updGen{0};
static std::atomic<ULONGLONG> g_nextAutoCheck{0};

static std::wstring FromUtf8(const std::string& s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w(n, 0);
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), w.data(), n);
    return w;
}

static std::wstring ToolPath() { return Engine_Dir() + L"\\diatweaks.exe"; }

static std::string ToolOutput(const std::wstring& args) {
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return {};
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    std::vector<char> attrs(size);
    auto list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrs.data());
    InitializeProcThreadAttributeList(list, 1, 0, &size);
    UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &wr, sizeof(wr), nullptr, nullptr);
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    si.StartupInfo.hStdOutput = wr;
    si.StartupInfo.hStdError = wr;
    si.lpAttributeList = list;
    std::wstring exe = ToolPath(), cmd = L"\"" + exe + L"\" " + args;
    PROCESS_INFORMATION pi{};
    BOOL ok = CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT,
                             nullptr, Engine_Dir().c_str(), &si.StartupInfo, &pi);
    DeleteProcThreadAttributeList(list);
    CloseHandle(wr);
    if (!ok) {
        Log("updates: can't run diatweaks.exe (%lu)", GetLastError());
        CloseHandle(rd);
        return {};
    }
    HANDLE watch = nullptr;
    if (DuplicateHandle(GetCurrentProcess(), pi.hProcess, GetCurrentProcess(), &watch, 0, FALSE, DUPLICATE_SAME_ACCESS))
        std::thread([watch] {
            if (WaitForSingleObject(watch, 90000) == WAIT_TIMEOUT) TerminateProcess(watch, 1);
            CloseHandle(watch);
        }).detach();
    std::string out;
    char buf[4096];
    DWORD n = 0;
    while (ReadFile(rd, buf, sizeof(buf), &n, nullptr) && n) out.append(buf, n);
    CloseHandle(rd);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return out;
}

static void StartUpdateCheck() {
    {
        std::lock_guard<std::mutex> lk(g_updMx);
        if (g_upd.checking) return;
        g_upd.checking = true;
    }
    g_updGen++;
    std::thread([] {
        std::map<std::string, std::wstring> found;
        std::istringstream in(ToolOutput(L"check"));
        std::string line;
        while (std::getline(in, line)) {
            size_t eq = line.find('=');
            if (eq == std::string::npos) continue;
            std::string v;
            for (size_t i = eq + 1; i < line.size(); i++) {
                if (line[i] == '\\' && i + 1 < line.size()) {
                    char c = line[++i];
                    v += c == 'n' ? '\n' : c;
                } else if (line[i] != '\r') {
                    v += line[i];
                }
            }
            found[line.substr(0, eq)] = FromUtf8(v);
        }
        SYSTEMTIME t;
        GetLocalTime(&t);
        wchar_t when[16];
        swprintf(when, 16, L"%02u:%02u", t.wHour, t.wMinute);
        {
            std::lock_guard<std::mutex> lk(g_updMx);
            g_upd.found = found;
            g_upd.checking = false;
            g_upd.checked = true;
            g_upd.when = when;
        }
        Log("updates: Dia %s -> %s, diatweaks %s -> %s", N(found["dia.installed"]).c_str(),
            N(found["dia.latest"]).c_str(), N(found["tweaks.installed"]).c_str(), N(found["tweaks.latest"]).c_str());
        g_updGen++;
    }).detach();
}

static UpdateState UpdateSnapshot() {
    std::lock_guard<std::mutex> lk(g_updMx);
    return g_upd;
}

static void MaybeAutoCheck() {
    if (!Engine_TweakOn(L"checkForUpdates") || Engine_SafeMode()) return;
    ULONGLONG now = GetTickCount64(), next = g_nextAutoCheck;
    if (next == 0) {
        g_nextAutoCheck.compare_exchange_strong(next, now + 20000);
        return;
    }
    if (now >= next && g_nextAutoCheck.compare_exchange_strong(next, now + 6ull * 3600 * 1000)) StartUpdateCheck();
}

static bool RunToolWindow(const std::wstring& args, bool hidden) {
    SIZE_T size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
    std::vector<char> attrs(size);
    auto list = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attrs.data());
    InitializeProcThreadAttributeList(list, 1, 0, &size);
    DWORD policy = PROCESS_CREATION_DESKTOP_APP_BREAKAWAY_ENABLE_PROCESS_TREE;
    bool haveAttr = UpdateProcThreadAttribute(list, 0, PROC_THREAD_ATTRIBUTE_DESKTOP_APP_POLICY, &policy, sizeof(policy),
                                              nullptr, nullptr);
    STARTUPINFOEXW si{};
    si.StartupInfo.cb = sizeof(si);
    if (haveAttr) si.lpAttributeList = list;
    std::wstring exe = hidden ? Engine_Dir() + L"\\DiaLauncher.exe" : ToolPath();
    std::wstring cmd = L"\"" + exe + L"\" " + (hidden ? args : L"detach " + args);
    PROCESS_INFORMATION pi{};
    BOOL ok = CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE,
                             CREATE_NO_WINDOW | (haveAttr ? EXTENDED_STARTUPINFO_PRESENT : 0), nullptr,
                             Engine_Dir().c_str(), &si.StartupInfo, &pi);
    DeleteProcThreadAttributeList(list);
    if (!ok) {
        Log("updates: can't start diatweaks %s (%lu)", N(args).c_str(), GetLastError());
        return false;
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

static void OpenUrl(const std::wstring& url) {
    if (!url.empty()) ShellExecuteW(nullptr, L"open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

static std::wstring PlainNotes(const std::wstring& md) {
    std::wistringstream in(md);
    std::wstring line, out;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == L'\r') line.pop_back();
        if (!line.empty() && line.back() == L'\\') line.pop_back();
        size_t a = line.find_first_not_of(L" \t");
        if (a != std::wstring::npos && (line[a] == L'<' || line[a] == L'|' || line.compare(a, 2, L"![") == 0 ||
                                        line.compare(a, 3, L"```") == 0))
            continue;
        if (a != std::wstring::npos && line[a] == L'#') {
            size_t text = line.find_first_not_of(L"# \t", a);
            line = text == std::wstring::npos ? L"" : line.substr(text);
        } else if (a != std::wstring::npos && (line.compare(a, 2, L"- ") == 0 || line.compare(a, 2, L"* ") == 0))
            line = line.substr(0, a) + L"\u2022 " + line.substr(a + 2);
        std::wstring clean;
        for (size_t i = 0; i < line.size(); i++) {
            if (line.compare(i, 2, L"**") == 0) { i++; continue; }
            if (line[i] == L'`') continue;
            if (line[i] == L'[') {
                size_t close = line.find(L"](", i), end = close == std::wstring::npos ? close : line.find(L')', close);
                if (end != std::wstring::npos) {
                    clean += line.substr(i + 1, close - i - 1);
                    i = end;
                    continue;
                }
            }
            clean += line[i];
        }
        if (clean.empty() && (out.empty() || out.size() >= 2 && out.compare(out.size() - 2, 2, L"\n\n") == 0)) continue;
        out += clean + L"\n";
    }
    while (!out.empty() && out.back() == L'\n') out.pop_back();
    return out;
}

static mux::FrameworkElement UpdateRow(const wchar_t* glyph, const std::wstring& title, const std::wstring& desc,
                                       const std::wstring& button, std::function<void()> onClick, bool accent = false) {
    auto row = ButtonRow(glyph, title, desc, button.empty() ? L"-" : button, onClick).as<muxc::Grid>();
    auto b = row.Children().GetAt(row.Children().Size() - 1).as<muxc::Button>();
    if (button.empty()) row.Children().RemoveAtEnd();
    else if (accent)
        if (auto style = Resource(L"AccentButtonStyle").try_as<mux::Style>()) b.Style(style);
    return row;
}

static void FillUpdates(muxc::Border host) {
    const int generation = g_updGen;
    UpdateState u = UpdateSnapshot();
    auto get = [&](const char* k) { return u.found.count(k) ? u.found[k] : std::wstring(); };
    std::vector<mux::FrameworkElement> rows;
    bool noAnswer = u.checked && get("tweaks.installed").empty();
    auto starting = [](const std::wstring& args) {
        return [args] {
            if (!RunToolWindow(args)) return;
            std::lock_guard<std::mutex> lk(g_updMx);
            g_upd.found["busy"] = args;
            g_updGen++;
        };
    };
    bool busy = !get("busy").empty();
    bool diaNew = get("dia.available") == L"1", tweaksNew = get("tweaks.available") == L"1";
    if (diaNew && tweaksNew)
        rows.push_back(UpdateRow(L"\uE896", L"Dia and diatweaks both have updates",
                                 L"Dia restarts to install them.",
                                 busy ? L"Updating..." : L"Update both", starting(L"update"), true));
    std::wstring diaDesc, diaButton = L"Changelog";
    std::function<void()> diaClick = [] { OpenUrl(L"https://www.diabrowser.com/changelog"); };
    if (!u.checked) diaDesc = u.checking ? L"Checking for updates..." : L"Not checked yet.";
    else if (noAnswer) diaDesc = L"Couldn't check: diatweaks.exe didn't answer. See tap.log.";
    else if (get("dia.installed").empty()) diaDesc = L"Couldn't find Dia's version: " + get("dia.error") + L".";
    else if (diaNew) {
        diaDesc = L"Dia " + get("dia.latest") + L" is available.";
        diaButton = busy ? L"Updating..." : L"Update Dia";
        diaClick = starting(L"update dia");
    } else if (get("dia.latest").empty())
        diaDesc = L"Version " + get("dia.installed") + L". Couldn't check for a newer one: " + get("dia.error") + L".";
    else diaDesc = L"Version " + get("dia.installed") + L". Up to date.";
    rows.push_back(UpdateRow(L"\uE774", L"Dia", diaDesc, diaButton, diaClick, diaNew && !busy));

    std::wstring have = get("tweaks.installed"), latest = get("tweaks.latest"), url = get("tweaks.url");
    std::wstring twDesc, twButton = L"Release notes";
    std::function<void()> twClick = [url] { OpenUrl(url.empty() ? L"https://github.com/moondling/diatweaks/releases" : url); };
    if (!u.checked) twDesc = u.checking ? L"Checking for updates..." : L"Not checked yet.";
    else if (noAnswer) twDesc = L"Couldn't check.";
    else if (!get("tweaks.dev").empty())
        twDesc = L"Development build " + have + L" (" + get("tweaks.dev") + L").";
    else if (tweaksNew) {
        twDesc = L"diatweaks " + latest + L" is available.";
        twButton = busy ? L"Updating..." : L"Update";
        twClick = starting(L"update tweaks");
    } else if (latest.empty())
        twDesc = L"Version " + have + L". " +
                 (get("tweaks.error") == L"no releases yet" ? std::wstring(L"No releases published yet.")
                                                            : L"Couldn't check for a newer one: " + get("tweaks.error") + L".");
    else twDesc = L"Version " + have + L". Up to date.";
    auto twRow = UpdateRow(L"\uE945", L"diatweaks", twDesc, twButton, twClick, tweaksNew && !busy);
    std::wstring notes = PlainNotes(get("tweaks.notes"));
    if (!notes.empty()) {
        muxc::StackPanel withNotes;
        withNotes.Children().Append(twRow);
        muxc::StackPanel box;
        box.Padding({40, 0, 12, 12});
        box.Spacing(4);
        muxc::TextBlock head;
        head.Text((tweaksNew ? L"What's new in " : L"What's new in diatweaks ") + latest);
        head.FontSize(12);
        head.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
        box.Children().Append(head);
        muxc::TextBlock body;
        body.Text(notes);
        body.FontSize(12);
        body.TextWrapping(mux::TextWrapping::Wrap);
        body.MaxLines(16);
        body.TextTrimming(mux::TextTrimming::CharacterEllipsis);
        body.IsTextSelectionEnabled(true);
        body.Foreground(BrushRes(L"TextFillColorSecondaryBrush", Rgba(0xc5, 0xc5, 0xc5)));
        box.Children().Append(body);
        withNotes.Children().Append(box);
        rows.push_back(withNotes);
    } else {
        rows.push_back(twRow);
    }
    for (auto& t : Engine_Tweaks())
        if (t.key == L"checkForUpdates") rows.push_back(Row(t));
    std::wstring when = u.checking ? L"Checking..." : u.checked ? L"Last checked at " + u.when + L"." : L"Not checked yet.";
    auto check = UpdateRow(L"\uE895", L"Check for updates", when, L"Check now", [] { StartUpdateCheck(); });
    if (u.checking) check.as<muxc::Grid>().Children().GetAt(2).as<muxc::Button>().IsEnabled(false);
    rows.push_back(check);

    muxc::StackPanel list;
    for (size_t i = 0; i < rows.size(); i++) {
        if (i) {
            muxc::Border line;
            line.Height(1);
            line.Background(t_card.border);
            list.Children().Append(line);
        }
        list.Children().Append(rows[i]);
    }
    host.Child(list);
    host.Tag(box_value(generation));
}

static mux::FrameworkElement UpdatesSection(NavHook& hook) {
    muxc::Border host;
    hook.updatesHost = host;
    {
        std::lock_guard<std::mutex> lk(g_updMx);
        g_upd.found.erase("busy");
    }
    UpdateState u = UpdateSnapshot();
    if (!u.checked && !u.checking) StartUpdateCheck();
    FillUpdates(host);
    return Section(L"Updates", {host});
}

void SyncUpdates() {
    MaybeAutoCheck();
    int gen = g_updGen;
    for (auto& h : t_navs) {
        if (!h.updatesHost || unbox_value_or<int>(h.updatesHost.Tag(), -1) == gen) continue;
        auto nav = h.nav.get();
        if (!nav || !h.page || nav.Content() != h.page) continue;
        try {
            FillUpdates(h.updatesHost);
        } catch (...) {
            Log("updates: can't redraw the Updates section");
            h.updatesHost.Tag(box_value(gen));
        }
    }
    UpdateState u = UpdateSnapshot();
    int count = (u.found["dia.available"] == L"1") + (u.found["tweaks.available"] == L"1");
    for (auto& h : t_navs) {
        if (!h.item) continue;
        try {
            auto badge = h.item.InfoBadge();
            if (!count && badge) h.item.InfoBadge(nullptr);
            else if (count && (!badge || badge.Value() != count)) {
                muxc::InfoBadge b;
                b.Value(count);
                h.item.InfoBadge(b);
            }
        } catch (...) {
        }
    }
}

static mux::FrameworkElement BuildPage(NavHook& hook) {
    EnsureCardLook();
    t_toggles.clear();
    t_restartButtons.clear();

    muxc::Grid root;
    root.Padding({24, 44, 24, 24});
    muxc::RowDefinition r0, r1;
    r0.Height(mux::GridLengthHelper::Auto());
    r1.Height({1, mux::GridUnitType::Star});
    root.RowDefinitions().Append(r0);
    root.RowDefinitions().Append(r1);

    muxc::TextBlock title;
    title.Text(L"Patches");
    title.FontSize(20);
    title.FontWeight(winrt::Microsoft::UI::Text::FontWeights::SemiBold());
    title.Margin({16, 0, 0, 24});
    root.Children().Append(title);

    muxc::ScrollViewer scroll;
    scroll.Margin({0, 0, -24, 0});
    scroll.Padding({0, 0, 24, 0});
    scroll.HorizontalScrollBarVisibility(muxc::ScrollBarVisibility::Disabled);
    muxc::Grid::SetRow(scroll, 1);
    muxc::StackPanel stack;
    stack.Spacing(16);
    stack.Padding({0, 0, 0, 24});

    if (Engine_SafeMode()) {
        stack.Children().Append(Section(
            L"Safe mode",
            {ButtonRow(L"", L"Patches are off: Dia closed twice right after opening",
                       L"Turn them back on when ready.", L"Turn patches back on", [] {
                           Engine_LeaveSafeMode();
                       })}));
    }

    if (Engine_Disabled()) {
        stack.Children().Append(Section(
            L"Tweaks disabled",
            {ButtonRow(L"\uE711", L"Tweaks are disabled",
                       L"Dia is running with its default values. Your choices are remembered.",
                       L"Enable tweaks", [] { Engine_SetDisabled(false); })}));
    }

    stack.Children().Append(UpdatesSection(hook));

    std::vector<std::wstring> order;
    std::map<std::wstring, std::vector<mux::FrameworkElement>> sections;
    std::vector<mux::FrameworkElement> appRows;
    for (auto& t : Engine_Tweaks()) {
        if (t.key == L"checkForUpdates") continue;  // shown inside Updates section
        if (t.key == L"normalLaunch") {
            appRows.push_back(Row(t));
            continue;
        }
        std::wstring s = t.section.empty() ? L"Other" : t.section;
        if (!sections.count(s)) order.push_back(s);
        sections[s].push_back(Row(t));
    }
    for (auto& s : order) stack.Children().Append(Section(s, sections[s]));

    appRows.push_back(ButtonRow(L"\uE711",
                                Engine_Disabled() ? L"Enable tweaks" : L"Disable tweaks",
                                Engine_Disabled() ? L"Restore your previously enabled tweaks."
                                                  : L"Pause all tweaks and restore Dia's defaults, remembering which ones were on.",
                                Engine_Disabled() ? L"Enable tweaks" : L"Disable tweaks",
                                [] { Engine_SetDisabled(!Engine_Disabled()); }));
    appRows.push_back(ButtonRow(L"\uE946", L"DiaTweaks (Personal Lite)",
                                L"Minimized fork for personal use.",
                                L"Open folder", [] {
                                    ShellExecuteW(nullptr, L"open", Engine_Dir().c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                                }));
    stack.Children().Append(Section(L"DiaTweaks", appRows));

    scroll.Content(stack);
    root.Children().Append(scroll);
    return root;
}

// Keeps switches in step with tweaks.conf (e.g. after `diatweaks enable ...` or "Turn all off").
static void RebuildShownPages();
void SyncToggles() {
    static thread_local bool lastSafe = Engine_SafeMode();
    static thread_local bool lastDisabled = Engine_Disabled();
    if (lastSafe != Engine_SafeMode() || lastDisabled != Engine_Disabled()) {
        lastSafe = Engine_SafeMode();
        lastDisabled = Engine_Disabled();
        RebuildShownPages();
        return;
    }
    bool paused = Engine_SafeMode() || Engine_Disabled();
    t_syncing = true;
    for (auto& b : t_toggles)
        if (auto sw = b.sw.get()) {
            bool want = Engine_TweakOn(b.key);
            if (sw.IsOn() != want) sw.IsOn(want);
            sw.IsEnabled(!paused);
        }
    for (auto& c : t_choiceSwitches)
        if (auto box = c.box.get()) {
            int want = ChoiceIndex(c.key);
            if (box.SelectedIndex() != want) box.SelectedIndex(want);
            box.IsEnabled(!paused);
        }
    SyncRestartButtons();
    t_syncing = false;
}

static bool IsOurs(const NavHook& h, const muxc::NavigationViewSelectionChangedEventArgs& a) {
    if (!h.item) return false;
    if (auto c = a.SelectedItemContainer()) return c == h.item;
    return a.SelectedItem() == h.item;
}

static void RebuildShownPages() {
    for (auto& h : t_navs)
        if (auto nav = h.nav.get(); nav && h.page && nav.Content() == h.page) {
            h.page = BuildPage(h);
            nav.Content(h.page);
        }
}

static void HookNav(InstanceHandle navH) {
    for (auto& h : t_navs)
        if (h.handle == navH && h.nav.get()) return;
    auto nav = Obj<muxc::NavigationView>(navH);
    if (!nav) return;

    // Already there? Reuse it so SelectionChanged still gets hooked.
    muxc::NavigationViewItem item{nullptr};
    for (auto const& it : nav.MenuItems())
        if (auto nvi = it.try_as<muxc::NavigationViewItem>(); nvi && nvi.Name() == L"diatweaksPatches") {
            item = nvi;
            break;
        }

    if (!item) {
        item = muxc::NavigationViewItem();
        item.Name(L"diatweaksPatches");
        item.Content(box_value(L"Patches"));
        muxc::FontIcon icon;
        icon.Glyph(L"");  // puzzle piece
        item.Icon(icon);
        item.Tag(box_value(L"patches"));

        try {
            auto items = nav.MenuItems();
            uint32_t at = items.Size();
            for (uint32_t i = 0; i < items.Size(); i++)
                if (auto fe = items.GetAt(i).try_as<mux::FrameworkElement>(); fe && fe.Name() == L"advanced") at = i + 1;
            items.InsertAt(at, item);
        } catch (winrt::hresult_error const& e) {
            Log("Patches: can't add to Settings menu (0x%08lx)", (unsigned long)e.code());
            return;
        }
    }

    NavHook hook;
    hook.nav = winrt::make_weak(nav);
    hook.item = item;
    hook.handle = navH;
    t_navs.push_back(hook);

    if (auto c = nav.Content().try_as<mux::DependencyObject>()) CaptureCardLook(c);

    nav.SelectionChanged([navH](muxc::NavigationView const& sender,
                                muxc::NavigationViewSelectionChangedEventArgs const& a) {
        for (auto& h : t_navs) {
            if (h.handle != navH) continue;
            if (IsOurs(h, a)) {
                auto cur = sender.Content();
                if (!h.page || cur != h.page) h.saved = cur;
                if (auto c = cur.try_as<mux::DependencyObject>()) CaptureCardLook(c);
                h.page = BuildPage(h);
                sender.Content(h.page);
            } else if (h.page && sender.Content() == h.page) {
                sender.Content(h.saved);  // Dia switched pages inside its own content; show it again
            }
        }
    });
    Log("Patches: added to Settings");
}

void ScanForSettings() {
    // Dia's Settings window is a NavigationView with an item named "advanced".
    for (auto adv : FindNodes(L"advanced")) {
        InstanceHandle p = Engine_Parent(adv);
        for (int i = 0; p && i < 40; i++, p = Engine_Parent(p)) {
            if (Engine_Type(p) == L"Microsoft.UI.Xaml.Controls.NavigationView") {
                HookNav(p);
                break;
            }
        }
    }
    t_navs.erase(std::remove_if(t_navs.begin(), t_navs.end(), [](const NavHook& h) { return !h.nav.get(); }),
                 t_navs.end());
}
