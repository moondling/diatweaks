// ui.cpp - the core of everything in DiaTweaks that needs real WinUI code instead of property rules: the tick,
// window states that rules can depend on (sidebarOpen, newTab), watched properties and the probe.
// The rest is in:
//   * ui_settings.cpp  the "Patches" page added to Dia's own Settings window
//   * ui_look.cpp      toolbar and address field look, small code-driven tweaks
//   * ui_arc.cpp       Arc URL bars
//   * ui_newtab.cpp    command bar, New Tab page, Floating New Tab
//   * ui_window.cpp    toolbar in the title bar, window buttons
//   * ui_toolbar.cpp   hidden and thin toolbar, window regions
//   * ui_common.h      what they share
// Runs on Dia's UI threads only (called from the engine's timer and from WinUI events).

#include "ui_common.h"

// ---------------------------------------------------------------- probe (for making tweaks)
// `diatweaks probe Name1 Name2` writes probe.txt; this logs live facts about those elements.

static void DescribeElement(std::ostringstream& o, const mux::FrameworkElement& fe, int depth) {
    std::wstring type(winrt::get_class_name(fe));
    o << std::string(depth * 2, ' ') << N(type) << " \"" << N(std::wstring(fe.Name())) << "\""
      << " vis=" << (fe.Visibility() == mux::Visibility::Visible ? "V" : "C") << " op=" << fe.Opacity()
      << " size=" << fe.ActualWidth() << "x" << fe.ActualHeight();
    try {
        auto p = fe.TransformToVisual(nullptr).TransformPoint({0, 0});
        o << " at=" << p.X << "," << p.Y;
    } catch (...) {
    }
    if (auto c = fe.try_as<muxc::Control>()) {
        if (auto b = c.Background().try_as<muxm::SolidColorBrush>()) {
            auto col = b.Color();
            o << " bg=#" << std::hex << (int)col.A << "," << (int)col.R << "," << (int)col.G << "," << (int)col.B
              << std::dec << " bgop=" << b.Opacity();
        }
    } else if (auto bd = fe.try_as<muxc::Border>()) {
        if (auto b = bd.Background().try_as<muxm::SolidColorBrush>()) {
            auto col = b.Color();
            o << " bg=#" << std::hex << (int)col.A << "," << (int)col.R << "," << (int)col.G << "," << (int)col.B
              << std::dec << " bgop=" << b.Opacity();
        }
    } else if (auto pn = fe.try_as<muxc::Panel>()) {
        if (auto b = pn.Background().try_as<muxm::SolidColorBrush>()) {
            auto col = b.Color();
            o << " bg=#" << std::hex << (int)col.A << "," << (int)col.R << "," << (int)col.G << "," << (int)col.B
              << std::dec << " bgop=" << b.Opacity();
        }
    }
    auto cr = [&](mux::CornerRadius r) {
        if (r.TopLeft || r.TopRight || r.BottomLeft || r.BottomRight)
            o << " radius=" << r.TopLeft << "," << r.TopRight << "," << r.BottomRight << "," << r.BottomLeft;
    };
    if (auto c = fe.try_as<muxc::Control>()) cr(c.CornerRadius());
    else if (auto b = fe.try_as<muxc::Border>()) cr(b.CornerRadius());
    else if (auto g = fe.try_as<muxc::Grid>()) cr(g.CornerRadius());
    else if (auto cp = fe.try_as<muxc::ContentPresenter>()) cr(cp.CornerRadius());
    if (!fe.IsHitTestVisible()) o << " nohit";
    if (auto control = fe.try_as<muxc::Control>(); control && !control.IsEnabled()) o << " disabled";
    if (auto context = fe.DataContext()) o << " context=" << N(std::wstring(winrt::get_class_name(context)));
    try {  // brushes in the element's own resources (Dia sets per-site hover colors this way)
        for (auto const& kv : fe.Resources()) {
            auto k = kv.Key().try_as<wf::IReference<winrt::hstring>>();
            o << " res[" << (k ? N(std::wstring(k.Value())) : std::string("?")) << "]";
            if (auto b = kv.Value().try_as<muxm::SolidColorBrush>()) {
                auto col = b.Color();
                o << "=#" << std::hex << (int)col.A << "," << (int)col.R << "," << (int)col.G << "," << (int)col.B << std::dec;
            }
        }
    } catch (...) {
    }
    if (int z = muxc::Canvas::GetZIndex(fe)) o << " z=" << z;
    if (auto reb = fe.try_as<muxc::RichEditBox>()) {
        o << (reb.IsReadOnly() ? " readonly" : "") << (reb.AcceptsReturn() ? " acceptsreturn" : "");
        auto hex = [&](winrt::Windows::UI::Color c) {
            o << "#" << std::hex << (int)c.A << "," << (int)c.R << "," << (int)c.G << "," << (int)c.B << std::dec;
        };
        if (auto f = reb.Foreground().try_as<muxm::SolidColorBrush>()) o << " fg=", hex(f.Color());
        try {  // text colors run by run (Dia colors parts of the address separately)
            auto doc = reb.Document();
            winrt::hstring all;
            doc.GetText(winrt::Microsoft::UI::Text::TextGetOptions::None, all);
            int len = (int)all.size();
            o << " runs=";
            for (int i = 0; i < len && i < 400;) {
                auto r = doc.GetRange(i, i + 1);
                r.Expand(winrt::Microsoft::UI::Text::TextRangeUnit::CharacterFormat);
                int end = r.EndPosition();
                o << "[" << r.StartPosition() << "-" << end << " ";
                hex(r.CharacterFormat().ForegroundColor());
                o << "]";
                i = end > i ? end : i + 1;
            }
        } catch (...) {
        }
    }
    if (auto clip = fe.Clip()) {
        auto r = clip.Rect();
        o << " xamlclip=[" << r.X << "," << r.Y << " " << r.Width << "x" << r.Height << "]";
    }
    o << " row=" << muxc::Grid::GetRow(fe) << " col=" << muxc::Grid::GetColumn(fe);
    if (auto g = fe.try_as<muxc::Grid>()) {
        o << " rows=[";
        for (auto const& r : g.RowDefinitions()) {
            auto h = r.Height();
            o << (h.GridUnitType == mux::GridUnitType::Auto ? std::string("Auto") : std::to_string(h.Value) + (h.GridUnitType == mux::GridUnitType::Star ? "*" : "")) << " ";
        }
        o << "] cols=[";
        for (auto const& c : g.ColumnDefinitions()) {
            auto w = c.Width();
            o << (w.GridUnitType == mux::GridUnitType::Auto ? std::string("Auto") : std::to_string(w.Value) + (w.GridUnitType == mux::GridUnitType::Star ? "*" : "")) << " ";
        }
        o << "]";
    }
    try {
        auto v = winrt::Microsoft::UI::Xaml::Hosting::ElementCompositionPreview::GetElementVisual(fe);
        if (auto clip = v.Clip()) {
            o << " visualclip=" << N(std::wstring(winrt::get_class_name(clip)));
            if (auto gc = clip.try_as<winrt::Microsoft::UI::Composition::CompositionGeometricClip>())
                if (auto rr = gc.Geometry().try_as<winrt::Microsoft::UI::Composition::CompositionRoundedRectangleGeometry>())
                    o << "(r=" << rr.CornerRadius().x << ")";
        }
    } catch (...) {
    }
    try {
        namespace comp = winrt::Microsoft::UI::Composition;
        std::function<void(comp::Visual const&, int)> dv = [&](comp::Visual const& v, int lvl) {
            o << " {" << N(std::wstring(winrt::get_class_name(v)));
            auto sz = v.Size();
            o << " " << sz.x << "x" << sz.y;
            if (auto clip = v.Clip()) {
                o << " clip=" << N(std::wstring(winrt::get_class_name(clip)));
                if (auto gc = clip.try_as<comp::CompositionGeometricClip>())
                    if (auto rr = gc.Geometry().try_as<comp::CompositionRoundedRectangleGeometry>())
                        o << "(r=" << rr.CornerRadius().x << ")";
            }
            if (auto cv = v.try_as<comp::ContainerVisual>(); cv && lvl < 3)
                for (auto const& ch : cv.Children()) dv(ch, lvl + 1);
            o << "}";
        };
        if (auto child = winrt::Microsoft::UI::Xaml::Hosting::ElementCompositionPreview::GetElementChildVisual(fe))
            o << " childvisual=", dv(child, 0);
    } catch (...) {
    }
    if (auto tb = fe.try_as<muxc::TextBlock>()) {
        o << " text=\"" << N(std::wstring(tb.Text())) << "\"";
        if (auto f = tb.Foreground().try_as<muxm::SolidColorBrush>()) {
            auto c = f.Color();
            o << " fg=#" << std::hex << (int)c.A << "," << (int)c.R << "," << (int)c.G << "," << (int)c.B << std::dec;
        }
    }
    if (auto reb = fe.try_as<muxc::RichEditBox>()) {
        winrt::hstring t;
        reb.Document().GetText(winrt::Microsoft::UI::Text::TextGetOptions::None, t);
        o << " text=\"" << N(std::wstring(t)) << "\"";
    }
    if (auto ui = fe.try_as<mux::UIElement>()) {
        if (auto tr = ui.RenderTransform().try_as<muxm::TranslateTransform>())
            o << " translate=" << tr.X() << "," << tr.Y();
    }
    try {  // what Dia attached to it: data item, accessible name, tooltip, Canvas position, icon glyph
        if (auto dc = fe.DataContext()) {
            o << " dc=" << N(std::wstring(winrt::get_class_name(dc)));
            if (auto s = dc.try_as<winrt::Windows::Foundation::IStringable>()) o << "(\"" << N(std::wstring(s.ToString())) << "\")";
        }
        namespace ap = winrt::Microsoft::UI::Xaml::Automation;
        if (auto an = ap::AutomationProperties::GetName(fe); !an.empty()) o << " aname=\"" << N(std::wstring(an)) << "\"";
        if (auto ai = ap::AutomationProperties::GetAutomationId(fe); !ai.empty()) o << " aid=\"" << N(std::wstring(ai)) << "\"";
        if (auto tt = muxc::ToolTipService::GetToolTip(fe)) {
            o << " tooltip=" << N(std::wstring(winrt::get_class_name(tt)));
            if (auto s = tt.try_as<wf::IReference<winrt::hstring>>()) o << "(\"" << N(std::wstring(s.Value())) << "\")";
            else if (auto t = tt.try_as<muxc::ToolTip>())
                if (auto c = t.Content().try_as<wf::IReference<winrt::hstring>>()) o << "(\"" << N(std::wstring(c.Value())) << "\")";
        }
        if (auto tg = fe.Tag()) o << " tag=" << N(std::wstring(winrt::get_class_name(tg)));
        if (auto cf = fe.ContextFlyout()) {
            o << " contextflyout=" << N(std::wstring(winrt::get_class_name(cf)));
            if (auto mf = cf.try_as<muxc::MenuFlyout>()) o << "(" << mf.Items().Size() << " items)";
        }
        if (auto b = fe.try_as<muxc::Button>(); b && b.Flyout()) o << " flyout=" << N(std::wstring(winrt::get_class_name(b.Flyout())));
        if (muxm::VisualTreeHelper::GetParent(fe).try_as<muxc::Canvas>())
            o << " canvas=" << muxc::Canvas::GetLeft(fe) << "," << muxc::Canvas::GetTop(fe);
        if (auto fi = fe.try_as<muxc::FontIcon>()) {
            o << " glyph=";
            for (wchar_t ch : std::wstring(fi.Glyph())) o << std::hex << "U+" << (int)ch << std::dec << " ";
            o << "fontsize=" << fi.FontSize() << " font=\"" << N(std::wstring(fi.FontFamily().Source())) << "\"";
        }
    } catch (...) {
    }
    o << "\n";
}

