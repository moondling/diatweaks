// ui_look.cpp - how the toolbar and address field look (colors, address text, sidebar corners), and the
// small tweaks: Bookmark in the site menu, downloads folder, chat button, loading line, tab chat icons.

#include "ui_common.h"

// ---------------------------------------------------------------- code-driven tweaks

// The main browser windows on this thread: the DesktopWindowXamlSource roots that hold a sidebar.
static std::vector<InstanceHandle> BrowserRoots() {
    std::vector<InstanceHandle> roots;
    for (auto sb : FindNodes(L"SidebarBorder")) {
        InstanceHandle p = sb, last = sb;
        while (p) last = p, p = Engine_Parent(p);
        if (Engine_Type(last) == L"Microsoft.UI.Xaml.Hosting.DesktopWindowXamlSource" &&
            std::find(roots.begin(), roots.end(), last) == roots.end())
            roots.push_back(last);
    }
    return roots;
}

// The element directly under the window's ClientAreaPresenter: it paints the sidebar/tab-bar color.
static muxc::Panel WindowBackgroundPanel(InstanceHandle root) {
    InstanceHandle found = 0;
    Engine_ForEachNode([&](const NodeRef& r) {
        if (found || r.type != L"Microsoft.UI.Xaml.Controls.Grid") return;
        InstanceHandle up = Engine_Parent(r.handle);
        if (Engine_Name(up) != L"ClientAreaPresenter") return;
        InstanceHandle p = up, last = up;
        while (p) last = p, p = Engine_Parent(p);
        if (last == root) found = r.handle;
    });
    return Obj<muxc::Panel>(found);
}

// --- Sidebar colors for the toolbar (part of Toolbar in the title bar): Dia paints the toolbar strip
// (and tints its icons and the window buttons) in the site's color. With this on, the strip is
// see-through, so the sidebar's color or the window material behind it shows, and icons and text take
// the sidebar's text color.
struct LookSaved {
    winrt::weak_ref<mux::DependencyObject> el;
    mux::DependencyProperty dp{nullptr};
    wf::IInspectable value{nullptr};          // Dia's local value; null = none
    mux::Data::BindingBase binding{nullptr};  // or Dia's binding
    int64_t token = 0;
};
static thread_local std::map<std::pair<void*, void*>, LookSaved> t_look;
static thread_local muxm::Brush t_lookText{nullptr};
static thread_local bool t_lookPending = false;
static thread_local winrt::event_token t_lookToken{};
static void ScheduleAddressTextRefresh();

// Toolbar in the title bar: the toolbar comes in the sidebar's colors (with Dia's site colors up there it
// clashed, and the page's rounded top corners come with these). Off: Dia's own, adaptive colors.
bool TitleBarOn() { return Engine_TweakOn(L"titleBar"); }
// The move itself (see TitleBarMoveWanted).
bool TitleBarMoveOn() { return TitleBarMoveWanted(Ui_State(L"split")); }
// The sidebar's colors come with Toolbar in the title bar only: Centered (Arc for Windows) keeps Dia's
// toolbar colors, following the site, unless that's on too.
bool ToolbarSidebar() { return TitleBarOn(); }

static muxm::Brush LookClear() {
    static thread_local muxm::Brush b = muxm::SolidColorBrush(Rgba(0, 0, 0, 0));
    return b;
}

// The sidebar's text color, taken from Dia's ⌄ button in the sidebar header (as the Arc URL bar does).
muxm::Brush SidebarTextBrush() {
    for (auto h : FindNodes(L"OverflowButton")) {
        bool inHeader = false;
        for (auto p = Engine_Parent(h); p && !inHeader; p = Engine_Parent(p)) inHeader = Engine_Name(p) == L"WindowDragHeader";
        if (!inHeader) continue;
        if (auto c = Obj<muxc::Control>(h))
            if (auto b = c.Foreground()) return b;
    }
    return BrushRes(L"TextFillColorPrimaryBrush", Rgba(0xff, 0xff, 0xff));
}

static mux::DependencyProperty LookForegroundDp(const mux::DependencyObject& d) {
    if (d.try_as<muxc::Control>()) return muxc::Control::ForegroundProperty();
    if (d.try_as<muxc::IconElement>()) return muxc::IconElement::ForegroundProperty();
    if (d.try_as<muxc::TextBlock>()) return muxc::TextBlock::ForegroundProperty();
    if (d.try_as<muxc::ContentPresenter>()) return muxc::ContentPresenter::ForegroundProperty();
    return nullptr;
}

static muxm::Brush SidebarHoverBrush();
static muxm::Brush LookWant(const mux::DependencyProperty& dp, mux::DependencyObject d = nullptr) {
    if (dp == muxc::Control::BackgroundProperty()) return LookClear();
    if (dp == muxc::Panel::BackgroundProperty() || dp == muxc::Border::BackgroundProperty()) {
        for (int i = 0; d && i < 8; ++i, d = muxm::VisualTreeHelper::GetParent(d))
            if (auto button = d.try_as<muxc::Primitives::ButtonBase>()) {
                if (dp == muxc::Panel::BackgroundProperty() && FindByName(button, L"BackgroundBorder")) return LookClear();
                if (button.IsPressed()) return BrushRes(L"SubtleFillColorTertiaryBrush", Rgba(0xff, 0xff, 0xff, 0x0a));
                return button.IsPointerOver() ? SidebarHoverBrush() : LookClear();
            }
        return dp == muxc::Panel::BackgroundProperty() ? LookClear() : nullptr;
    }
    return t_lookText;  // foregrounds and icon fills
}

// Remember Dia's value (local or bound) for this property.
static void LookRemember(LookSaved& s, const mux::DependencyObject& d) {
    s.value = nullptr, s.binding = nullptr;
    if (auto fe = d.try_as<mux::FrameworkElement>())
        if (auto be = fe.GetBindingExpression(s.dp)) {
            s.binding = be.ParentBinding();
            return;
        }
    auto v = d.ReadLocalValue(s.dp);
    if (v && v != mux::DependencyProperty::UnsetValue()) s.value = v;
}

static void LookOverride(const mux::DependencyObject& d, const mux::DependencyProperty& dp) {
    auto key = std::make_pair(winrt::get_abi(d), winrt::get_abi(dp));
    auto want = LookWant(dp, d);
    if (!want) return;
    if (!t_look.count(key)) {
        LookSaved s;
        s.el = winrt::make_weak(d);
        s.dp = dp;
        bool isBtnBg = dp == muxc::Border::BackgroundProperty() &&
                       d.try_as<mux::FrameworkElement>() &&
                       d.as<mux::FrameworkElement>().Name() == L"BackgroundBorder";
        if (!isBtnBg) LookRemember(s, d);
        // Dia re-tints when the site changes: put the sidebar look straight back, before the frame is drawn,
        // and keep Dia's new value for when the tweak is turned off.
        s.token = d.RegisterPropertyChangedCallback(dp, [key](mux::DependencyObject const& o, mux::DependencyProperty const& p) {
            if (!ToolbarSidebar()) return;
            auto it = t_look.find(key);
            auto want = LookWant(p, o);
            if (it == t_look.end() || !want || o.ReadLocalValue(p) == want) return;
            // Never record transient VSM hover/pressed brushes on button BackgroundBorders as Dia's rest value.
            bool isBtnBg = p == muxc::Border::BackgroundProperty() &&
                           o.try_as<mux::FrameworkElement>() &&
                           o.as<mux::FrameworkElement>().Name() == L"BackgroundBorder";
            if (!isBtnBg) LookRemember(it->second, o);
            o.SetValue(p, want);
        });
        t_look[key] = s;
    }
    if (d.ReadLocalValue(dp) != want) d.SetValue(dp, want);
}

// Dia keeps each toolbar's site palette in the strip's own resources (NavigationBarBackgroundBrush,
// ButtonBackgroundPointerOver, SubtleFillColorSecondaryBrush for the address field's hover,
// ControlFillColorDefaultBrush for the Chat button, ...). Those brushes are recolored to the app's own
// values for the same keys, the ones the sidebar uses, so hover and pressed states look like the sidebar's.
struct PaletteSaved {
    winrt::weak_ref<muxm::SolidColorBrush> brush;
    winrt::Windows::UI::Color dia{}, want{};
    int64_t token = 0;
};
static thread_local std::map<void*, PaletteSaved> t_palette;

static void LookPalette(const mux::FrameworkElement& strip) {
    for (auto const& kv : strip.Resources()) {
        auto key = kv.Key().try_as<wf::IReference<winrt::hstring>>();
        auto b = kv.Value().try_as<muxm::SolidColorBrush>();
        if (!key || !b) continue;
        winrt::Windows::UI::Color want{};  // the strip itself: see-through
        if (key.Value() != L"NavigationBarBackgroundBrush") {
            auto app = Resource(key.Value().c_str()).try_as<muxm::SolidColorBrush>();
            if (!app || app == b) continue;
            want = app.Color();
        }
        void* id = winrt::get_abi(b);
        auto it = t_palette.find(id);
        if (it == t_palette.end()) {
            PaletteSaved p;
            p.brush = winrt::make_weak(b);
            p.dia = b.Color();
            // Dia recolors the palette when the site changes: keep its color for later, put ours back.
            p.token = b.RegisterPropertyChangedCallback(muxm::SolidColorBrush::ColorProperty(),
                                                        [id](mux::DependencyObject const& o, auto&&) {
                                                            auto it = t_palette.find(id);
                                                            if (it == t_palette.end()) return;
                                                            auto br = o.as<muxm::SolidColorBrush>();
                                                            if (br.Color() == it->second.want) return;
                                                            it->second.dia = br.Color();
                                                            br.Color(it->second.want);
                                                        });
            it = t_palette.emplace(id, p).first;
        }
        it->second.want = want;
        if (b.Color() != want) b.Color(want);
    }
}

thread_local std::map<void*, FieldHover> t_fieldHover;