static void RunProbe() {
    std::wstring path = Engine_Dir() + L"\\probe.txt";
    std::ifstream in(path);
    if (!in) return;
    std::string line;
    std::vector<std::wstring> names;
    while (in >> line) names.push_back(std::wstring(line.begin(), line.end()));
    in.close();
    DeleteFileW(path.c_str());
    std::ostringstream o;
    o << "probe on thread " << GetCurrentThreadId() << "\n";
    for (auto& nm : names) {
        if (nm == L"REGIONS") {
            extern void ProbeRegions(std::ostringstream & o);
            ProbeRegions(o);
            continue;
        }
        if (nm.rfind(L"HIT:", 0) == 0) {  // HIT:x,y (window DIPs): the elements under that point, topmost first
            double x = _wtof(nm.c_str() + 4), y = _wtof(nm.c_str() + nm.find(L',') + 1);
            auto roots = FindNodes(L"ContentGroup");
            for (auto h : roots) {
                auto any = Obj<mux::FrameworkElement>(h);
                if (!any || !any.XamlRoot()) continue;
                int n = 0;
                for (auto const& e : muxm::VisualTreeHelper::FindElementsInHostCoordinates(
                         winrt::Windows::Foundation::Point{(float)x, (float)y}, any.XamlRoot().Content(), false)) {
                    auto fe = e.try_as<mux::FrameworkElement>();
                    o << "hit[" << n++ << "] " << N(std::wstring(winrt::get_class_name(e))) << " \"" << (fe ? N(std::wstring(fe.Name())) : "") << "\"\n";
                    if (n > 25) break;
                }
                break;
            }
            continue;
        }
        if (nm == L"COLORS") {  // colorful brushes in use, and where (finding Dia's profile color)
            extern std::string Media_DebugColors();
            o << Media_DebugColors();
            continue;
        }
        if (nm == L"MEDIAFAULT") {  // the media worker's contained fault, made on purpose (for testing)
            extern std::string Media_DebugFault();
            o << Media_DebugFault();
            continue;
        }
        if (nm == L"TABROWS") {  // tab rows as the media card reads them
            extern std::string Media_DebugRows();
            o << Media_DebugRows();
            continue;
        }
        if (nm == L"FOCUS") {  // which element has keyboard focus, and its ancestors
            for (auto h : FindNodes(L"SidebarBorder")) {
                auto any = Obj<mux::FrameworkElement>(h);
                if (!any || !any.XamlRoot()) continue;
                int depth = 0;
                for (auto f = mux::Input::FocusManager::GetFocusedElement(any.XamlRoot()).try_as<mux::DependencyObject>();
                     f && depth < 40; f = muxm::VisualTreeHelper::GetParent(f), depth++)
                    if (auto ffe = f.try_as<mux::FrameworkElement>()) {
                        auto nmf = std::wstring(ffe.Name());
                        o << "focus[" << depth << "] " << N(std::wstring(winrt::get_class_name(ffe))) << " \"" << N(nmf) << "\"\n";
                    }
                break;
            }
            continue;
        }
        bool deep = !nm.empty() && nm.back() == L'*';
        std::wstring name = deep ? nm.substr(0, nm.size() - 1) : nm;
        for (auto h : FindNodes(name)) {
            auto fe = Obj<mux::FrameworkElement>(h);
            if (!fe) continue;
            DescribeElement(o, fe, 0);
            if (deep) {
                std::function<void(mux::DependencyObject, int)> walk = [&](mux::DependencyObject d, int depth) {
                    if (depth > 12) return;
                    int n = muxm::VisualTreeHelper::GetChildrenCount(d);
                    for (int i = 0; i < n; i++) {
                        auto c = muxm::VisualTreeHelper::GetChild(d, i);
                        if (auto cfe = c.try_as<mux::FrameworkElement>()) DescribeElement(o, cfe, depth);
                        walk(c, depth + 1);
                    }
                };
                walk(fe, 1);
            }
        }
    }
    std::ofstream out(Engine_Dir() + L"\\probe.out", std::ios::app);
    out << o.str();
    Log("probe written (%zu names)", names.size());
}

// ---------------------------------------------------------------- states for rules

static thread_local std::map<std::wstring, bool> t_states;

bool Ui_State(const std::wstring& name) {
    auto it = t_states.find(name);
    return it != t_states.end() && it->second;
}

// Visible on screen: the element and every element above it are Visible.
bool ShownOnScreen(mux::FrameworkElement fe) {
    for (mux::DependencyObject d = fe; d; d = muxm::VisualTreeHelper::GetParent(d))
        if (auto u = d.try_as<mux::UIElement>(); u && u.Visibility() != mux::Visibility::Visible) return false;
    return true;
}

// The sidebar is open when it's shown, docked or floating over the page. Closing it collapses the
// grid that holds it.
static bool ComputeSidebarOpen() {
    for (auto h : FindNodes(L"SidebarBorder")) {
        auto fe = Obj<mux::FrameworkElement>(h);
        if (fe && fe.ActualWidth() >= 1 && ShownOnScreen(fe)) return true;
    }
    return false;
}

// A new tab shows Dia's start page (the "Ask anything" page) instead of a website.
static bool ComputeNewTab() {
    for (auto h : FindNodes(L"CardCanvas")) {
        auto fe = Obj<mux::FrameworkElement>(h);
        if (fe && fe.ActualWidth() >= 1 && ShownOnScreen(fe)) return true;
    }
    for (auto h : FindNodes(L"CommandBarContainerRoot")) {
        auto bar = Obj<mux::FrameworkElement>(h);
        if (bar && !InPopover(bar) && bar.ActualWidth() >= 1 && ShownOnScreen(bar)) return true;
    }
    for (auto h : FindNodes(L"AddressRichEditBox")) {
        auto reb = Obj<muxc::RichEditBox>(h);
        if (!reb) continue;
        winrt::hstring t;
        reb.Document().GetText(winrt::Microsoft::UI::Text::TextGetOptions::None, t);
        std::wstring s(t);
        while (!s.empty() && iswspace(s.back())) s.pop_back();
        if (s.empty()) return true;
    }
    return false;
}