struct DefaultTrailingHover {
    mux::FrameworkElement stack{nullptr};
    mux::Data::BindingBase opacityBinding{nullptr}, hitBinding{nullptr};
    wf::IInspectable opacityLocal{nullptr}, hitLocal{nullptr};
};
static thread_local std::map<void*, DefaultTrailingHover> t_defaultTrailingHover;

static void RestoreDefaultTrailing(void* id) {
    auto it = t_defaultTrailingHover.find(id);
    if (it == t_defaultTrailingHover.end()) return;
    auto& s = it->second;
    auto restore = [&](const mux::DependencyProperty& dp, const mux::Data::BindingBase& binding, const wf::IInspectable& local) {
        if (binding) s.stack.SetBinding(dp, binding);
        else if (local && local != mux::DependencyProperty::UnsetValue()) s.stack.SetValue(dp, local);
        else s.stack.ClearValue(dp);
    };
    restore(mux::UIElement::OpacityProperty(), s.opacityBinding, s.opacityLocal);
    restore(mux::UIElement::IsHitTestVisibleProperty(), s.hitBinding, s.hitLocal);
    t_defaultTrailingHover.erase(it);
}

void RestoreAllDefaultTrailing() {
    while (!t_defaultTrailingHover.empty()) RestoreDefaultTrailing(t_defaultTrailingHover.begin()->first);
}

static muxm::Brush SidebarHoverBrush() {
    return BrushRes(L"SubtleFillColorSecondaryBrush", Rgba(0xff, 0xff, 0xff, 0x0f));
}

static muxm::Brush FixedAddressFill() {
    if (Engine_TweakOn(L"arcUrlBar")) return LookClear();
    if (Engine_TweakOn(L"alwaysShowAddressField"))
        return BrushRes(L"ControlFillColorDefaultBrush", Rgba(0xff, 0xff, 0xff, 0x0f));
    return nullptr;
}

static bool VisibleFill(const muxm::Brush& b) {
    if (!b || b.Opacity() == 0) return false;
    auto s = b.try_as<muxm::SolidColorBrush>();
    return !s || s.Color().A != 0;
}

static void LookField(const muxc::Border& bar) {
    void* id = winrt::get_abi(bar);
    if (!t_fieldHover.count(id)) {
        FieldHover f;
        f.bar = winrt::make_weak(bar);
        f.dia = bar.Background();
        f.token = bar.RegisterPropertyChangedCallback(muxc::Border::BackgroundProperty(), [id](mux::DependencyObject const& o, auto&&) {
            if (!ToolbarSidebar()) return;
            auto it = t_fieldHover.find(id);
            if (it == t_fieldHover.end()) return;
            auto b = o.as<muxc::Border>();
            auto cur = b.Background();
            auto fixed = FixedAddressFill();
            auto want = fixed ? fixed : SidebarHoverBrush();
            if (cur == want) return;
            if (auto solid = cur.try_as<muxm::SolidColorBrush>())
                if (auto neutral = want.try_as<muxm::SolidColorBrush>(); neutral && solid.Color() == neutral.Color()) return;
            it->second.dia = cur;
            if (fixed || it->second.over || VisibleFill(cur)) b.Background(want);
        });
        t_fieldHover[id] = f;
        // In the title bar the address editor is click-through, so Dia cannot drive its usual
        // hover state. Track the field itself when the native toolbar is selected.
        auto hover = [id](bool over) {
            if (!ToolbarSidebar() || Engine_TweakOn(L"arcUrlBar") || Engine_TweakOn(L"alwaysShowAddressField")) return;
            auto it = t_fieldHover.find(id);
            if (it == t_fieldHover.end()) return;
            if (it->second.over == over) return;
            it->second.over = over;
            if (auto b = it->second.bar.get()) {
                if (!over) RestoreDefaultTrailing(id);
                else if (!t_defaultTrailingHover.count(id)) {
                    if (auto stack = FindByName(b, L"UrlBarTrailingStack")) {
                        DefaultTrailingHover state;
                        state.stack = stack;
                        auto opacity = mux::UIElement::OpacityProperty(), hit = mux::UIElement::IsHitTestVisibleProperty();
                        if (auto be = stack.GetBindingExpression(opacity)) state.opacityBinding = be.ParentBinding();
                        else state.opacityLocal = stack.ReadLocalValue(opacity);
                        if (auto be = stack.GetBindingExpression(hit)) state.hitBinding = be.ParentBinding();
                        else state.hitLocal = stack.ReadLocalValue(hit);
                        t_defaultTrailingHover.emplace(id, state);
                        stack.Opacity(1);
                        stack.IsHitTestVisible(true);
                    }
                }
                b.Background(over ? SidebarHoverBrush() : LookClear());
            }
        };
        t_fieldHover[id].entered = bar.PointerEntered([hover](auto&&, auto&&) {
            hover(true);
            ScheduleAddressTextRefresh();
        });
        t_fieldHover[id].exited = bar.PointerExited([hover](wf::IInspectable const& sender,
                                                           mux::Input::PointerRoutedEventArgs const& e) {
            ScheduleAddressTextRefresh();
            auto b = sender.try_as<muxc::Border>();
            if (b) {
                auto p = e.GetCurrentPoint(b).Position();
                // PointerExited bubbles from children too. Moving from the field onto its star or
                // menu must not clear and redraw the field's hover background.
                if (p.X >= 0 && p.Y >= 0 && p.X < b.ActualWidth() && p.Y < b.ActualHeight()) return;
            }
            hover(false);
        });
    }
    auto fixed = FixedAddressFill();
    if (fixed || VisibleFill(bar.Background())) bar.Background(fixed ? fixed : SidebarHoverBrush());
}

// The address text: Dia colors it run by run inside the text (the site part dim, the page title bright,
// both in site colors). Sidebar: the bright part gets the sidebar's text color, the dim part its secondary
// text color. Left alone while you type.
struct AddressRun {
    int start, end;
    winrt::Windows::UI::Color color;
};
struct AddressSaved {
    winrt::weak_ref<muxc::RichEditBox> box;
    winrt::hstring text;
    std::vector<AddressRun> dia;  // Dia's colors, for Adaptive
};
static thread_local std::map<void*, AddressSaved> t_address;
static thread_local std::vector<winrt::weak_ref<mux::DependencyObject>> t_addressHooked;
static winrt::Windows::UI::Color SiteColorFor(mux::DependencyObject d);

static winrt::Windows::UI::Color BrushColor(const muxm::Brush& b, winrt::Windows::UI::Color fallback) {
    if (auto s = b.try_as<muxm::SolidColorBrush>()) return s.Color();
    return fallback;
}

static std::vector<AddressRun> AddressRuns(const winrt::Microsoft::UI::Text::RichEditTextDocument& doc, int len) {
    std::vector<AddressRun> runs;
    for (int i = 0; i < len && runs.size() < 64;) {
        auto r = doc.GetRange(i, i + 1);
        r.Expand(winrt::Microsoft::UI::Text::TextRangeUnit::CharacterFormat);
        int end = (std::max)(r.EndPosition(), i + 1);
        AddressRun run{(std::max)(r.StartPosition(), i), end, r.CharacterFormat().ForegroundColor()};
        runs.push_back(run);
        i = end;
    }
    return runs;
}

static void LookAddressText(const muxc::RichEditBox& box) {
    void* id = winrt::get_abi(box);
    if (!t_address.count(id)) {
        AddressSaved a;
        a.box = winrt::make_weak(box);
        t_address[id] = a;
    }
    if (FirstSeen(t_addressHooked, box.as<mux::DependencyObject>())) {
        // Dia rewrites the address (and its colors) on navigation and when you leave the field.
        box.TextChanged([](auto&&, auto&&) { ScheduleToolbarLook(); });
        box.LostFocus([](auto&&, auto&&) { ScheduleToolbarLook(); });
    }
    if (box.FocusState() != mux::FocusState::Unfocused) return;
    auto doc = box.Document();
    winrt::hstring text;
    doc.GetText(winrt::Microsoft::UI::Text::TextGetOptions::None, text);
    auto primary = BrushColor(t_lookText, Rgba(0xff, 0xff, 0xff));
    auto secondary = BrushColor(BrushRes(L"TextFillColorSecondaryBrush", Rgba(0xc5, 0xc5, 0xc5)), Rgba(0xc5, 0xc5, 0xc5));
    int under = primary.R + primary.G + primary.B > 384 ? 0x2b : 0xf3;  // the bar behind: dark or light theme
    secondary = {255, (uint8_t)((secondary.R * secondary.A + under * (255 - secondary.A)) / 255),
                 (uint8_t)((secondary.G * secondary.A + under * (255 - secondary.A)) / 255),
                 (uint8_t)((secondary.B * secondary.A + under * (255 - secondary.A)) / 255)};
    primary.A = 255;
    auto runs = AddressRuns(doc, (int)text.size());
    bool plain = true;
    for (auto& r : runs) plain &= r.color == primary || r.color == secondary;
    if (plain) return;
    // The part Dia emphasizes stands out most from the site's color (darker on light sites, lighter on dark).
    auto lum = [](winrt::Windows::UI::Color c) { return 0.2126 * c.R + 0.7152 * c.G + 0.0722 * c.B; };
    double site = lum(SiteColorFor(box));
    auto contrast = [&](winrt::Windows::UI::Color c) { return std::abs(lum(c) - site); };
    double top = 0;
    for (auto& r : runs)
        if (r.end - r.start > 1 || runs.size() == 1) top = (std::max)(top, contrast(r.color));  // (not the trailing newline)
    auto& saved = t_address[id];
    saved.text = text;
    saved.dia = runs;
    doc.BatchDisplayUpdates();
    for (auto& r : runs) {
        auto range = doc.GetRange(r.start, r.end);
        range.CharacterFormat().ForegroundColor(contrast(r.color) >= top - 1 ? primary : secondary);
    }
    doc.ApplyDisplayUpdates();
}

static void AddressRestoreAll() {
    for (auto& [id, a] : t_address) {
        auto box = a.box.get();
        if (!box || a.dia.empty()) continue;
        auto doc = box.Document();
        winrt::hstring text;
        doc.GetText(winrt::Microsoft::UI::Text::TextGetOptions::None, text);
        if (text != a.text) continue;  // Dia has written it anew: its own colors already
        doc.BatchDisplayUpdates();
        for (auto& r : a.dia) doc.GetRange(r.start, r.end).CharacterFormat().ForegroundColor(r.color);
        doc.ApplyDisplayUpdates();
    }
    t_address.clear();
}

// Dia's color for the site in the toolbar this element is in (kept from before the palette was recolored).
static winrt::Windows::UI::Color SiteColorFor(mux::DependencyObject d) {
    auto key = box_value(L"NavigationBarBackgroundBrush");
    for (int i = 0; d && i < 40; i++, d = muxm::VisualTreeHelper::GetParent(d))
        if (auto fe = d.try_as<mux::FrameworkElement>(); fe && fe.Resources().HasKey(key))
            if (auto b = fe.Resources().Lookup(key).try_as<muxm::SolidColorBrush>()) {
                auto it = t_palette.find(winrt::get_abi(b));
                return it != t_palette.end() ? it->second.dia : b.Color();
            }
    return Rgba(0x2b, 0x2b, 0x2b);
}

static void PaletteRestoreAll() {
    RestoreAllDefaultTrailing();
    AddressRestoreAll();
    for (auto& [id, f] : t_fieldHover)
        if (auto bar = f.bar.get()) {
            bar.UnregisterPropertyChangedCallback(muxc::Border::BackgroundProperty(), f.token);
            bar.PointerEntered(f.entered);
            bar.PointerExited(f.exited);
            if (bar.Background() == SidebarHoverBrush()) bar.Background(f.dia);
        }
    t_fieldHover.clear();
    for (auto& [id, p] : t_palette)
        if (auto b = p.brush.get()) {
            b.UnregisterPropertyChangedCallback(muxm::SolidColorBrush::ColorProperty(), p.token);
            b.Color(p.dia);
        }
    t_palette.clear();
}

// Still in the toolbar or the window buttons (the Arc URL bar moves toolbar buttons into the sidebar,
// where they keep the sidebar color it gave them).
static bool LookInChrome(mux::DependencyObject d) {
    for (int i = 0; d && i < 40; i++, d = muxm::VisualTreeHelper::GetParent(d))
        if (auto fe = d.try_as<mux::FrameworkElement>();
            fe && (fe.Name() == L"NavigationBarHost" || fe.Name() == L"RootGrid" || fe.Name() == L"diatweaksArcWinStrip" ||
                   fe.Name() == L"diatweaksTopChrome" || fe.Name() == L"TabStripContentHost"))
            return true;
    return false;
}

static bool LookInToolbar(mux::DependencyObject d) {
    for (int i = 0; d && i < 40; ++i, d = muxm::VisualTreeHelper::GetParent(d))
        if (auto fe = d.try_as<mux::FrameworkElement>(); fe &&
            (fe.Name() == L"NavigationBarHost" || fe.Name() == L"diatweaksArcWinStrip" || fe.Name() == L"diatweaksTopChrome"))
            return true;
    return false;
}

// Dia can recolor individual address runs during a hover animation without changing
// the text. Refresh through that transition instead of waiting for the periodic tick.
static thread_local ULONGLONG t_addressRefreshUntil = 0;
static thread_local winrt::event_token t_addressRefreshToken{};
static thread_local bool t_addressRefreshPending = false;
static void ScheduleAddressTextRefresh() {
    if (!ToolbarSidebar() || Engine_TweakOn(L"arcUrlBar")) return;
    t_addressRefreshUntil = GetTickCount64() + 400;
    if (t_addressRefreshPending) return;
    t_addressRefreshPending = true;
    t_addressRefreshToken = muxm::CompositionTarget::Rendering([](auto&&, auto&&) {
        if (!ToolbarSidebar() || Engine_TweakOn(L"arcUrlBar") || GetTickCount64() >= t_addressRefreshUntil) {
            muxm::CompositionTarget::Rendering(t_addressRefreshToken);
            t_addressRefreshPending = false;
            return;
        }
        try {
            for (auto h : FindNodes(L"AddressRichEditBox"))
                if (auto box = Obj<muxc::RichEditBox>(h); box && LookInChrome(box)) LookAddressText(box);
        } catch (...) {
        }
    });
}

// The page can receive wheel input in its own child window. Forward only wheel
// notifications to the XAML thread; never consume the input or inspect its contents.
static LowLevelHookThread g_addressWheelHook;
static std::atomic<HWND> g_addressWheelWindow{nullptr};
static std::atomic<bool> g_addressWheelPosted{false};
static DWORD g_addressWheelThread = 0;
static constexpr UINT WM_ADDRESS_WHEEL = WM_APP + 0x573;