// Toolbar in the title bar, the move itself (TitleBarMoveOn), from the tab layout and split view given. Hide
// toolbar and the Arc URL bar in the sidebar lay the toolbar out themselves and take priority over it;
// Centered (Arc for Windows) keeps its strip, which goes up with the toolbar. Split view keeps Dia's layout
// (a toolbar in each pane). The colors stay in all of these.
bool TitleBarMoveWanted(bool split) {
    return Engine_TweakOn(L"titleBar") && !split && !Engine_TweakOn(L"hideToolbar") &&
           !(Engine_TweakOn(L"arcUrlBar") && Engine_TweakValue(L"arcUrlBar") != L"windows");
}

// True for a main window pane's toolbar (inside ContentGroup or our titleBar host);
// false for Dia's built-in Peek overlay card so opening Peek never triggers split view or steals the toolbar.
bool IsMainPaneToolbar(const mux::DependencyObject& d) {
    for (auto p = d; p; p = muxm::VisualTreeHelper::GetParent(p))
        if (auto fe = p.try_as<mux::FrameworkElement>()) {
            auto n = fe.Name();
            if (n == L"ContentGroup" || n == L"diatweaksTitleBar") return true;
        }
    return false;
}

static bool UpdateStates() {
    std::map<std::wstring, bool> now;
    now[L"sidebarOpen"] = ComputeSidebarOpen();
    now[L"newTab"] = ComputeNewTab();
    {  // split view: more than one page toolbar on screen in the same window (two windows aren't a split)
        std::map<void*, int> bars;  // per window (XAML root)
        bool split = false;
        for (auto h : FindNodes(L"NavigationBarContent"))
            if (auto fe = Obj<mux::FrameworkElement>(h); fe && ShownOnScreen(fe) && IsMainPaneToolbar(fe))
                if (auto root = fe.XamlRoot()) split |= ++bars[winrt::get_abi(root)] > 1;
        now[L"split"] = split;
    }
    // Dia's tab layout set to the top bar (Settings > Tabs): the tab strip (TabStripContentHost) sits in
    // the window's top row. Toolbar in the title bar moves that native strip below its toolbar.
    now[L"topTabs"] = false;
    for (auto h : FindNodes(L"TabStripContentHost"))
        if (auto fe = Obj<mux::FrameworkElement>(h); fe && ShownOnScreen(fe)) now[L"topTabs"] = true;
    if (now[L"topTabs"] != Ui_State(L"topTabs")) Log("tab layout: %s", now[L"topTabs"] ? "top bar" : "sidebar");
    // The toolbar is up in the title bar: its rules (tweaks.conf) hold only then.
    now[L"titleBarUp"] = TitleBarMoveWanted(now[L"split"]);
    bool changed = now != t_states;
    t_states = now;
    return changed;
}