static LRESULT CALLBACK AddressWheelWindowProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_ADDRESS_WHEEL) {
        g_addressWheelPosted = false;
        try { ScheduleAddressTextRefresh(); } catch (...) {}
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static LRESULT CALLBACK AddressWheelProc(int code, WPARAM wp, LPARAM lp) {
    if (code == HC_ACTION && (wp == WM_MOUSEWHEEL || wp == WM_MOUSEHWHEEL)) {
        DWORD pid = 0;
        GetWindowThreadProcessId(GetForegroundWindow(), &pid);
        auto hwnd = g_addressWheelWindow.load();
        if (pid == GetCurrentProcessId() && hwnd && !g_addressWheelPosted.exchange(true))
            if (!PostMessageW(hwnd, WM_ADDRESS_WHEEL, 0, 0)) g_addressWheelPosted = false;
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}

void UpdateAddressWheelHook() {
    bool on = ToolbarSidebar() && !Engine_TweakOn(L"arcUrlBar");
    if (!g_addressWheelThread) {
        if (!on) return;
        bool hasField = false;
        for (auto h : FindNodes(L"AddressRichEditBox"))
            if (auto box = Obj<muxc::RichEditBox>(h); box && box.IsLoaded()) { hasField = true; break; }
        if (!hasField) return;
        WNDCLASSW wc{};
        wc.lpfnWndProc = AddressWheelWindowProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"DiaTweaksAddressWheel";
        RegisterClassW(&wc);
        auto hwnd = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, nullptr);
        if (!hwnd) return;
        g_addressWheelWindow = hwnd;
        g_addressWheelThread = GetCurrentThreadId();
    }
    if (GetCurrentThreadId() != g_addressWheelThread) return;
    static bool failed = false;
    if (!on) failed = false;
    if (on == g_addressWheelHook.Running() || (on && failed)) return;
    if (on) {
        if (!g_addressWheelHook.Start(AddressWheelProc, nullptr)) {
            failed = true;
            Log("address wheel: hook failed %lu", g_addressWheelHook.Error());
        }
    } else {
        g_addressWheelHook.Stop();
        g_addressWheelPosted = false;
    }
}

static void LookRestoreAll() {
    for (auto& [k, s] : t_look) {
        auto d = s.el.get();
        if (!d) continue;
        try {
            d.UnregisterPropertyChangedCallback(s.dp, s.token);
            if (!LookInChrome(d)) continue;
            if (s.binding) d.as<mux::FrameworkElement>().SetBinding(s.dp, s.binding);
            else if (s.value) d.SetValue(s.dp, s.value);
            else d.ClearValue(s.dp);
        } catch (...) {
        }
    }
    t_look.clear();
}

// Icons and text under the toolbar or the window buttons: buttons always (Dia colors them through their
// style), anything inside only where Dia set a color of its own.
static void LookWalk(const mux::DependencyObject& d, int depth) {
    if (!d || depth > 16) return;
    if (auto fe = d.try_as<mux::FrameworkElement>(); fe && LookInToolbar(fe)) LookPalette(fe);
    if (auto button = d.try_as<muxc::Primitives::ButtonBase>(); button && LookInToolbar(button)) {
        LookOverride(button, muxc::Control::BackgroundProperty());
        if (auto root = FindVisual(button, [](const mux::DependencyObject& d) { return (bool)d.try_as<muxc::Grid>(); }).try_as<muxc::Grid>())
            LookOverride(root, muxc::Panel::BackgroundProperty());
        if (auto border = FindByName(button, L"BackgroundBorder").try_as<muxc::Border>())
            LookOverride(border, muxc::Border::BackgroundProperty());
        static thread_local std::vector<winrt::weak_ref<muxc::Primitives::ButtonBase>> hooked;
        bool known = false;
        for (auto& w : hooked) known |= w.get() == button;
        if (!known) {
            hooked.erase(std::remove_if(hooked.begin(), hooked.end(), [](auto& w) { return !w.get(); }), hooked.end());
            hooked.push_back(winrt::make_weak(button));
            auto refresh = [](wf::IInspectable const& sender, auto&&) {
                if (!ToolbarSidebar()) return;
                ScheduleAddressTextRefresh();
                auto owner = sender.try_as<muxc::Primitives::ButtonBase>();
                if (owner && LookInToolbar(owner))
                    if (auto border = FindByName(owner, L"BackgroundBorder").try_as<muxc::Border>())
                        LookOverride(border, muxc::Border::BackgroundProperty());
                    else if (auto root = FindVisual(owner, [](const mux::DependencyObject& d) { return (bool)d.try_as<muxc::Grid>(); }).try_as<muxc::Grid>())
                        LookOverride(root, muxc::Panel::BackgroundProperty());
            };
            button.PointerEntered(refresh);
            button.PointerExited(refresh);
            button.RegisterPropertyChangedCallback(muxc::Primitives::ButtonBase::IsPressedProperty(), refresh);
        }
    }
    // Not the address box: setting its foreground recolors all of its text, wiping Dia's (or our) colors
    // for the site and the title. Its text is colored run by run instead (LookAddressText).
    if (auto dp = d.try_as<muxc::RichEditBox>() ? nullptr : LookForegroundDp(d)) {
        bool own = d.try_as<muxc::Primitives::ButtonBase>() != nullptr;
        if (!own) {
            auto v = d.ReadLocalValue(dp);
            own = v && v != mux::DependencyProperty::UnsetValue();
        }
        if (!own)
            if (auto fe = d.try_as<mux::FrameworkElement>()) own = fe.GetBindingExpression(dp) != nullptr;
        if (own) LookOverride(d, dp);
    }
    if (auto path = d.try_as<muxsh::Path>(); path && path.Name() == L"ChatButtonIcon")  // a filled shape
        LookOverride(d, muxsh::Shape::FillProperty());
    int n = muxm::VisualTreeHelper::GetChildrenCount(d);
    for (int i = 0; i < n; i++) LookWalk(muxm::VisualTreeHelper::GetChild(d, i), depth + 1);
}

// The page is a cross-compositor surface. Its own RectangleClip controls visible
// corners; a geometric clip on the outer XAML host does not round that surface.
struct SidebarPageClip {
    winrt::weak_ref<mux::FrameworkElement> element;
    winrt::Microsoft::UI::Composition::Visual visual{nullptr};
    winrt::Microsoft::UI::Composition::RectangleClip clip{nullptr};
    winrt::Windows::Foundation::Numerics::float2 topLeft{}, topRight{};
};
static thread_local std::vector<SidebarPageClip> t_sidebarPageClips;

// The page's top corners, once its toolbar is up in the title bar: rounded like the card and its outline.
// They come from a clip on Dia's native web surface, drawn by another process, and that clip's edge is
// never smoothed (in Dia too, at the bottom). Nothing XAML can draw covers it exactly: the window behind
// is a system backdrop material, not a color to match.
// Only the corners: where the page sits (its distance from the window's edges) is Dia's, or Edge-to-edge's.

static void UpdateSidebarPageCorners() {
    using winrt::Microsoft::UI::Xaml::Hosting::ElementCompositionPreview;
    // Whenever Toolbar in the title bar is on: the toolbar is then see-through, in the sidebar's colors, so
    // the page's top edge shows whether the toolbar is up in the title bar or on the page's card (the Arc URL
    // bar in the sidebar, Hide toolbar: RoundCut keeps these corners as the toolbar slides). Not in split
    // view, where each pane's toolbar keeps Dia's layout and rounded corners under it would leave notches.
    if (!TitleBarOn() || Ui_State(L"split") || Engine_TweakOn(L"squareCorners")) {
        for (auto& state : t_sidebarPageClips) {
            if (state.element.get() && state.visual.Clip() == state.clip) {
                state.clip.TopLeftRadius(state.topLeft);
                state.clip.TopRightRadius(state.topRight);
            }
        }
        t_sidebarPageClips.clear();
        return;
    }
    // Gone, or Dia gave the page a new clip (the old one is no longer on screen).
    t_sidebarPageClips.erase(std::remove_if(t_sidebarPageClips.begin(), t_sidebarPageClips.end(),
        [](const SidebarPageClip& state) { return !state.element.get() || state.visual.Clip() != state.clip; }),
        t_sidebarPageClips.end());
    // Each tab view's page element, remembered: searching a view's whole tree every few ticks costs more
    // than checking that the one found last time is still in it (a short walk up).
    static thread_local std::map<InstanceHandle, winrt::weak_ref<mux::FrameworkElement>> pageOf;
    for (auto it = pageOf.begin(); it != pageOf.end();) it = Obj<mux::FrameworkElement>(it->first) ? std::next(it) : pageOf.erase(it);
    for (auto handle : FindNodes(L"VariantHost")) {
        auto element = Obj<mux::FrameworkElement>(handle);
        if (!element) continue;
        auto page = pageOf.count(handle) ? pageOf[handle].get() : nullptr;
        bool inside = false;
        for (mux::DependencyObject d = page; d && !inside; d = muxm::VisualTreeHelper::GetParent(d)) inside = d == element;
        if (!inside) {
            page = FindVisual(element, [](const mux::DependencyObject& node) {
                return winrt::get_class_name(node) == L"NativeAppComponent.WindowlessContentsControl";
            }).try_as<mux::FrameworkElement>();
            if (page) pageOf[handle] = winrt::make_weak(page);
            else pageOf.erase(handle);
        }
        if (!page) continue;
        auto visual = ElementCompositionPreview::GetElementChildVisual(page);
        if (!visual) continue;
        auto clip = visual.Clip().try_as<winrt::Microsoft::UI::Composition::RectangleClip>();
        if (!clip) continue;  // wait for Dia to attach the native surface
        auto known = std::find_if(t_sidebarPageClips.begin(), t_sidebarPageClips.end(),
                                  [&](const SidebarPageClip& state) { return state.clip == clip; });
        if (known != t_sidebarPageClips.end()) {
            // Dia can write its own radii back onto the same clip: keep those as its values, round again.
            auto tl = clip.TopLeftRadius(), tr = clip.TopRightRadius();
            if (tl.x != kPageClipTop || tl.y != kPageClipTop || tr.x != kPageClipTop || tr.y != kPageClipTop) {
                known->topLeft = tl, known->topRight = tr;
                clip.TopLeftRadius({kPageClipTop, kPageClipTop});
                clip.TopRightRadius({kPageClipTop, kPageClipTop});
            }
            continue;
        }
        SidebarPageClip state;
        state.element = winrt::make_weak(page);
        state.visual = visual;
        state.clip = clip;
        state.topLeft = clip.TopLeftRadius();
        state.topRight = clip.TopRightRadius();
        // Rounded like the card and its outline (see kPageClipTop).
        clip.TopLeftRadius({kPageClipTop, kPageClipTop});
        clip.TopRightRadius({kPageClipTop, kPageClipTop});
        t_sidebarPageClips.push_back(std::move(state));
    }
}

void UpdateToolbarLook() {
    UpdateSidebarPageCorners();
    if (!TitleBarOn()) UnthemePopovers();
    if (!ToolbarSidebar()) {
        if (!t_look.empty() || !t_palette.empty() || !t_fieldHover.empty() || !t_address.empty())
            LookRestoreAll(), PaletteRestoreAll(), t_lookText = nullptr, Log("toolbar color: adaptive");
        return;
    }
    if (TitleBarOn()) HookCommandBarPopovers(false);  // new popovers hooked: they take the sidebar's theme (ThemePopover)
    auto text = SidebarTextBrush();
    if (text != t_lookText) {
        bool first = !t_lookText;
        t_lookText = text;
        // The sidebar's color changed (theme): re-apply everywhere.
        for (auto& [k, s] : t_look)
            if (auto d = s.el.get(); d && LookWant(s.dp) == text) d.SetValue(s.dp, text);
        if (first) Log("toolbar color: sidebar");
    }
    for (auto h : FindNodes(L"NavigationBarHost")) {
        auto host = Obj<mux::DependencyObject>(h);
        if (!host || !muxm::VisualTreeHelper::GetChildrenCount(host)) continue;
        // NavigationBarHost > ContentPresenter > Grid: the Grid paints the strip.
        auto cp = muxm::VisualTreeHelper::GetChild(host, 0);
        if (muxm::VisualTreeHelper::GetChildrenCount(cp))
            if (auto strip = muxm::VisualTreeHelper::GetChild(cp, 0).try_as<muxc::Panel>()) {
                LookOverride(strip, muxc::Panel::BackgroundProperty());
                LookPalette(strip);
            }
        LookWalk(host, 0);
    }
    for (auto h : FindNodes(L"diatweaksArcWinStrip"))  // Arc (Windows): the page's controls live here
        if (auto strip = Obj<mux::DependencyObject>(h)) LookWalk(strip, 0);
    for (auto h : FindNodes(L"diatweaksTopChrome"))
        if (auto chrome = Obj<mux::DependencyObject>(h)) LookWalk(chrome, 0);
    for (auto h : FindNodes(L"AssistantBar"))
        if (auto bar = Obj<muxc::Border>(h); bar && LookInChrome(bar)) LookField(bar);
    for (auto h : FindNodes(L"AddressRichEditBox"))
        if (auto box = Obj<muxc::RichEditBox>(h); box && LookInChrome(box)) LookAddressText(box);
    for (auto h : FindNodes(L"MinimizeButton")) {  // the window buttons' grid
        auto grid = Engine_Parent(h);
        if (Engine_Name(grid) == L"RootGrid")
            if (auto g = Obj<mux::DependencyObject>(grid)) LookWalk(g, 0);
    }
    for (auto it = t_look.begin(); it != t_look.end();) it = it->second.el.get() ? std::next(it) : t_look.erase(it);
    for (auto it = t_palette.begin(); it != t_palette.end();) it = it->second.brush.get() ? std::next(it) : t_palette.erase(it);
    for (auto it = t_fieldHover.begin(); it != t_fieldHover.end();) it = it->second.bar.get() ? std::next(it) : t_fieldHover.erase(it);
    for (auto it = t_address.begin(); it != t_address.end();) it = it->second.box.get() ? std::next(it) : t_address.erase(it);
}

// Dia builds a toolbar for each tab it shows; give it the sidebar look before its first frame is drawn.
void ScheduleToolbarLook() {
    if (t_lookPending || !ToolbarSidebar()) return;
    t_lookPending = true;
    t_lookToken = muxm::CompositionTarget::Rendering([](auto&&, auto&&) {
        muxm::CompositionTarget::Rendering(t_lookToken);
        t_lookPending = false;
        try {
            UpdateToolbarLook();
        } catch (...) {
        }
    });
}

// --- URL bar placement (arcUrlBar): "sidebar" = Arc (address bar in the sidebar), "windows" = Arc
// (Windows) (the toolbar stays; just the site, centered in it).
bool ArcSidebarOn() { return false; }
bool ArcWindowsOn() { return Engine_TweakOn(L"arcUrlBar") && Engine_TweakValue(L"arcUrlBar") == L"windows"; }
// Bookmark in ⋯ menu: the ☆ button is hidden and the site menu (⋯) gets a Bookmark item (UpdateBookmarkInMenu).
bool BookmarkInMenuOn() { return Engine_TweakOn(L"bookmarkInMenu"); }

// --- Always show address field: the field's background and its buttons, not just on hover.
struct FieldState {
    winrt::weak_ref<muxc::Border> bar;
    mux::Data::BindingBase binding{nullptr};
    wf::IInspectable local{nullptr};
    int64_t token = 0;
};
struct ButtonsState {
    winrt::weak_ref<mux::FrameworkElement> stack;
    mux::Data::BindingBase binding{nullptr};  // Dia binds the buttons' opacity to hover; put it back after
    double opacity = 0;
};
static thread_local std::vector<ButtonsState> t_buttons;
static thread_local std::vector<FieldState> t_field;

void RestoreAddressFieldButtons() {
    for (auto& b : t_buttons)
        if (auto st = b.stack.get()) {
            if (b.binding) st.SetBinding(mux::UIElement::OpacityProperty(), b.binding);
            else st.Opacity(b.opacity);
        }
    t_buttons.clear();
}

void UpdateAddressField() {
    bool on = Engine_TweakOn(L"alwaysShowAddressField") || Engine_TweakOn(L"arcUrlBar");  // (either Arc mode)
    if (Engine_TweakOn(L"arcUrlBar")) RestoreAddressFieldButtons();
    if (on) {
        // In Arc mode the pill's background is drawn by our own (persistent) row, so Dia's per-tab field
        // stays transparent and nothing about the pill changes when tabs come and go. Arc (Windows) draws
        // its own small pill around the centered site.
        auto fill = FixedAddressFill();
        for (auto h : FindNodes(L"AssistantBar")) {
            auto bar = Obj<muxc::Border>(h);
            if (!bar) continue;
            bool known = false;
            for (auto& f : t_field)
                if (f.bar.get() == bar) known = true;
            if (!known) {
                FieldState state;
                state.bar = winrt::make_weak(bar);
                auto dp = muxc::Border::BackgroundProperty();
                if (auto be = bar.GetBindingExpression(dp)) state.binding = be.ParentBinding();
                else state.local = bar.ReadLocalValue(dp);
                // Dia paints the field in the site's color on hover; put the neutral fill straight
                // back, before the frame is drawn, so the tint never shows.
                state.token = bar.RegisterPropertyChangedCallback(muxc::Border::BackgroundProperty(),
                                                    [](mux::DependencyObject const& o, auto&&) {
                                                        if (!Engine_TweakOn(L"alwaysShowAddressField") &&
                                                            !Engine_TweakOn(L"arcUrlBar"))
                                                            return;
                                                        auto want = FixedAddressFill();
                                                        auto b = o.as<muxc::Border>();
                                                        auto cur = b.Background().try_as<muxm::SolidColorBrush>();
                                                        auto w = want.try_as<muxm::SolidColorBrush>();
                                                        if (!cur || !w || cur.Color() != w.Color()) b.Background(want);
                                                    });
                t_field.push_back(state);
            }
            if (bar.Background() != fill) bar.Background(fill);
            if (bar.CornerRadius().TopLeft < 1) bar.CornerRadius({8, 8, 8, 8});
        }
        for (auto h : FindNodes(L"UrlBarTrailingStack")) {
            if (Engine_TweakOn(L"arcUrlBar")) break;  // each Arc mode saves and restores its own button bindings
            auto st = Obj<mux::FrameworkElement>(h);
            if (!st) continue;
            bool known = false;
            for (auto& b : t_buttons)
                if (b.stack.get() == st) known = true;
            if (!known) {
                ButtonsState b;
                b.stack = winrt::make_weak(st);
                b.opacity = st.Opacity();
                if (auto be = st.GetBindingExpression(mux::UIElement::OpacityProperty())) b.binding = be.ParentBinding();
                t_buttons.push_back(b);
            }
            if (st.Opacity() != 1) st.Opacity(1);
        }
    } else {
        for (auto& f : t_field)
            if (auto bar = f.bar.get()) {
                auto dp = muxc::Border::BackgroundProperty();
                bar.UnregisterPropertyChangedCallback(dp, f.token);
                if (f.binding) bar.SetBinding(dp, f.binding);
                else if (f.local && f.local != mux::DependencyProperty::UnsetValue()) bar.SetValue(dp, f.local);
                else bar.ClearValue(dp);
            }
        t_field.clear();
        RestoreAddressFieldButtons();
    }
}

// Toolbar in the title bar: Dia's drag button over the address box is gone up there and the address text
// only displays (tweaks.conf), so a click on the field opens Dia's address box, as Ctrl+L does. Clicks on
// the field's own buttons (site menu, ...) stay theirs.
// The fields already hooked, by the element itself (a handle can be reused for a new one), and only while
// Dia keeps them: fields it has dropped (each tab brings its own) are let go as new ones come.
static thread_local std::vector<winrt::weak_ref<mux::UIElement>> t_addressClickHooked;

void HookAddressClicks() {
    // (Centered keeps the address text a display itself and opens its own box on a click.)
    if (!TitleBarMoveOn() || ArcWindowsOn()) return;
    for (auto h : FindNodes(L"AssistantBar")) {
        auto bar = Obj<mux::UIElement>(h);
        if (!bar) continue;
        bool hooked = false;
        for (auto& w : t_addressClickHooked) hooked |= w.get() == bar;
        if (hooked) continue;
        t_addressClickHooked.erase(std::remove_if(t_addressClickHooked.begin(), t_addressClickHooked.end(),
                                                  [](auto& w) { return !w.get(); }),
                                   t_addressClickHooked.end());
        t_addressClickHooked.push_back(winrt::make_weak(bar));
        bar.AddHandler(mux::UIElement::PointerPressedEvent(),
                       winrt::box_value(mux::Input::PointerEventHandler([](wf::IInspectable const& sender,
                                                                             mux::Input::PointerRoutedEventArgs const& e) {
                           try {
                               if (!TitleBarMoveOn() || ArcWindowsOn()) return;
                               auto bar = sender.try_as<mux::UIElement>();
                               if (!bar || !e.GetCurrentPoint(bar).Properties().IsLeftButtonPressed()) return;
                               for (auto d = e.OriginalSource().try_as<mux::DependencyObject>(); d;
                                    d = muxm::VisualTreeHelper::GetParent(d)) {
                                   if (d.try_as<muxc::Primitives::ButtonBase>()) return;
                                   if (auto fe = d.try_as<mux::FrameworkElement>(); fe && fe.Name() == L"AssistantBar") break;
                               }
                               // Ctrl+L is sent as keys: with Shift or Alt held Dia would get another shortcut.
                               if ((GetAsyncKeyState(VK_SHIFT) | GetAsyncKeyState(VK_MENU)) & 0x8000) return;
                               e.Handled(true);
                               OpenCommandBar();
                           } catch (...) {
                           }
                       })),
                       true);
    }
}

// ---- Bookmark in ⋯ menu: Dia's ☆ button is hidden and its site menu (⋯, a MenuFlyout Dia fills in code)
// gets a first item that does what ☆ does: pressing the hidden ☆ opens Dia's own bookmark editor.
static thread_local std::vector<SavedProp> t_bookmarkHidden;
static thread_local std::vector<winrt::weak_ref<muxc::Button>> t_siteMenuHooked;
static thread_local std::vector<winrt::weak_ref<muxc::MenuFlyout>> t_siteFlyoutHooked;
static thread_local winrt::weak_ref<muxc::Button> t_bookmarkToPress;

static muxc::Button BookmarkBeside(const mux::FrameworkElement& siteMenu) {
    if (auto stack = muxm::VisualTreeHelper::GetParent(siteMenu).try_as<mux::FrameworkElement>())
        return FindByName(stack, L"BookmarkButton").try_as<muxc::Button>();
    return nullptr;
}

static void EndBookmarkPress() {
    auto& p = t_bookmarkPress;
    if (!p.star) return;
    for (auto* s : {&p.minW, &p.maxW, &p.op, &p.hit, &p.margin}) PutBack(*s);
    p = {};
    LayoutArcWinSafe([](const ArcWinBar&) { return true; });
}

static void PressPendingBookmark() {
    auto bookmark = t_bookmarkToPress.get();
    t_bookmarkToPress = nullptr;
    if (!bookmark) return;
    if (auto q = bookmark.DispatcherQueue())
        q.TryEnqueue(winrt::Microsoft::UI::Dispatching::DispatcherQueuePriority::Low, [weak = winrt::make_weak(bookmark)] {
            auto b = weak.get();
            if (!b) return;
            EndBookmarkPress();
            auto& p = t_bookmarkPress;
            p.star = winrt::make_weak<mux::FrameworkElement>(b);
            p.minW = SaveProp(b, mux::FrameworkElement::MinWidthProperty());
            p.maxW = SaveProp(b, mux::FrameworkElement::MaxWidthProperty());
            p.op = SaveProp(b, mux::UIElement::OpacityProperty());
            p.hit = SaveProp(b, mux::UIElement::IsHitTestVisibleProperty());
            p.margin = SaveProp(b, mux::FrameworkElement::MarginProperty());
            p.since = GetTickCount64();
            b.MinWidth(0), b.MaxWidth(0), b.Opacity(0), b.IsHitTestVisible(false);
            if (auto stack = muxm::VisualTreeHelper::GetParent(b).try_as<muxc::StackPanel>()) {
                double sp = stack.Spacing();
                if (sp > 0) b.Margin({-sp, 0, 0, 0});
            }
            LayoutArcWinSafe([](const ArcWinBar&) { return true; });
            if (b.Visibility() != mux::Visibility::Visible) b.Visibility(mux::Visibility::Visible);
            b.UpdateLayout();
            try {
                winrt::Microsoft::UI::Xaml::Automation::Peers::ButtonAutomationPeer(b).Invoke();
                Log("bookmark in menu: ☆ pressed");
            } catch (winrt::hresult_error const& e) {
                Log("bookmark in menu: ☆ press failed 0x%08lx", (unsigned long)e.code());
                EndBookmarkPress();
            }
        });
}

static bool FlyoutOpen(const mux::FrameworkElement& any) {
    if (!any || !any.XamlRoot()) return false;
    for (auto popup : muxm::VisualTreeHelper::GetOpenPopupsForXamlRoot(any.XamlRoot()))
        if (popup.Child().try_as<muxc::FlyoutPresenter>()) return true;
    return false;
}

template <class Items>
static void FillSiteMenu(Items items, const muxc::Button& siteMenu) {
    for (int32_t i = (int32_t)items.Size() - 1; i >= 0; i--)
        if (auto fe = items.GetAt(i).template try_as<mux::FrameworkElement>();
            fe && (fe.Name() == L"diatweaksBookmarkItem" || fe.Name() == L"diatweaksBookmarkSep"))
            items.RemoveAt(i);
    if (!BookmarkInMenuOn()) return;
    auto bookmark = BookmarkBeside(siteMenu);
    if (!bookmark) return;
    namespace ap = winrt::Microsoft::UI::Xaml::Automation;
    muxc::FontIcon icon;
    icon.FontFamily(muxm::FontFamily(L"Segoe Fluent Icons"));
    icon.Glyph(L"\xE734");
    if (auto star = FindByName(bookmark, L"BookmarkButtonIcon").try_as<muxc::FontIcon>()) icon.Glyph(star.Glyph());
    std::wstring text = ap::AutomationProperties::GetName(bookmark).c_str();
    if (icon.Glyph() == L"\xE735") text = L"Edit bookmark";
    else if (text.empty()) text = L"Bookmark this page";
    muxc::MenuFlyoutItem item;
    item.Name(L"diatweaksBookmarkItem");
    item.Text(text);
    item.Icon(icon);
    item.Click([weak = winrt::make_weak(bookmark)](auto&&, auto&&) { t_bookmarkToPress = weak; });
    muxc::MenuFlyoutSeparator sep;
    sep.Name(L"diatweaksBookmarkSep");
    items.InsertAt(0, sep);
    items.InsertAt(0, item);
}

static void HookSiteMenu(const muxc::Button& siteMenu) {
    muxc::MenuFlyout flyout = siteMenu.Flyout().try_as<muxc::MenuFlyout>();
    if (!flyout) flyout = muxc::Primitives::FlyoutBase::GetAttachedFlyout(siteMenu).try_as<muxc::MenuFlyout>();
    if (flyout) {
        if (std::any_of(t_siteFlyoutHooked.begin(), t_siteFlyoutHooked.end(), [&](auto& w) { return w.get() == flyout; }))
            return;
        t_siteFlyoutHooked.push_back(winrt::make_weak(flyout));
        Log("bookmark in menu: hooked the site menu's MenuFlyout");
        flyout.Opened([weakBtn = winrt::make_weak(siteMenu)](wf::IInspectable const& s, auto&&) {
            auto f = s.try_as<muxc::MenuFlyout>();
            auto b = weakBtn.get();
            if (f && b) try { FillSiteMenu(f.Items(), b); } catch (...) {}
        });
        flyout.Closed([](auto&&, auto&&) { PressPendingBookmark(); });
        return;
    }
    Log("bookmark in menu: site menu has no flyout property; using the open menu");
    siteMenu.Click([](wf::IInspectable const& s, auto&&) {
        auto b = s.try_as<muxc::Button>();
        if (!b || !b.XamlRoot()) return;
        auto attempt = std::make_shared<std::function<void(int)>>();
        auto weak = winrt::make_weak(b);
        *attempt = [weak, attempt](int triesLeft) {
            auto b = weak.get();
            if (!b || !b.XamlRoot()) return;
            bool found = false;
            for (auto popup : muxm::VisualTreeHelper::GetOpenPopupsForXamlRoot(b.XamlRoot())) {
                auto presenter = popup.Child().try_as<muxc::MenuFlyoutPresenter>();
                if (!presenter) continue;
                found = true;
                try {
                    if (auto src = presenter.ItemsSource().try_as<wf::Collections::IVector<muxc::MenuFlyoutItemBase>>())
                        FillSiteMenu(src, b);
                    else
                        FillSiteMenu(presenter.Items(), b);
                } catch (...) {
                }
                popup.Closed([](auto&&, auto&&) { PressPendingBookmark(); });
            }
            if (!found && triesLeft > 0) AfterFrames(1, [attempt, triesLeft] { (*attempt)(triesLeft - 1); });
        };
        if (auto q = b.DispatcherQueue())
            q.TryEnqueue(winrt::Microsoft::UI::Dispatching::DispatcherQueuePriority::Normal, [attempt] { (*attempt)(6); });
    });
}

void UpdateBookmarkInMenu() {
    bool on = BookmarkInMenuOn();
    if (auto star = t_bookmarkPress.star.get()) {
        if (!on || (GetTickCount64() - t_bookmarkPress.since > 800 && !FlyoutOpen(star))) EndBookmarkPress();
    } else if (t_bookmarkPress.star) {
        t_bookmarkPress = {};
    }
    std::vector<mux::FrameworkElement> centered;
    if (ArcWindowsOn())
        for (auto& [h, b] : t_arcWin)
            if (auto source = b.st.source.get())
                if (auto host = FindByName(source, L"AssistantBarHost"))
                    if (auto star = FindByName(host, L"BookmarkButton")) centered.push_back(star);
    auto isCentered = [&](const mux::FrameworkElement& fe) {
        return std::find(centered.begin(), centered.end(), fe) != centered.end();
    };
    bool handedToCentered = false;
    for (auto it = t_bookmarkHidden.begin(); it != t_bookmarkHidden.end();) {
        auto el = it->el.get();
        if (!el || !on || isCentered(el)) {
            if (el && on && isCentered(el)) handedToCentered = true;
            PutBack(*it);
            it = t_bookmarkHidden.erase(it);
        } else {
            if (!BookmarkPressing(el) && el.Visibility() != mux::Visibility::Collapsed) el.Visibility(mux::Visibility::Collapsed);
            ++it;
        }
    }
    if (handedToCentered) LayoutArcWinSafe([](const ArcWinBar&) { return true; });
    if (!on) return;
    for (auto h : FindNodes(L"BookmarkButton")) {
        auto star = Obj<mux::FrameworkElement>(h);
        if (!star || isCentered(star)) continue;
        if (std::any_of(t_bookmarkHidden.begin(), t_bookmarkHidden.end(), [&](auto& s) { return s.el.get() == star; }))
            continue;
        t_bookmarkHidden.push_back(SaveProp(star, mux::UIElement::VisibilityProperty()));
        star.Visibility(mux::Visibility::Collapsed);
    }
    t_siteMenuHooked.erase(std::remove_if(t_siteMenuHooked.begin(), t_siteMenuHooked.end(), [](auto& w) { return !w.get(); }),
                           t_siteMenuHooked.end());
    for (auto h : FindNodes(L"SiteMenuButton")) {
        auto b = Obj<muxc::Button>(h);
        if (!b || std::any_of(t_siteMenuHooked.begin(), t_siteMenuHooked.end(), [&](auto& w) { return w.get() == b; }))
            continue;
        t_siteMenuHooked.push_back(winrt::make_weak(b));
        try {
            HookSiteMenu(b);
        } catch (...) {
        }
    }
}

// --- Downloads folder button: a folder icon in the downloads list's header, left of Clear, that opens
// the folder Dia saves downloads to in File Explorer.
static std::wstring DiaDownloadFolder() {
    namespace json = winrt::Windows::Data::Json;
    std::wstring dir;
    try {
        auto read = [](const std::wstring& path, json::JsonObject& out) {
            std::ifstream in(path, std::ios::binary);
            if (!in) return false;
            std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            return json::JsonObject::TryParse(winrt::to_hstring(text), out);
        };
        auto child = [](const json::JsonObject& o, const wchar_t* key) -> json::JsonObject {
            if (!o) return nullptr;
            auto v = o.TryLookup(key);
            return v && v.ValueType() == json::JsonValueType::Object ? v.GetObject() : nullptr;
        };
        std::vector<std::wstring> roots;
        if (const wchar_t* la = _wgetenv(L"LOCALAPPDATA")) {
            roots.push_back(std::wstring(la) + L"\\Dia\\User Data");
            UINT32 n = 0;
            if (GetCurrentPackageFamilyName(&n, nullptr) == ERROR_INSUFFICIENT_BUFFER && n) {
                std::wstring fam(n, L'\0');
                if (GetCurrentPackageFamilyName(&n, fam.data()) == ERROR_SUCCESS) {
                    fam.resize(wcslen(fam.c_str()));
                    roots.push_back(std::wstring(la) + L"\\Packages\\" + fam + L"\\LocalCache\\Local\\Dia\\User Data");
                }
            }
        }
        for (auto& root : roots) {
            std::wstring profile = L"Default";
            json::JsonObject state{nullptr};
            if (read(root + L"\\Local State", state))
                if (auto p = child(state, L"profile"))
                    if (auto last = p.TryLookup(L"last_used"); last && last.ValueType() == json::JsonValueType::String &&
                                                              !last.GetString().empty())
                        profile = last.GetString();
            json::JsonObject prefs{nullptr};
            if (!read(root + L"\\" + profile + L"\\Preferences", prefs)) continue;
            if (auto d = child(prefs, L"download"))
                if (auto v = d.TryLookup(L"default_directory"); v && v.ValueType() == json::JsonValueType::String)
                    dir = v.GetString();
            break;
        }
    } catch (...) {
    }
    DWORD attr = dir.empty() ? INVALID_FILE_ATTRIBUTES : GetFileAttributesW(dir.c_str());
    if (attr == INVALID_FILE_ATTRIBUTES || !(attr & FILE_ATTRIBUTE_DIRECTORY)) {
        dir.clear();
        PWSTR p = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Downloads, 0, nullptr, &p))) dir = p;
        CoTaskMemFree(p);
    }
    return dir;
}