static thread_local bool t_adoptPending = false;
static thread_local winrt::event_token t_adoptToken{};

// Dia shows a tab by inserting that tab's view (with its own toolbar) and dropping the previous one.
// Swap our sidebar controls over right before the next frame is drawn, so no stale or half-styled
// frame is ever shown.
static void ScheduleArcAdopt() {
    if (t_adoptPending || (!Engine_TweakOn(L"arcUrlBar") && !Engine_TweakOn(L"floatingNewTab"))) return;
    t_adoptPending = true;
    t_adoptToken = muxm::CompositionTarget::Rendering([](auto&&, auto&&) {
        muxm::CompositionTarget::Rendering(t_adoptToken);
        t_adoptPending = false;
        try {
            UpdateAddressBars();
            // A command bar Dia just opened: placed (centered) before it's ever drawn at Dia's own spot.
            if ((ArcWindowsOn() || Engine_TweakOn(L"floatingNewTab")) && !ArcSidebarOn())
                HookCommandBarPopovers(InNewTabMode());
            UpdateAddressField();
            StyleStartPages();
        } catch (...) {
        }
    });
}

// Toolbar in the title bar: an address box that just opened is centered under its field before its first
// frame is drawn (waiting for the next pass showed it at Dia's spot first, then moved it).
static thread_local bool t_anchorPending = false;
static thread_local winrt::event_token t_anchorToken{};
static void ScheduleAnchor() {
    if (t_anchorPending || !TitleBarMoveOn()) return;
    t_anchorPending = true;
    t_anchorToken = muxm::CompositionTarget::Rendering([](auto&&, auto&&) {
        muxm::CompositionTarget::Rendering(t_anchorToken);
        t_anchorPending = false;
        try {
            HookCommandBarPopovers(true);
        } catch (...) {
        }
    });
}