static void OpenDownloadFolder() {
    std::thread([] {
        HRESULT co = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        std::wstring dir = DiaDownloadFolder();
        if (!dir.empty()) {
            auto r = (INT_PTR)ShellExecuteW(nullptr, L"open", dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            Log("downloads folder: opened %ls (%d)", dir.c_str(), (int)r);
        }
        if (SUCCEEDED(co)) CoUninitialize();
    }).detach();
}

void UpdateDownloadsFolderButton() {
    bool on = Engine_TweakOn(L"downloadsFolderButton");
    for (auto h : FindNodes(L"ClearDownloadsButton")) {
        auto clear = Obj<muxc::Button>(h);
        auto header = clear ? muxm::VisualTreeHelper::GetParent(clear).try_as<muxc::Grid>() : nullptr;
        if (!header) continue;
        muxc::Button folder{nullptr};
        for (auto const& c : header.Children())
            if (auto b = c.try_as<muxc::Button>(); b && b.Name() == L"diatweaksDownloadsFolder") folder = b;
        if (!on) {
            uint32_t i;
            if (folder && header.Children().IndexOf(folder, i)) header.Children().RemoveAt(i);
            continue;
        }
        if (!folder) {
            folder = muxc::Button();
            folder.Name(L"diatweaksDownloadsFolder");
            if (auto style = clear.Style()) folder.Style(style);
            folder.Padding({0, 0, 0, 0});
            folder.Width(28);
            folder.MinWidth(0);
            folder.VerticalAlignment(mux::VerticalAlignment::Center);
            folder.HorizontalAlignment(mux::HorizontalAlignment::Right);
            muxc::FontIcon icon;
            icon.Glyph(L"\xE838");
            icon.FontSize(14);
            folder.Content(icon);
            muxc::ToolTipService::SetToolTip(folder, box_value(L"Open downloads folder"));
            mux::Automation::AutomationProperties::SetName(folder, L"Open downloads folder");
            folder.Click([](auto&&, auto&&) { OpenDownloadFolder(); });
            header.Children().Append(folder);
        }
        int col = (std::max)(0, muxc::Grid::GetColumn(clear) - 1);
        if (muxc::Grid::GetColumn(folder) != col) muxc::Grid::SetColumn(folder, col);
        if (muxc::Grid::GetRow(folder) != muxc::Grid::GetRow(clear)) muxc::Grid::SetRow(folder, muxc::Grid::GetRow(clear));
        double btnH = clear.ActualHeight() > 0 ? clear.ActualHeight() : 24;
        if (std::abs(folder.Height() - btnH) > 0.5 || std::isnan(folder.Height())) folder.Height(btnH);
        if (folder.MinHeight() != 0) folder.MinHeight(0);
        auto radiusOf = [](const muxc::Button& b) {
            auto r = b.CornerRadius();
            if (r.TopLeft > 0) return r;
            if (auto bg = FindByName(b, L"BackgroundRect").try_as<muxc::Border>(); bg && bg.CornerRadius().TopLeft > 0)
                return bg.CornerRadius();
            return mux::CornerRadius{4, 4, 4, 4};
        };
        auto want = radiusOf(clear);
        if (folder.CornerRadius() != want) folder.CornerRadius(want);
        if (auto bg = FindByName(folder, L"BackgroundRect").try_as<muxc::Border>(); bg && bg.CornerRadius() != want) bg.CornerRadius(want);
        if (auto rg = FindByName(folder, L"RootGrid").try_as<muxc::Grid>(); rg && rg.CornerRadius() != want) rg.CornerRadius(want);
        mux::Thickness m{0, 0, 2, 0};
        if (col == muxc::Grid::GetColumn(clear) && clear.Visibility() == mux::Visibility::Visible) m.Right = clear.ActualWidth() + 6;
        auto cur = folder.Margin();
        if (cur.Left != m.Left || cur.Right != m.Right || cur.Top != m.Top || cur.Bottom != m.Bottom) folder.Margin(m);
    }
}

// ---- Chat button: no box behind it at rest in the title bar (Toolbar in the title bar, the Arc URL bar),
// like the toolbar's other buttons; Dia's own hover and pressed fill while the pointer is on it. Dia keeps
// the box in the button's BackgroundBorder, which is hidden while the pointer is away.
struct ChatHover {
    winrt::weak_ref<muxc::Button> button;
    winrt::weak_ref<mux::UIElement> border;
};
static thread_local std::vector<ChatHover> t_chatHover;

static void ShowChatBox(const muxc::Button& b, int force = -1) {
    for (auto& c : t_chatHover)
        if (c.button.get() == b)
            if (auto border = c.border.get()) {
                double want = (force >= 0 ? force != 0 : b.IsPointerOver()) ? 1.0 : 0.0;
                if (border.Opacity() != want) border.Opacity(want);
            }
}

// Chat button set to Icon: Dia's chat icon shape sits 1 px under the middle of its button, below the
// toolbar's other icons, so it's lifted.
static void LiftChatIcon(const muxc::Button& b, bool lift) {
    if (auto icon = FindByName(b, L"ChatButtonIcon")) {
        float want = lift ? -1.0f : 0.0f;
        if (icon.Translation().y != want) icon.Translation({0, want, 0});
    }
}

void UpdateChatButtonHover() {
    bool chatOn = Engine_TweakOn(L"chatButton");
    std::wstring chat = chatOn ? Engine_TweakValue(L"chatButton") : L"";
    bool iconOnly = chat == L"icon";
    bool on = (TitleBarOn() || Engine_TweakOn(L"arcUrlBar") || iconOnly) && chat != L"none";
    t_chatHover.erase(std::remove_if(t_chatHover.begin(), t_chatHover.end(),
                                     [](const ChatHover& c) { return !c.button.get() || !c.border.get(); }),
                      t_chatHover.end());
    if (!on) {
        for (auto& c : t_chatHover) {
            if (auto border = c.border.get()) border.Opacity(1);
            if (auto b = c.button.get()) LiftChatIcon(b, false);
        }
        t_chatHover.clear();  // (the pointer handlers stay; they do nothing for a button not listed here)
        return;
    }
    if (!iconOnly)
        for (auto& c : t_chatHover)
            if (auto b = c.button.get()) LiftChatIcon(b, false);
    static thread_local std::vector<winrt::weak_ref<muxc::Button>> hooked;
    hooked.erase(std::remove_if(hooked.begin(), hooked.end(), [](auto& w) { return !w.get(); }), hooked.end());
    for (auto h : FindNodes(L"ChatButton")) {
        auto b = Obj<muxc::Button>(h);
        if (!b) continue;
        bool known = false;
        for (auto& c : t_chatHover)
            if (c.button.get() == b) known = true;
        if (known) {
            ShowChatBox(b);  // re-synced every pass: a button moved or hidden under the pointer gets no PointerExited
            if (iconOnly) LiftChatIcon(b, true);
            continue;
        }
        auto border = FindByName(b, L"BackgroundBorder");
        if (!border) continue;  // its template isn't built yet
        t_chatHover.push_back({winrt::make_weak(b), winrt::make_weak<mux::UIElement>(border)});
        if (iconOnly) LiftChatIcon(b, true);
        if (std::none_of(hooked.begin(), hooked.end(), [&](auto& w) { return w.get() == b; })) {
            hooked.push_back(winrt::make_weak(b));
            auto enter = mux::Input::PointerEventHandler([](wf::IInspectable const& s, mux::Input::PointerRoutedEventArgs const&) {
                if (auto btn = s.try_as<muxc::Button>()) ShowChatBox(btn, 1);
            });
            auto leave = mux::Input::PointerEventHandler([](wf::IInspectable const& s, mux::Input::PointerRoutedEventArgs const&) {
                if (auto btn = s.try_as<muxc::Button>()) ShowChatBox(btn, 0);
            });
            auto sync = mux::Input::PointerEventHandler([](wf::IInspectable const& s, mux::Input::PointerRoutedEventArgs const&) {
                if (auto btn = s.try_as<muxc::Button>()) ShowChatBox(btn);
            });
            b.AddHandler(mux::UIElement::PointerEnteredEvent(), winrt::box_value(enter), true);
            b.AddHandler(mux::UIElement::PointerCaptureLostEvent(), winrt::box_value(sync), true);
            for (auto ev : {mux::UIElement::PointerExitedEvent(), mux::UIElement::PointerCanceledEvent()})
                b.AddHandler(ev, winrt::box_value(leave), true);
        }
        border.Opacity(b.IsPointerOver() ? 1.0 : 0.0);
    }
}

// ---- Page loading animation set to Simplified: keeps Dia's thin loading line at the bottom of the address
// field and clips away the glow above it, without changing its progress, timing or visibility.
struct LoadingClipState {
    winrt::weak_ref<mux::FrameworkElement> element;
    muxm::RectangleGeometry saved{nullptr};
    muxm::RectangleGeometry clip{nullptr};
    winrt::event_token sizeToken{};
};
static thread_local std::vector<LoadingClipState> t_loadingClips;

static void SizeLoadingClip(const mux::FrameworkElement& element, const muxm::RectangleGeometry& clip) {
    double height = (std::max)(0.0, element.ActualHeight());
    double line = (std::min)(2.0, height);
    clip.Rect({0, (float)(height - line), (float)(std::max)(0.0, element.ActualWidth()), (float)line});
}

void UpdateLoadingClip() {
    if (!Engine_TweakOn(L"loadingAnimation") || Engine_TweakValue(L"loadingAnimation") != L"simplified") {
        for (auto& state : t_loadingClips)
            if (auto element = state.element.get()) {
                element.SizeChanged(state.sizeToken);
                if (element.Clip() == state.clip) element.Clip(state.saved);
            }
        t_loadingClips.clear();
        return;
    }
    t_loadingClips.erase(std::remove_if(t_loadingClips.begin(), t_loadingClips.end(),
                                        [](const LoadingClipState& state) { return !state.element.get(); }),
                         t_loadingClips.end());
    for (auto handle : FindNodes(L"LoadingIndicatorLayer")) {
        auto element = Obj<mux::FrameworkElement>(handle);
        if (!element) continue;
        if (std::any_of(t_loadingClips.begin(), t_loadingClips.end(),
                        [&](const LoadingClipState& state) { return state.element.get() == element; }))
            continue;
        LoadingClipState state{winrt::make_weak(element), element.Clip(), muxm::RectangleGeometry()};
        SizeLoadingClip(element, state.clip);
        auto clip = state.clip;
        state.sizeToken = element.SizeChanged([clip](const wf::IInspectable& sender, const mux::SizeChangedEventArgs&) {
            if (auto el = sender.try_as<mux::FrameworkElement>()) SizeLoadingClip(el, clip);
        });
        element.Clip(state.clip);
        t_loadingClips.push_back(std::move(state));
    }
}

// Dia uses the same hover color for the native address field and its buttons. When
// those colors coincide, give the hovered button a contrasting shade of that color.
struct AddressButtonHover {
    winrt::weak_ref<muxc::Button> button;
    winrt::weak_ref<muxc::Border> border;
    SavedProp background;
    muxm::SolidColorBrush fill{nullptr};
};
static thread_local std::vector<AddressButtonHover> t_addressButtonHover;

void UpdateAddressButtonHover() {
    for (auto it = t_addressButtonHover.begin(); it != t_addressButtonHover.end();) {
        auto button = it->button.get();
        auto border = it->border.get();
        if (!button || !border || !button.IsPointerOver() || Engine_TweakOn(L"arcUrlBar") || TitleBarOn()) {
            PutBack(it->background);
            it = t_addressButtonHover.erase(it);
        } else {
            if (border.Background() != it->fill) border.Background(it->fill);
            ++it;
        }
    }
    if (Engine_TweakOn(L"arcUrlBar") || TitleBarOn()) return;
    for (auto name : {L"BookmarkButton", L"SiteMenuButton"})
        for (auto h : FindNodes(name)) {
            auto button = Obj<muxc::Button>(h);
            if (!button || !button.IsPointerOver()) continue;
            if (std::any_of(t_addressButtonHover.begin(), t_addressButtonHover.end(),
                            [&](auto& s) { return s.button.get() == button; })) continue;
            auto border = FindByName(button, L"BackgroundBorder").try_as<muxc::Border>();
            muxc::Border field{nullptr};
            for (auto p = muxm::VisualTreeHelper::GetParent(button); p; p = muxm::VisualTreeHelper::GetParent(p))
                if (auto fe = p.try_as<muxc::Border>(); fe && fe.Name() == L"AssistantBar") { field = fe; break; }
            auto fieldBrush = field ? field.Background().try_as<muxm::SolidColorBrush>() : nullptr;
            auto buttonBrush = border ? border.Background().try_as<muxm::SolidColorBrush>() : nullptr;
            if (!fieldBrush || !buttonBrush || fieldBrush.Color().A != 255 || fieldBrush.Color() != buttonBrush.Color()) continue;
            auto color = fieldBrush.Color();
            int delta = (int(color.R) * 299 + int(color.G) * 587 + int(color.B) * 114 < 128000) ? 32 : -32;
            auto shift = [delta](uint8_t c) { return static_cast<uint8_t>((std::clamp)(int(c) + delta, 0, 255)); };
            color.R = shift(color.R); color.G = shift(color.G); color.B = shift(color.B);
            AddressButtonHover state{winrt::make_weak(button), winrt::make_weak(border),
                                     SaveProp(border, muxc::Border::BackgroundProperty()), muxm::SolidColorBrush(color)};
            border.Background(state.fill);
            t_addressButtonHover.push_back(std::move(state));
        }
}

// ---- Chat icon on sidebar tabs that have the Chat panel open.
static thread_local std::map<void*, winrt::weak_ref<muxc::UserControl>> t_chatTabRows;
static thread_local std::vector<std::pair<winrt::weak_ref<muxc::Grid>, winrt::weak_ref<muxc::FontIcon>>> t_chatTabIcons;

void UpdateTabChatIndicators() {
    bool on = Engine_TweakOn(L"tabChatIndicator");
    t_chatTabIcons.erase(std::remove_if(t_chatTabIcons.begin(), t_chatTabIcons.end(),
                                        [](auto& p) { return !p.first.get() || !p.second.get(); }),
                         t_chatTabIcons.end());
    for (auto it = t_chatTabRows.begin(); it != t_chatTabRows.end();)
        it = it->second.get() ? std::next(it) : t_chatTabRows.erase(it);
    if (!on) {
        for (auto& [wg, wi] : t_chatTabIcons)
            if (auto g = wg.get(); auto ic = wi.get()) {
                uint32_t idx;
                if (g.Children().IndexOf(ic, idx)) g.Children().RemoveAt(idx);
            }
        t_chatTabIcons.clear();
        t_chatTabRows.clear();
        return;
    }
    // Which windows currently have Dia's Chat side panel open?
    std::set<void*> chatOpenRoots;
    for (auto h : FindNodes(L"AssistantPanelHost")) {
        auto panel = Obj<mux::FrameworkElement>(h);
        if (panel && panel.XamlRoot() && ShownOnScreen(panel) && panel.ActualWidth() >= 1)
            chatOpenRoots.insert(winrt::get_abi(panel.XamlRoot()));
    }
    auto fg = SidebarTextBrush();
    std::vector<muxc::UserControl> shown;  // the window's tab rows on screen
    std::function<void(const mux::DependencyObject&)> collect = [&](const mux::DependencyObject& d) {
        if (!d) return;
        if (auto uc = d.try_as<muxc::UserControl>())
            if (auto g = uc.Content().try_as<muxc::Grid>(); g && g.ColumnDefinitions().Size() == 5) {
                if (ShownOnScreen(uc)) shown.push_back(uc);
                return;
            }
        int cnt = muxm::VisualTreeHelper::GetChildrenCount(d);
        for (int i = 0; i < cnt; i++) collect(muxm::VisualTreeHelper::GetChild(d, i));
    };
    std::function<void(const mux::DependencyObject&)> walkTabs = [&](const mux::DependencyObject& d) {
        if (!d) return;
        if (auto uc = d.try_as<muxc::UserControl>()) {
            if (auto g = uc.Content().try_as<muxc::Grid>(); g && g.ColumnDefinitions().Size() == 5) {
                void* id = winrt::get_abi(uc);
                bool hasChat = t_chatTabRows.count(id) != 0;
                muxc::FontIcon icon{nullptr};
                for (auto const& c : g.Children())
                    if (auto fi = c.try_as<muxc::FontIcon>(); fi && fi.Name() == L"diatweaksTabChatIcon") {
                        icon = fi;
                        break;
                    }
                if (!hasChat) {
                    if (icon) {
                        uint32_t idx;
                        if (g.Children().IndexOf(icon, idx)) g.Children().RemoveAt(idx);
                    }
                    return;
                }
                if (!icon) {
                    icon = muxc::FontIcon();
                    icon.Name(L"diatweaksTabChatIcon");
                    icon.Glyph(L"\uE8BD");
                    icon.FontSize(12);
                    icon.Opacity(0.65);
                    icon.IsHitTestVisible(false);
                    icon.HorizontalAlignment(mux::HorizontalAlignment::Center);
                    icon.VerticalAlignment(mux::VerticalAlignment::Center);
                    muxc::Grid::SetColumn(icon, 4);
                    g.Children().Append(icon);
                    t_chatTabIcons.push_back({winrt::make_weak(g), winrt::make_weak(icon)});
                }
                // Hide while Dia's Close tab (×) button is visible in column 4 (hover state).
                bool closeShown = false;
                for (auto const& c : g.Children())
                    if (auto btn = c.try_as<muxc::Button>(); btn && muxc::Grid::GetColumn(btn) == 4 &&
                        btn.Visibility() == mux::Visibility::Visible) {
                        closeShown = true;
                        break;
                    }
                auto vis = closeShown ? mux::Visibility::Collapsed : mux::Visibility::Visible;
                if (icon.Visibility() != vis) icon.Visibility(vis);
                if (fg && icon.Foreground() != fg) icon.Foreground(fg);
                return;
            }
        }
        int cnt = muxm::VisualTreeHelper::GetChildrenCount(d);
        for (int i = 0; i < cnt; i++) walkTabs(muxm::VisualTreeHelper::GetChild(d, i));
    };
    for (auto h : FindNodes(L"SpacePagingRoot")) {
        auto rootEl = Obj<mux::FrameworkElement>(h);
        if (!rootEl || !rootEl.XamlRoot() || !ShownOnScreen(rootEl)) continue;
        void* window = winrt::get_abi(rootEl.XamlRoot());
        bool chat = chatOpenRoots.count(window) != 0;
        shown.clear();
        collect(rootEl);
        // As you switch tabs, the window's title and its Chat panel don't change at once: only what holds for two
        // passes counts.
        static thread_local std::map<void*, std::pair<void*, bool>> last;
        auto row = CurrentTabRow(shown, rootEl.XamlRoot());
        std::pair<void*, bool> now{row ? winrt::get_abi(row) : nullptr, chat};
        if (std::exchange(last[window], now) == now && row) {
            if (chat) t_chatTabRows[now.first] = winrt::make_weak(row);
            else t_chatTabRows.erase(now.first);
        }
        walkTabs(rootEl);
    }
}