static thread_local bool t_settingsPending = false;
static thread_local winrt::event_token t_settingsToken{};
static void ScheduleSettingsScan() {
    if (t_settingsPending) return;
    t_settingsPending = true;
    t_settingsToken = muxm::CompositionTarget::Rendering([](auto&&, auto&&) {
        muxm::CompositionTarget::Rendering(t_settingsToken);
        t_settingsPending = false;
        try {
            ScanForSettings();
        } catch (...) {
        }
    });
}

void Ui_ElementAdded(const std::wstring& name) {
    // Inject "Patches" into Dia's Settings sidebar on the next frame (never mutate MenuItems synchronously inside OnVisualTreeChange).
    if (name == L"advanced") ScheduleSettingsScan();
    // A tab's toolbar arrives at Dia's 40 px: thin it (Arc URL bar) before its first frame, or the page under it
    // is drawn 4 px lower for a frame and jumps back.
    if (name == L"NavigationChromeHost" || name == L"NavigationBarHost" || name == L"VariantHost") try {
        UpdateThinToolbar();
    } catch (...) {
    }
    if (name == L"NavigationBarContent" || name == L"AssistantBarHost" || name == L"BackButton" ||
        name == L"CommandBarContainerRoot" || name == L"VariantHost" || name == L"AddressRichEditBox") {
        static int n = 0;
        if (n++ < 40) Log("arc: %s added (%.0f)", N(name).c_str(), NowMs());
        ScheduleArcAdopt();
    }
    if (name == L"PopoverLayoutRoot" || name == L"CommandBarContainerRoot") ScheduleAnchor();
    if (name == L"CommandBarContainerRoot" || name == L"VariantHost") ScheduleNewTabEffect();
    if (name == L"VariantHost") NoteTabView(), ScheduleLastTabCheck();
    if (name == L"NavigationBarContent" || name == L"NavigationBarHost" || name == L"MinimizeButton" ||
        name == L"VariantHost")
        ScheduleToolbarLook();
    if (name == L"NavigationBarHost" || name == L"VariantHost" || name == L"ContentGroup" ||
        name == L"TabStripContentHost" || name == L"SpacePagingScrollViewer") ScheduleTitleBar();
}

void Ui_StateApplied() {
    try {
        UpdateHiddenToolbar();
    } catch (...) {
    }
}

// ---------------------------------------------------------------- watching overridden properties
// When Dia sets a property that a tweak overrides, WinUI calls us synchronously, before the frame is
// drawn, so the engine can put the tweak's value straight back. Without this, Dia's value shows until
// the next re-assert (a visible flash, e.g. the page inset while the sidebar opens or closes).

// With the element itself: a new element can get a destroyed one's handle, and isn't watched yet then.
static thread_local std::map<std::pair<InstanceHandle, std::wstring>, winrt::weak_ref<mux::DependencyObject>> t_watched;

static std::wstring Num(double v) {
    wchar_t b[32];
    swprintf(b, 32, L"%g", v);
    return b;
}

static mux::DependencyProperty PropFor(const mux::DependencyObject& o, const std::wstring& prop) {
    if (prop == L"Margin") return mux::FrameworkElement::MarginProperty();
    if (prop == L"Visibility") return mux::UIElement::VisibilityProperty();
    if (prop == L"Opacity") return mux::UIElement::OpacityProperty();
    if (prop == L"Width") return mux::FrameworkElement::WidthProperty();
    if (prop == L"Height") return mux::FrameworkElement::HeightProperty();
    if (prop == L"CornerRadius") {
        if (o.try_as<muxc::Border>()) return muxc::Border::CornerRadiusProperty();
        if (o.try_as<muxc::Grid>()) return muxc::Grid::CornerRadiusProperty();
        if (o.try_as<muxc::Control>()) return muxc::Control::CornerRadiusProperty();
    }
    if (prop == L"BorderThickness") {
        if (o.try_as<muxc::Border>()) return muxc::Border::BorderThicknessProperty();
        if (o.try_as<muxc::Grid>()) return muxc::Grid::BorderThicknessProperty();
        if (o.try_as<muxc::Control>()) return muxc::Control::BorderThicknessProperty();
    }
    if (prop == L"Padding") {
        if (o.try_as<muxc::Border>()) return muxc::Border::PaddingProperty();
        if (o.try_as<muxc::Grid>()) return muxc::Grid::PaddingProperty();
        if (o.try_as<muxc::Control>()) return muxc::Control::PaddingProperty();
    }
    return nullptr;
}

static std::wstring ValueText(const wf::IInspectable& v) {
    if (!v) return {};
    if (auto t = v.try_as<wf::IReference<mux::Thickness>>()) {
        auto x = t.Value();
        return Num(x.Left) + L"," + Num(x.Top) + L"," + Num(x.Right) + L"," + Num(x.Bottom);
    }
    if (auto c = v.try_as<wf::IReference<mux::CornerRadius>>()) {
        auto x = c.Value();
        return Num(x.TopLeft) + L"," + Num(x.TopRight) + L"," + Num(x.BottomRight) + L"," + Num(x.BottomLeft);
    }
    if (auto d = v.try_as<wf::IReference<double>>()) return Num(d.Value());
    if (auto vis = v.try_as<wf::IReference<mux::Visibility>>())
        return vis.Value() == mux::Visibility::Visible ? L"Visible" : L"Collapsed";
    return {};
}

bool Ui_WatchProperty(InstanceHandle h, const std::wstring& prop) {
    try {
        auto o = Obj<mux::DependencyObject>(h);
        if (!o) return false;
        if (auto it = t_watched.find({h, prop}); it != t_watched.end() && it->second.get() == o) return true;
        auto dp = PropFor(o, prop);
        if (!dp) return false;
        static thread_local size_t pruneAt = 256;
        if (t_watched.size() >= pruneAt) {
            std::erase_if(t_watched, [](auto& e) { return !e.second.get(); });
            pruneAt = (std::max)(size_t(256), t_watched.size() * 2);
        }
        o.RegisterPropertyChangedCallback(dp, [h, prop](mux::DependencyObject const& sender,
                                                        mux::DependencyProperty const& p) {
            try {
                Engine_OnDiaChanged(h, prop, ValueText(sender.ReadLocalValue(p)));
            } catch (...) {
            }
        });
        t_watched.insert_or_assign({h, prop}, winrt::make_weak(o));
        return true;
    } catch (...) {
        return false;
    }
}

// Dia's data bindings on properties the rules override (Engine_* in tap.cpp): the engine can only put a
// value back, which would leave the property frozen at it, so the binding itself is kept here.
static thread_local std::map<std::pair<InstanceHandle, std::wstring>, mux::Data::BindingBase> t_savedBindings;

static mux::DependencyProperty BindingPropFor(const mux::DependencyObject& o, const std::wstring& prop) {
    if (auto dp = PropFor(o, prop)) return dp;
    if (prop == L"IsHitTestVisible") return mux::UIElement::IsHitTestVisibleProperty();
    if (prop == L"MaxWidth") return mux::FrameworkElement::MaxWidthProperty();
    if (prop == L"MinWidth") return mux::FrameworkElement::MinWidthProperty();
    if (prop == L"MaxHeight") return mux::FrameworkElement::MaxHeightProperty();
    if (prop == L"MinHeight") return mux::FrameworkElement::MinHeightProperty();
    if (prop == L"HorizontalAlignment") return mux::FrameworkElement::HorizontalAlignmentProperty();
    if (prop == L"VerticalAlignment") return mux::FrameworkElement::VerticalAlignmentProperty();
    return nullptr;
}

bool Ui_SaveBinding(InstanceHandle h, const std::wstring& prop) {
    try {
        auto fe = Obj<mux::FrameworkElement>(h);
        if (!fe) return false;
        auto dp = BindingPropFor(fe, prop);
        if (!dp) return false;
        auto be = fe.GetBindingExpression(dp);
        if (!be || !be.ParentBinding()) return false;
        t_savedBindings.insert_or_assign(std::make_pair(h, prop), be.ParentBinding());
        return true;
    } catch (...) {
        return false;
    }
}

bool Ui_RestoreBinding(InstanceHandle h, const std::wstring& prop) {
    auto it = t_savedBindings.find({h, prop});
    if (it == t_savedBindings.end()) return false;
    auto binding = it->second;
    t_savedBindings.erase(it);
    try {
        auto fe = Obj<mux::FrameworkElement>(h);
        if (!fe) return false;
        auto dp = BindingPropFor(fe, prop);
        if (!dp) return false;
        fe.SetBinding(dp, binding);
        return true;
    } catch (...) {
        return false;
    }
}

void Ui_ForgetBinding(InstanceHandle h, const std::wstring& prop) { t_savedBindings.erase({h, prop}); }

// ---------------------------------------------------------------- tick

bool Ui_Tick() {
    static thread_local int tick = 0;
    tick++;
    if (tick == 20) {
        size_t n = 0;
        Engine_ForEachNode([&](const NodeRef&) { n++; });
        Log("ui running on thread %lu (%zu elements)", GetCurrentThreadId(), n);
    }
    bool changed = false;
    const char* stage = "states";  // which step failed, for the log
    static thread_local int disabledCleanTicks = 0;
    bool disabled = Engine_Disabled();
    if (!disabled) disabledCleanTicks = 0;
    try {
        if (disabled && disabledCleanTicks >= 3) {
            if (tick % 5 == 0) {
                stage = "settings";
                ScanForSettings();
                SyncToggles();
                SyncUpdates();
                RunProbe();
            }
            return false;
        }
        if (disabled || tick % 2 == 0) changed = UpdateStates();
        UpdateAddressWheelHook();
        UpdateFloatingNewTabHook();
        KeepMenusOpen();
        stage = "arc";
        UpdateAddressBars();
        stage = "startPages";
        StyleStartPages();
        UpdateNewTabEffect();
        UpdateThinToolbar();
        UpdateAddressButtonHover();
        stage = "titleBar";
        // Guarded on its own: a failure here must not skip the rest of the tick (settings among them, where
        // the patch is switched off).
        try {
            UpdateTitleBar();
            UpdateCaptionsForToolbar();
            HookAddressClicks();
            // (New popovers are hooked as Dia adds them, ScheduleAnchor, and every few ticks by the look pass.)
        } catch (winrt::hresult_error const& e) {
            static int logged = 0;
            if (logged < 20) logged++, Log("ui tick error 0x%08lx (titleBar)", (unsigned long)e.code());
        } catch (...) {
            static int logged = 0;
            if (logged < 20) logged++, Log("ui tick error (titleBar)");
        }
        stage = "commandBar";
        if ((ArcWindowsOn() || FloatingNewTabOn()) && !ArcSidebarOn())
            HookCommandBarPopovers();  // (Arc mode hooks them already)
        if (tick % 3 == 0) HookSidebarNewTabButtons();
        HookStartPageBoxes();
        CheckLastTabClosed();
        stage = "media";
        Media_Tick();
        if (disabled || tick % 3 == 0) {
            stage = "look";
            UpdateToolbarLook();
            UpdateAddressField();
            UpdateChatButtonHover();
            UpdateLoadingClip();
            UpdateBookmarkInMenu();
            UpdateTabChatIndicators();
            AlignSidebarHeader();
        }
        if (disabled || tick % 3 == 1) UpdateDownloadsFolderButton();
        if (disabled) disabledCleanTicks++;
        if (tick % 5 == 0) {
            stage = "settings";
            ScanForSettings();
            SyncToggles();
            SyncUpdates();
            RunProbe();
        }
    } catch (winrt::hresult_error const& e) {
        Log("ui tick error 0x%08lx (%s)", (unsigned long)e.code(), stage);
    } catch (...) {
        Log("ui tick error (%s)", stage);
    }
    return changed;
}

// The address Dia shows at the bottom left of a window while the pointer is over a link: empty when the
// pointer isn't on one. Dia sets the text as soon as the pointer reaches a link and clears it when it
// leaves; the bubble itself only fades in a moment later, so its visibility isn't waited for.
std::wstring Ui_HoveredLink(HWND top) {
    try {
        for (auto h : FindNodes(L"StatusText")) {
            auto tb = Obj<muxc::TextBlock>(h);
            if (!tb || !tb.XamlRoot() || TopWindowFor(tb.XamlRoot()) != top) continue;
            std::wstring text(tb.Text());
            if (text.empty())
                for (auto const& in : tb.Inlines())
                    if (auto run = in.try_as<winrt::Microsoft::UI::Xaml::Documents::Run>()) text += run.Text();
            if (!text.empty()) return text;
        }
    } catch (...) {
    }
    return L"";
}
