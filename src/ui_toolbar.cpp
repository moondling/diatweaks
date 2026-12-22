// ui_toolbar.cpp - the hidden and thin toolbar (sliding, page clips) and the window regions around it.

#include "ui_common.h"

static thread_local bool t_sliding = false;

// ---------------------------------------------------------------- hidden toolbar (slides with the page)
// Hidden = the toolbar stays laid out but the page container (ContentGroup) is moved up by the toolbar's
// height, so the toolbar sits above the window. Showing/hiding animates that offset every frame.
// While sliding, the page keeps its size (only its position changes, which Dia passes on to its
// web-content window as a cheap move); the one resize happens at the start of a hide or the end of a
// show. It slides the toolbar with transforms instead of reflowing.

struct BarAnim {
    winrt::weak_ref<mux::FrameworkElement> group, bar;
    mux::Thickness saved{};
    double offset = 0;  // 0 = shown, -h = hidden
    double from = 0, to = 0;
    // Shown, the toolbar rests this much higher than Dia has it (-lift): the title bar's gap closed (TitleGapFor).
    double lift = 0;
    // Out on hover only: the page keeps its size while the toolbar is out (it only moves), so it isn't laid
    // out again each time the toolbar comes down. Held out (typing in it, sidebar open...), it fits the window.
    bool keepSize = false;
    double start = 0;
    bool animating = false, managed = false;
    bool gpu = false;  // this slide moves the page on the compositor (Dia's start page, see below)
    // Shown, the bar sits where Dia has it: under the page card's 4 px top margin (none with Edge-to-edge),
    // at the top of the page's card. Hidden, the whole card slides up behind that line: the group is cut
    // straight across at its old top edge, so the gap above the page stays and the toolbar doesn't show in
    // it. Dia's web page is drawn by another process and ignores the cut, but it never reaches above the line.
    muxm::RectangleGeometry clip{nullptr}, savedClip{nullptr};
    // The card's rounded top corners are its toolbar's, so hidden they go up with it. At the line the card
    // keeps them: the card (ContentHost) is cut there with its corner radius, and the web page, which Dia
    // draws square on top (the toolbar sits on it), takes the same radius on its own clip as it reaches the
    // line, shrinking to square as it moves a corner's height below it (by then the toolbar is under the curve).
    winrt::weak_ref<mux::FrameworkElement> host;
    winrt::Microsoft::UI::Composition::Visual hostVisual{nullptr};
    winrt::Microsoft::UI::Composition::RectangleClip hostClip{nullptr};
    winrt::Microsoft::UI::Composition::RectangleClip pageClip{nullptr};  // Dia's, on the web surface
    winrt::Windows::Foundation::Numerics::float2 pageTL{}, pageTR{};       // its own radii, put back
    bool overlay = false;  // "Over the page": the page stays put, only the toolbar slides (see below)
    // Over the page: the toolbar and its containers up to the group, raised above their siblings (Dia's
    // start page is XAML laid after it), with the z-index each had.
    std::vector<std::pair<winrt::weak_ref<mux::UIElement>, int>> raised;
};
static constexpr float kCutRadius = 7;  // the card's (and the page's bottom corners')

static void UnroundCut(BarAnim& a) {
    if (a.hostVisual && a.hostVisual.Clip() == a.hostClip) a.hostVisual.Clip(nullptr);
    a.hostVisual = nullptr;
    a.hostClip = nullptr;
    a.host = nullptr;
    if (a.pageClip) {
        a.pageClip.TopLeftRadius(a.pageTL);
        a.pageClip.TopRightRadius(a.pageTR);
    }
    a.pageClip = nullptr;
}

// The current tab's web surface clip (see UpdateSidebarPageCorners), or null on Dia's start page.
static winrt::Microsoft::UI::Composition::RectangleClip PageClipIn(const mux::FrameworkElement& host) {
    using winrt::Microsoft::UI::Xaml::Hosting::ElementCompositionPreview;
    auto page = FindVisual(host, [](const mux::DependencyObject& n) {
        if (winrt::get_class_name(n) != L"NativeAppComponent.WindowlessContentsControl") return false;
        auto fe = n.try_as<mux::FrameworkElement>();
        return fe && fe.ActualHeight() > 1;
    }).try_as<mux::UIElement>();
    if (!page) return nullptr;
    auto v = ElementCompositionPreview::GetElementChildVisual(page);
    return v ? v.Clip().try_as<winrt::Microsoft::UI::Composition::RectangleClip>() : nullptr;
}

static void RoundCut(BarAnim& a, const mux::FrameworkElement& g, double h, float cut) {
    using winrt::Microsoft::UI::Xaml::Hosting::ElementCompositionPreview;
    if (Engine_TweakOn(L"squareCorners")) return UnroundCut(a);
    auto host = a.host.get();
    if (!host) {
        host = FindByName(g, L"ContentHost");
        if (!host) return;
        a.host = winrt::make_weak(host);
        a.hostVisual = ElementCompositionPreview::GetElementVisual(host);
        a.hostClip = a.hostVisual.Compositor().CreateRectangleClip();
        a.hostClip.TopLeftRadius({kCutRadius, kCutRadius});
        a.hostClip.TopRightRadius({kCutRadius, kCutRadius});
    }
    float top = cut - host.ActualOffset().y;
    a.hostClip.Left(0);
    a.hostClip.Top(top);
    a.hostClip.Right((float)host.ActualWidth());
    a.hostClip.Bottom((float)host.ActualHeight() + 100000.0f);
    if (a.hostVisual.Clip() != a.hostClip) a.hostVisual.Clip(a.hostClip);
    // The page: Dia swaps its clip with the tab, so follow the one on screen and give the last one its radii back.
    auto clip = PageClipIn(host);
    if (clip != a.pageClip) {
        if (a.pageClip) {
            a.pageClip.TopLeftRadius(a.pageTL);
            a.pageClip.TopRightRadius(a.pageTR);
        }
        a.pageClip = clip;
        if (clip) a.pageTL = clip.TopLeftRadius(), a.pageTR = clip.TopRightRadius();
    }
    if (!a.pageClip) return;
    double below = h - cut;  // how far the page's top is under the line
    float r = (float)(std::max)(0.0, kCutRadius - below);
    r = (std::max)(r, a.pageTL.x);
    // With Toolbar in the title bar the toolbar over the page is see-through: the page keeps its rounded
    // corners under it too (UpdateSidebarPageCorners), as Toolbar color = Sidebar had them.
    if (TitleBarOn() && !Ui_State(L"split") && !Engine_TweakOn(L"squareCorners")) r = (std::max)(r, kPageClipTop);
    if (a.pageClip.TopLeftRadius().x != r) {
        a.pageClip.TopLeftRadius({r, r});
        a.pageClip.TopRightRadius({r, r});
    }
}

static void ClipBarGroup(BarAnim& a, const mux::FrameworkElement& g, double h) {
    if (!a.clip) a.clip = muxm::RectangleGeometry();
    // The line the toolbar hides behind: the group's top as Dia has it while hidden, coming up by `lift` to
    // the window buttons' top as the toolbar comes out (its shown position is -lift), so it's never cut.
    double o = -a.offset, L = a.lift;
    double p = h > L ? std::clamp((o - L) / (h - L), 0.0, 1.0) : 1.0;  // 0 = out, 1 = hidden
    float cut = (float)(std::max)(0.0, o - L * (1 - p));
    wf::Rect r{-10000.0f, cut, 100000.0f, 100000.0f};
    auto cur = a.clip.Rect();
    if (cur.Y != r.Y || cur.X != r.X) a.clip.Rect(r);
    if (g.Clip() != a.clip) g.Clip(a.clip);
    RoundCut(a, g, h, cut);
}

// "Over the page" (hideToolbar = overlay): the page container stays moved up by the toolbar's height,
// hidden or shown, so the page never moves or resizes. Only the toolbar slides, by a translation that
// brings it back down over the top of the page. Web pages are Chromium windows above all of Dia's XAML,
// so the toolbar can't draw over them: while it's out, their top is cut away (a window region) by as
// much as the toolbar covers, and the toolbar shows (and takes clicks) there.
static bool OverlayToolbar() { return Engine_TweakValue(L"hideToolbar") == L"overlay"; }
static void UpdatePageClips();

static void RaiseBar(BarAnim& a, bool raise) {
    if (!raise) {
        for (auto& [w, z] : a.raised)
            if (auto el = w.get()) muxc::Canvas::SetZIndex(el, z);
        a.raised.clear();
        return;
    }
    if (!a.raised.empty()) return;
    auto g = a.group.get();
    auto b = a.bar.get();
    if (!g || !b) return;
    for (mux::DependencyObject d = b; d && d != g;) {
        auto parent = muxm::VisualTreeHelper::GetParent(d);
        if (parent.try_as<muxc::Panel>())
            if (auto el = d.try_as<mux::UIElement>()) {
                a.raised.push_back({winrt::make_weak(el), muxc::Canvas::GetZIndex(el)});
                muxc::Canvas::SetZIndex(el, 1000);
            }
        d = parent;
    }
}

// Dia's start page (New Tab) is drawn in XAML with effects, so moving it by margin re-lays it out every
// frame and stutters. For it, the slide runs as a compositor translation and the margin is set once,
// at the end. Web pages are separate windows that only move, so they keep the margin slide.
static void SetTranslation(const mux::UIElement& el, float y, bool animateTo, double ms) {
    using winrt::Microsoft::UI::Xaml::Hosting::ElementCompositionPreview;
    ElementCompositionPreview::SetIsTranslationEnabled(el, true);
    auto v = ElementCompositionPreview::GetElementVisual(el);
    if (!animateTo) {
        v.StopAnimation(L"Translation");
        v.Properties().InsertVector3(L"Translation", {0.0f, y, 0.0f});
        return;
    }
    auto c = v.Compositor();
    auto anim = c.CreateVector3KeyFrameAnimation();
    anim.InsertKeyFrame(0.0f, {0.0f, 0.0f, 0.0f});
    anim.InsertKeyFrame(1.0f, {0.0f, y, 0.0f}, c.CreateCubicBezierEasingFunction({0.215f, 0.61f}, {0.355f, 1.0f}));
    anim.Duration(std::chrono::milliseconds((int)ms));
    v.StartAnimation(L"Translation", anim);
}
static thread_local std::map<InstanceHandle, BarAnim> t_bars;
static thread_local winrt::event_token t_renderToken{};
static thread_local bool t_renderHooked = false;
// (The slide takes SlideMs: see SetCaptionHidden.)

double NowMs() {
    LARGE_INTEGER f, c;
    QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&c);
    return c.QuadPart * 1000.0 / f.QuadPart;
}

// The toolbar's pane row is outside what the rules reach. Use the selected height for the slide too,
// before a newly opened tab has completed layout.
static double RequestedPaneHeight() {
    return Engine_TweakOn(L"toolbarHeight") ? 34 : 0;
}

static double BarHeight(BarAnim& a) {
    if (double height = RequestedPaneHeight()) return height;
    auto b = a.bar.get();
    double h = b ? b.ActualHeight() : 0;
    return h > 1 ? h : 40;
}

// Dia sets the row again on some tab switches: a watch reapplies the selected height before layout.
struct ThinRow {
    winrt::weak_ref<muxc::RowDefinition> row;
    mux::GridLength dia{};  // Dia's height, given back on off
    double applied = 0;
    int64_t token = 0;
    bool changing = false;
};
static thread_local std::map<void*, ThinRow> t_thinRows;

// When Short (32 px) toolbar is on below the title bar with Dia's address bar, zero out Dia's downward
// TranslateTransform on AddressRichEditBox and vertically center the address hosts so the text sits dead center.
static thread_local std::vector<SavedProp> t_shortAddrSaved;

static void ShortAddrSet(const mux::FrameworkElement& o, const mux::DependencyProperty& dp, const wf::IInspectable& v) {
    if (!o) return;
    bool known = false;
    for (auto& s : t_shortAddrSaved)
        if (s.el.get() == o && s.dp == dp) { known = true; break; }
    if (!known) t_shortAddrSaved.push_back(SaveProp(o, dp));
    o.SetValue(dp, v);
}

static void UpdateShortAddressCentering() {
    bool on = Engine_TweakOn(L"toolbarHeight");
    if (!on) {
        for (auto& s : t_shortAddrSaved) PutBack(s);
        t_shortAddrSaved.clear();
        return;
    }
    t_shortAddrSaved.erase(std::remove_if(t_shortAddrSaved.begin(), t_shortAddrSaved.end(),
                                          [](const SavedProp& s) { return !s.el.get(); }),
                           t_shortAddrSaved.end());
    for (auto h : FindNodes(L"NavigationBarHost")) {
        auto bar = Obj<mux::FrameworkElement>(h);
        if (!bar) continue;
        // Skip toolbars moved into diatweaksTitleBar (CompactTitleBar handles them) or hosting Centered's strip.
        bool inTitleBar = false;
        for (mux::DependencyObject p = bar; p; p = muxm::VisualTreeHelper::GetParent(p))
            if (auto fe = p.try_as<mux::FrameworkElement>(); fe && fe.Name() == L"diatweaksTitleBar") {
                inTitleBar = true;
                break;
            }
        if (inTitleBar || FindByName(bar, L"diatweaksArcWinStrip")) continue;
        for (auto name : {L"AssistantBarHost", L"AssistantBar", L"TitleGrid", L"UrlBarHitTarget"}) {
            if (auto fe = FindByName(bar, name)) {
                if (fe.VerticalAlignment() != mux::VerticalAlignment::Center)
                    ShortAddrSet(fe, mux::FrameworkElement::VerticalAlignmentProperty(),
                                 winrt::box_value(mux::VerticalAlignment::Center));
                auto m = fe.Margin();
                if (m.Top != 0 || m.Bottom != 0)
                    ShortAddrSet(fe, mux::FrameworkElement::MarginProperty(),
                                 winrt::box_value(mux::Thickness{m.Left, 0, m.Right, 0}));
            }
        }
        if (auto editor = FindByName(bar, L"AddressRichEditBox")) {
            if (editor.VerticalAlignment() != mux::VerticalAlignment::Center)
                ShortAddrSet(editor, mux::FrameworkElement::VerticalAlignmentProperty(),
                             winrt::box_value(mux::VerticalAlignment::Center));
            if (auto offset = editor.RenderTransform().try_as<muxm::TranslateTransform>();
                offset && std::abs(offset.Y()) > 0.1) {
                muxm::TranslateTransform centered;
                centered.X(offset.X());
                centered.Y(0);
                ShortAddrSet(editor, mux::UIElement::RenderTransformProperty(), centered);
            }
        }
    }
}

void UpdateThinToolbar() {
    double height = RequestedPaneHeight();
    for (auto it = t_thinRows.begin(); it != t_thinRows.end();) {
        auto row = it->second.row.get();
        if (row && height) {
            ++it;
            continue;
        }
        if (row) {
            row.UnregisterPropertyChangedCallback(muxc::RowDefinition::HeightProperty(), it->second.token);
            auto current = row.Height();
            if (current.GridUnitType == mux::GridUnitType::Pixel && current.Value == it->second.applied)
                row.Height(it->second.dia);
        }
        it = t_thinRows.erase(it);
    }
    if (!height) {
        UpdateShortAddressCentering();
        return;
    }
    for (auto h : FindNodes(L"NavigationChromeHost")) {
        auto grid = Obj<muxc::Grid>(h);
        if (!grid || grid.RowDefinitions().Size() == 0) continue;
        auto row = grid.RowDefinitions().GetAt(0);
        auto cur = row.Height();
        if (!t_thinRows.count(winrt::get_abi(row))) {
            if (cur.GridUnitType != mux::GridUnitType::Pixel || cur.Value <= 0) continue;
            auto key = winrt::get_abi(row);
            auto token = row.RegisterPropertyChangedCallback(muxc::RowDefinition::HeightProperty(),
                [key](mux::DependencyObject const& o, auto&&) {
                    auto it = t_thinRows.find(key);
                    auto r = o.try_as<muxc::RowDefinition>();
                    if (it == t_thinRows.end() || !r || it->second.changing) return;
                    auto v = r.Height();
                    if (v.GridUnitType == mux::GridUnitType::Pixel && v.Value == it->second.applied) return;
                    it->second.dia = v;
                    it->second.changing = true;
                    r.Height({it->second.applied, mux::GridUnitType::Pixel});
                    it->second.changing = false;
                });
            t_thinRows[key] = {winrt::make_weak(row), cur, height, token, false};
        }
        auto& state = t_thinRows.at(winrt::get_abi(row));
        state.applied = height;
        if (cur.Value != height || cur.GridUnitType != mux::GridUnitType::Pixel) {
            state.changing = true;
            row.Height({height, mux::GridUnitType::Pixel});
            state.changing = false;
        }
    }
    UpdateShortAddressCentering();
}

// settled: fit the page to the window. Otherwise keep the page at its full (hidden-toolbar) height so
// moving it doesn't resize it.
static void ApplyOffset(BarAnim& a, double h, bool settled) {
    auto g = a.group.get();
    if (!g) return;
    if (a.overlay) {
        mux::Thickness m{a.saved.Left, a.saved.Top - h, a.saved.Right, a.saved.Bottom};
        auto cur = g.Margin();
        if (cur.Left != m.Left || cur.Top != m.Top || cur.Right != m.Right || cur.Bottom != m.Bottom) g.Margin(m);
        if (auto b = a.bar.get()) {
            float y = (float)(a.offset + h);
            if (b.Translation().y != y) b.Translation({0.0f, y, 0.0f});
        }
        RaiseBar(a, true);
        return;
    }
    double top = a.offset;
    // On Dia's start page the page keeps one height even when settled (it centers its content, so a
    // resize would make it jump); so does any page while the toolbar is only out on hover (keepSize).
    // Otherwise websites fit the window once the slide ends.
    bool constantHeight = !settled || a.keepSize || Ui_State(L"newTab");
    double bottom = constantHeight ? -(h + top) : 0;
    mux::Thickness m{a.saved.Left, a.saved.Top + top, a.saved.Right, a.saved.Bottom + bottom};
    auto cur = g.Margin();
    if (cur.Left != m.Left || cur.Top != m.Top || cur.Right != m.Right || cur.Bottom != m.Bottom) g.Margin(m);
    ClipBarGroup(a, g, h);
}

static void OnRendering(wf::IInspectable const&, wf::IInspectable const&);

static void EnsureRendering(bool on) {
    t_sliding = on;
    if (on && !t_renderHooked) {
        t_renderToken = muxm::CompositionTarget::Rendering(OnRendering);
        t_renderHooked = true;
    } else if (!on && t_renderHooked) {
        muxm::CompositionTarget::Rendering(t_renderToken);
        t_renderHooked = false;
    }
}

static void OnRendering(wf::IInspectable const&, wf::IInspectable const&) {
    bool any = false;
    double now = NowMs();
    for (auto& [hnd, a] : t_bars) {
        if (!a.animating) continue;
        double h = BarHeight(a);
        double t = (now - a.start) / SlideMs(a.to > a.from);
        if (t >= 1) {
            a.offset = a.to;
            a.animating = false;
            ApplyOffset(a, h, true);
            if (a.gpu) {
                // Same frame: the margin takes over from the translation, so nothing jumps.
                if (auto g = a.group.get()) SetTranslation(g, 0, false, 0);
                a.gpu = false;
            }
            continue;
        }
        double e = 1 - std::pow(1 - t, 3);  // ease-out cubic
        a.offset = a.from + (a.to - a.from) * e;
        if (!a.gpu) ApplyOffset(a, h, false);
        any = true;
    }
    UpdatePageClips();  // (the cut-away top of the page follows the sliding toolbar)
    for (auto& [h, st] : t_arc)
        if (st.address.get()) FlushArcTrailing(st);
    if (!any) EnsureRendering(false);
}

static bool FocusWithin(const mux::FrameworkElement& bar) {
    try {
        auto root = bar.XamlRoot();
        if (!root) return false;
        for (auto f = mux::Input::FocusManager::GetFocusedElement(root).try_as<mux::DependencyObject>(); f;
             f = muxm::VisualTreeHelper::GetParent(f))
            if (f == bar) return true;
    } catch (...) {
    }
    return false;
}

// Peek's preview is a Dia window shown clipped to its page: its toolbar stays where Dia puts it (so the
// page is laid out plainly under it, and the clip cuts the toolbar away).
static HWND t_peekWindow = nullptr;
void Ui_SetPeekWindow(HWND w) { t_peekWindow = w; }
bool IsPeekRoot(const mux::XamlRoot& root) { return t_peekWindow && root && TopWindowFor(root) == t_peekWindow; }
static bool PeekWindowShown() { return t_peekWindow != nullptr; }

// Peek's preview window can't be resized, maximized or minimized (its edges, a double-click, Win+Up...).
// False until WinUI has made its AppWindow.
bool Ui_PeekFixedSize(HWND w) {
    try {
        auto app = winrt::Microsoft::UI::Windowing::AppWindow::GetFromWindowId(
            winrt::Microsoft::UI::WindowId{(uint64_t)(uintptr_t)w});
        if (!app) return false;
        auto presenter = app.Presenter().try_as<winrt::Microsoft::UI::Windowing::OverlappedPresenter>();
        if (!presenter) return false;
        presenter.IsResizable(false);
        presenter.IsMaximizable(false);
        presenter.IsMinimizable(false);
        return true;
    } catch (...) {
        return false;
    }
}

void UpdateHiddenToolbar() {
    UpdateThinToolbar();
    bool hide = Engine_TweakOn(L"hideToolbar") || ArcSidebarOn();
    bool show = (Engine_TweakOn(L"hideToolbar") && Engine_Hover()) ||
                (Engine_TweakOn(L"showToolbarWithSidebar") && Ui_State(L"sidebarOpen")) ||
                (Engine_TweakOn(L"showToolbarOnNewTab") && Ui_State(L"newTab"));
    bool hideAll = hide;
    for (auto gh : FindNodes(L"ContentGroup")) {
        auto& a = t_bars[gh];
        auto group = a.group.get();
        if (!group) {
            group = Obj<mux::FrameworkElement>(gh);
            if (!group) continue;
            a.group = winrt::make_weak(group);
            auto bar = FindVisual(group, [](const mux::DependencyObject& d) {
                auto fe = d.try_as<mux::FrameworkElement>();
                return fe && fe.Name() == L"NavigationBarHost";
            });
            if (auto fe = bar.try_as<mux::FrameworkElement>()) a.bar = winrt::make_weak(fe);
        }
        // Peek's preview window: left exactly as Dia lays it out (no hiding, no slide), so its page keeps
        // its size while Peek places it.
        bool peek = t_peekWindow && group.XamlRoot() && TopWindowFor(group.XamlRoot()) == t_peekWindow;
        hide = hideAll && !peek;
        if (!hide && !a.managed) continue;
        if (!a.managed) {
            a.saved = group.Margin();
            a.savedClip = group.Clip();
            a.managed = true;
            a.offset = 0;
            a.to = 0;
        }
        auto barEl = a.bar.get();
        // Over the page moves the toolbar itself, so it has to be the one on screen: Dia shows another
        // toolbar on its start page (the one found first is then left empty, with no size).
        if (a.overlay && (!barEl || barEl.ActualWidth() < 1)) {
            auto live = FindVisual(group, [](const mux::DependencyObject& d) {
                auto fe = d.try_as<mux::FrameworkElement>();
                return fe && fe.Name() == L"NavigationBarHost" && fe.ActualWidth() >= 1;
            }).try_as<mux::FrameworkElement>();
            if (live && live != barEl) {
                RaiseBar(a, false);
                if (barEl) barEl.Translation({0.0f, 0.0f, 0.0f});
                a.bar = winrt::make_weak(live);
                barEl = live;
                ApplyOffset(a, BarHeight(a), !a.animating);
            }
        }
        bool pillFocus = false;
        bool focused = barEl && FocusWithin(barEl) && !pillFocus;
        bool want = !hide || show || focused;
        double h = BarHeight(a);
        // Out for a while (typing in it, the sidebar open, a new tab): the page fits under it. Out on hover only:
        // the page keeps its size.
        bool held = focused || (Engine_TweakOn(L"showToolbarWithSidebar") && Ui_State(L"sidebarOpen")) ||
                    (Engine_TweakOn(L"showToolbarOnNewTab") && Ui_State(L"newTab"));
        a.keepSize = hide && !held;
        a.lift = hide ? TitleGapFor(group, a.saved.Top) : 0;
        double target = !hide ? 0 : want ? -a.lift : -h;
        // Over the page or pushing it down (switching the option, or the tweak going off, which hands the
        // page back to Dia's layout): finish any slide where it was heading, then carry on the new way.
        bool overlay = hide && Engine_TweakOn(L"hideToolbar") && OverlayToolbar();
        if (a.overlay != overlay) {
            if (a.gpu) SetTranslation(group, 0, false, 0), a.gpu = false;
            if (a.overlay && barEl) barEl.Translation({0.0f, 0.0f, 0.0f});
            if (a.overlay) RaiseBar(a, false);
            if (overlay) {
                if (group.Clip() == a.clip) group.Clip(a.savedClip);
                UnroundCut(a);
            }
            a.overlay = overlay;
            a.animating = false;
            a.offset = a.to;
            ApplyOffset(a, h, true);
        }
        if (!hide && !a.animating && a.offset > -0.5) {
            // Tweak off and the toolbar is fully back: hand Dia its own margin, clip and corners back.
            group.Margin(a.saved);
            if (group.Clip() == a.clip) group.Clip(a.savedClip);
            a.savedClip = nullptr;
            UnroundCut(a);
            a.managed = false;
            continue;
        }
        if (a.to == target && (a.animating || std::abs(a.offset - target) < 0.5)) {
            if (!a.animating) ApplyOffset(a, h, true);  // keep it put if Dia re-laid out the page
            continue;
        }
        if (a.gpu && a.animating) {
            // Changing direction mid-slide: settle where it is now, then start the new slide from there.
            ApplyOffset(a, h, false);
            SetTranslation(group, 0, false, 0);
        }
        a.from = a.offset;
        a.to = target;
        a.start = NowMs();
        a.animating = true;
        a.gpu = !a.overlay && Ui_State(L"newTab");
        if (!want || a.gpu) ApplyOffset(a, h, false);  // grow the page once up front; then it only moves
        if (a.gpu) SetTranslation(group, (float)(target - a.from), true, SlideMs(want));
        EnsureRendering(true);
    }
    for (auto it = t_bars.begin(); it != t_bars.end();)
        it = it->second.group.get() ? std::next(it) : t_bars.erase(it);
    UpdatePageClips();
    UpdateCaptionsForToolbar();
}

// ---- Over the page: the page windows' tops cut away under the toolbar.
// The windows given a region here, with the rects last cut from each (window pixels).
static thread_local std::map<HWND, std::vector<RECT>> t_pageClips;

static void UnclipPage(HWND w) {
    if (IsWindow(w)) SetWindowRgn(w, nullptr, TRUE);
}

static void UpdatePageClips() {
    // Where each window's overlaid toolbars are now, in screen pixels.
    std::map<HWND, std::vector<RECT>> bars;
    for (auto& [hnd, a] : t_bars) {
        if (!a.managed || !a.overlay) continue;
        auto g = a.group.get();
        auto b = a.bar.get();
        if (!g || !b) continue;
        auto root = g.XamlRoot();
        if (!root) continue;
        double h = BarHeight(a);
        double shown = a.offset + h;  // how much of the toolbar is in the window
        if (shown < 0.5) continue;
        HWND top = TopWindowFor(root);
        if (!top) continue;
        double sc = root.RasterizationScale();
        // The group sits a toolbar's height above where Dia would put it; the toolbar is at its top and
        // slides down by `shown`.
        auto at = g.TransformToVisual(nullptr).TransformPoint({0, 0});
        double barLeft = b.TransformToVisual(g).TransformPoint({0, 0}).X + at.X;
        POINT origin{0, 0};
        ClientToScreen(top, &origin);
        RECT r{origin.x + (LONG)std::floor(barLeft * sc), origin.y + (LONG)std::floor((at.Y + h) * sc),
               origin.x + (LONG)std::ceil((barLeft + b.ActualWidth()) * sc),
               origin.y + (LONG)std::ceil((at.Y + h + shown) * sc)};
        if (r.right > r.left && r.bottom > r.top) bars[top].push_back(r);
    }
    // Every page window (Dia's Chromium windows, not the Tidy Tabs chat kept hidden) under one of them.
    std::map<HWND, std::vector<RECT>> want;
    for (auto& [top, rects] : bars) {
        struct Ctx {
            HWND top;
            const std::vector<RECT>* rects;
            std::map<HWND, std::vector<RECT>>* want;
        } ctx{top, &rects, &want};
        EnumChildWindows(top, [](HWND w, LPARAM l) -> BOOL {
            auto& c = *(Ctx*)l;
            if (GetParent(w) != c.top) return TRUE;
            wchar_t cls[64];
            GetClassNameW(w, cls, 64);
            RECT wr, on;
            if (wcscmp(cls, L"Chrome_WidgetWin_1") || !IsWindowVisible(w) || !GetWindowRect(w, &wr))
                return TRUE;
            std::vector<RECT> cut;
            for (auto& r : *c.rects)
                if (IntersectRect(&on, &r, &wr)) cut.push_back({on.left - wr.left, on.top - wr.top, on.right - wr.left, on.bottom - wr.top});
            if (!cut.empty()) (*c.want)[w] = cut;
            return TRUE;
        }, (LPARAM)&ctx);
    }
    auto same = [](const std::vector<RECT>& x, const std::vector<RECT>& y) {
        if (x.size() != y.size()) return false;
        for (size_t i = 0; i < x.size(); i++)
            if (!EqualRect(&x[i], &y[i])) return false;
        return true;
    };
    for (auto it = t_pageClips.begin(); it != t_pageClips.end();) {
        if (!want.count(it->first)) {
            UnclipPage(it->first);
            it = t_pageClips.erase(it);
        } else
            ++it;
    }
    for (auto& [w, cut] : want) {
        auto old = t_pageClips.find(w);
        if (old != t_pageClips.end() && same(old->second, cut)) continue;
        if (old == t_pageClips.end()) {
            // A shape someone else gave it (Dia's, or another tweak's): leave that window alone.
            HRGN cur = CreateRectRgn(0, 0, 0, 0);
            bool has = GetWindowRgn(w, cur) != ERROR;
            DeleteObject(cur);
            if (has) continue;
        }
        // Everything (the window can grow) but the toolbar.
        HRGN rgn = CreateRectRgn(-32768, -32768, 32767, 32767);
        for (auto& r : cut) {
            HRGN hole = CreateRectRgnIndirect(&r);
            CombineRgn(rgn, rgn, hole, RGN_DIFF);
            DeleteObject(hole);
        }
        SetWindowRgn(w, rgn, TRUE);  // the system now owns `rgn`
        t_pageClips[w] = cut;
    }
}

// Dia also lays an invisible window over the toolbar strip (BoostBrowser.WindowCaptionInputSink before
// Dia 1.6, BoostBrowser.NativeCaptionInputWindow since) that
// turns presses there into window drags. With the toolbar hidden the page sits under it, so its shape is
// cut down to the sidebar part; Dia's own shape is put back when the toolbar shows.
struct SinkState {
    HWND sink = nullptr;
    HRGN dia = nullptr;     // Dia's shape (owned copy), or null if it had none
    bool diaHadRegion = false;
    HRGN mine = nullptr;    // the shape we last applied (owned copy, for comparing)
};
static thread_local std::map<HWND, SinkState> t_sinks;  // keyed by top-level window

static HWND FindSink(HWND top) {
    struct Ctx { HWND found = nullptr; } ctx;
    EnumChildWindows(top, [](HWND h, LPARAM lp) -> BOOL {
        wchar_t cls[64];
        GetClassNameW(h, cls, 64);
        if (wcscmp(cls, L"BoostBrowser.WindowCaptionInputSink") == 0 ||
            wcscmp(cls, L"BoostBrowser.NativeCaptionInputWindow") == 0) {  // (its name since Dia 1.6)
            reinterpret_cast<Ctx*>(lp)->found = h;
            return FALSE;
        }
        return TRUE;
    }, (LPARAM)&ctx);
    return ctx.found;
}

static HRGN CopyRgn(HRGN r) {
    if (!r) return nullptr;
    HRGN c = CreateRectRgn(0, 0, 0, 0);
    CombineRgn(c, r, nullptr, RGN_COPY);
    return c;
}

static void RestoreSink(SinkState& st) {
    if (!st.sink || !IsWindow(st.sink)) return;
    HRGN current = CreateRectRgn(0, 0, 0, 0);
    bool ours = st.mine && GetWindowRgn(st.sink, current) != ERROR && EqualRgn(current, st.mine);
    DeleteObject(current);
    if (ours) SetWindowRgn(st.sink, st.diaHadRegion ? CopyRgn(st.dia) : nullptr, TRUE);
    if (st.mine) DeleteObject(st.mine), st.mine = nullptr;
}

// pageLeftPx: where the page starts, in the top-level window's client pixels.
static void TrimSink(HWND top, bool trim, int pageLeftPx) {
    auto& st = t_sinks[top];
    if (!st.sink || !IsWindow(st.sink)) st = SinkState{}, st.sink = FindSink(top);
    if (!st.sink) return;
    if (!trim) {
        if (st.mine) RestoreSink(st);
        return;
    }
    // What shape does the sink have now? If it's not the one we set, Dia changed it: that's Dia's.
    HRGN cur = CreateRectRgn(0, 0, 0, 0);
    bool has = GetWindowRgn(st.sink, cur) != ERROR;
    if (!st.mine || !has || !EqualRgn(cur, st.mine)) {
        if (st.dia) DeleteObject(st.dia);
        st.dia = has ? CopyRgn(cur) : nullptr;
        st.diaHadRegion = has;
        RECT wr;
        GetWindowRect(st.sink, &wr);
        POINT origin{0, 0};
        ClientToScreen(top, &origin);
        int keepW = pageLeftPx - (wr.left - origin.x);  // sidebar part, in the sink's own coordinates
        HRGN want = CreateRectRgn(0, 0, (std::max)(0, keepW), wr.bottom - wr.top);
        if (has) CombineRgn(want, want, cur, RGN_AND);
        if (st.mine) DeleteObject(st.mine);
        st.mine = CopyRgn(want);
        SetWindowRgn(st.sink, want, TRUE);  // the system now owns `want`
    }
    DeleteObject(cur);
}

// The top-level window owning this XAML root. Multiple windows can have the same client size.
HWND TopWindowFor(const mux::XamlRoot& root) {
    if (!root) return nullptr;
    try {
        auto environment = root.ContentIslandEnvironment();
        if (!environment) return nullptr;
        auto id = environment.AppWindowId();
        HWND top = GetAncestor((HWND)(uintptr_t)id.Value, GA_ROOT);
        return top && IsWindow(top) ? top : nullptr;
    } catch (...) {
        return nullptr;
    }
}

static std::vector<winrt::Windows::Graphics::RectInt32> RegularToolbarClickRects(const mux::XamlRoot& root) {
    std::vector<winrt::Windows::Graphics::RectInt32> out;
    if (!root || ArcWindowsOn() || !TitleBarMoveOn()) return out;
    double scale = root.RasterizationScale();
    auto take = [&](const mux::FrameworkElement& fe, double x, double width) {
        auto at = fe.TransformToVisual(nullptr).TransformPoint({0, 0});
        int left = (int)std::floor(x * scale), right = (int)std::ceil((x + width) * scale);
        int top = (int)std::floor(at.Y * scale), bottom = (int)std::ceil((at.Y + fe.ActualHeight()) * scale);
        if (right > left && bottom > top) out.push_back({left, top, right - left, bottom - top});
    };
    for (auto& state : t_titleBars) {
        auto bar = state.bar.get();
        if (!bar || !bar.IsLoaded() || bar.XamlRoot() != root || !ShownOnScreen(bar)) continue;
        std::function<void(const mux::DependencyObject&, int)> buttons = [&](const mux::DependencyObject& d, int depth) {
            if (depth > 16) return;
            if (auto button = d.try_as<muxc::Primitives::ButtonBase>();
                button && button.ActualWidth() > 0 && button.ActualHeight() > 0 && ShownOnScreen(button)) {
                take(button, button.TransformToVisual(nullptr).TransformPoint({0, 0}).X, button.ActualWidth());
                return;
            }
            int count = muxm::VisualTreeHelper::GetChildrenCount(d);
            for (int i = 0; i < count; ++i) buttons(muxm::VisualTreeHelper::GetChild(d, i), depth + 1);
        };
        buttons(bar, 0);
        if (auto text = FindByName(bar, L"AddressRichEditBox").try_as<muxc::RichEditBox>();
            text && text.ActualWidth() > 0 && ShownOnScreen(text)) {
            winrt::hstring raw;
            text.Document().GetText(winrt::Microsoft::UI::Text::TextGetOptions::None, raw);
            std::wstring displayed(raw);
            while (!displayed.empty() && iswspace(displayed.back())) displayed.pop_back();
            muxc::TextBlock measure;
            measure.Text(displayed);
            measure.FontFamily(text.FontFamily());
            measure.FontSize(text.FontSize());
            measure.FontWeight(text.FontWeight());
            measure.Measure({std::numeric_limits<float>::infinity(), std::numeric_limits<float>::infinity()});
            double x = text.TransformToVisual(nullptr).TransformPoint({0, 0}).X + text.Padding().Left;
            double width = (std::min)(text.ActualWidth() - text.Padding().Left,
                (std::max)(64.0, std::ceil((double)measure.DesiredSize().Width) + 8));
            take(text, x, width);
        }
    }
    return out;
}

// ---- Edge-to-edge: a maximized window that sits inside the screen.
// Dia 1.8 can maximize its window onto the screen's exact rectangle (it covers the taskbar too)
// instead of hanging the window's frame off the screen's edges as Windows does. The frame is then
// inside the screen: an empty band all around the window with the desktop showing through, and the
// pointer at the very top of the screen is on that band, not on the window's top (so a hidden toolbar
// doesn't come back on hover). With edge-to-edge on, such a window's page fills all of it.
static bool InsideScreen(const RECT& win) {
    MONITORINFO mi{sizeof(mi)};
    if (!GetMonitorInfoW(MonitorFromRect(&win, MONITOR_DEFAULTTONEAREST), &mi)) return false;
    const RECT& m = mi.rcMonitor;
    return win.left >= m.left && win.top >= m.top && win.right <= m.right && win.bottom <= m.bottom;
}

static const UINT_PTR kEdgeFrameId = 0x45324545;  // 'E2EE'

static LRESULT CALLBACK EdgeFrameProc(HWND h, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR) {
    if (msg == WM_NCCALCSIZE && wp && IsZoomed(h)) {
        auto* p = reinterpret_cast<NCCALCSIZE_PARAMS*>(lp);
        RECT win = p->rgrc[0];  // the window's new rectangle (Dia's answer turns it into the page's)
        LRESULT r = DefSubclassProc(h, msg, wp, lp);
        if (InsideScreen(win)) p->rgrc[0] = win;
        return r;
    }
    if (msg == WM_NCDESTROY) RemoveWindowSubclass(h, EdgeFrameProc, id);
    return DefSubclassProc(h, msg, wp, lp);
}

static thread_local std::set<HWND> t_edgeFrames;

// Has Windows ask the window for its frame again (only when it's maximized inside the screen, the one
// case the answer changes).
static void RefreshFrame(HWND w) {
    RECT r;
    if (IsZoomed(w) && GetWindowRect(w, &r) && InsideScreen(r))
        SetWindowPos(w, nullptr, 0, 0, 0, 0,
                     SWP_FRAMECHANGED | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOACTIVATE);
}

static void UpdateEdgeFrames() {
    bool on = Engine_TweakOn(L"edgeToEdge");
    if (on) {
        std::vector<HWND> wins;
        EnumThreadWindows(GetCurrentThreadId(), [](HWND h, LPARAM lp) -> BOOL {
            wchar_t cls[64];
            GetClassNameW(h, cls, 64);
            if (!wcscmp(cls, L"WinUIDesktopWin32WindowClass") && h != t_peekWindow && FindSink(h))
                reinterpret_cast<std::vector<HWND>*>(lp)->push_back(h);
            return TRUE;
        }, (LPARAM)&wins);
        for (HWND w : wins)
            if (!t_edgeFrames.count(w) && SetWindowSubclass(w, EdgeFrameProc, kEdgeFrameId, 0)) {
                t_edgeFrames.insert(w);
                RefreshFrame(w);
            }
    }
    for (auto it = t_edgeFrames.begin(); it != t_edgeFrames.end();) {
        if (IsWindow(*it) && on) {
            ++it;
            continue;
        }
        if (IsWindow(*it)) {
            RemoveWindowSubclass(*it, EdgeFrameProc, kEdgeFrameId);
            RefreshFrame(*it);  // (Dia's own frame back)
        }
        it = t_edgeFrames.erase(it);
    }
}

HWND Ui_TopWindowFor(const mux::XamlRoot& root) { return TopWindowFor(root); }  // (media.cpp)

// The empty space that drags the window, in window pixels, as in Arc's title bar: in Arc (Windows) the
// strip minus its left buttons, the centered group and its right buttons; in both Arc modes the sidebar's
// header row (logo, toggle, name, ← → ↻) minus its buttons and the name; with Toolbar in the title bar,
// the moved toolbar's empty space.
static std::vector<winrt::Windows::Graphics::RectInt32> ToolbarDragRects(const mux::XamlRoot& root) {
    std::vector<winrt::Windows::Graphics::RectInt32> out;
    if (!root) return out;
    double sc = root.RasterizationScale();
    if (ArcWindowsOn() || ArcSidebarOn()) {
        for (auto h : FindNodes(L"WindowDragHeader")) {
            auto header = Obj<mux::FrameworkElement>(h);
            if (!header || header.XamlRoot() != root || !ShownOnScreen(header) || header.ActualWidth() <= 0) continue;
            auto at = header.TransformToVisual(nullptr).TransformPoint({0, 0});
            if (at.X + header.ActualWidth() <= 0 || at.Y + header.ActualHeight() <= 0) continue;
            std::vector<std::pair<double, double>> taken;
            FirstIn(header, [&](const mux::FrameworkElement& fe) {
                bool hit = fe.try_as<muxc::Primitives::ButtonBase>() || fe.Name() == L"TitleTextPresenter";
                if (hit && fe.Visibility() == mux::Visibility::Visible && fe.ActualWidth() > 0 && ShownOnScreen(fe)) {
                    double x = fe.TransformToVisual(nullptr).TransformPoint({0, 0}).X;
                    taken.push_back({x - 2, x + fe.ActualWidth() + 2});
                }
                return false;
            });
            std::sort(taken.begin(), taken.end());
            double x = at.X, end = at.X + header.ActualWidth(), top = (std::max)(0.0, (double)at.Y), bottom = at.Y + header.ActualHeight();
            auto add = [&](double l, double r) {
                if (r - l < 4) return;
                out.push_back({(int)std::ceil(l * sc), (int)std::floor(top * sc), (int)std::floor((r - l) * sc), (int)std::floor((bottom - top) * sc)});
            };
            for (auto& [l, r] : taken) {
                if (l > x) add(x, (std::min)(l, end));
                x = (std::max)(x, r);
            }
            if (x < end) add(x, end);
        }
    }
    if (!ArcWindowsOn()) {
        auto clickable = RegularToolbarClickRects(root);
        if (!TitleBarMoveOn()) return out;
        for (auto& state : t_titleBars) {
            auto bar = state.bar.get();
            if (!bar || !bar.IsLoaded() || bar.XamlRoot() != root || !ShownOnScreen(bar)) continue;
            auto at = bar.TransformToVisual(nullptr).TransformPoint({0, 0});
            int first = (int)std::ceil(at.X * sc), end = (int)std::floor((at.X + bar.ActualWidth()) * sc);
            int top = (int)std::ceil((std::max)(0.0, (double)at.Y) * sc);
            int bottom = (int)std::floor((at.Y + bar.ActualHeight()) * sc);
            if (bottom <= top) continue;
            std::vector<std::pair<int, int>> occupied;
            for (auto rect : clickable)
                if (rect.Y < bottom && rect.Y + rect.Height > top)
                    occupied.push_back({rect.X, rect.X + rect.Width});
            std::sort(occupied.begin(), occupied.end());
            auto gap = [&](int left, int right) {
                if (right - left >= 2) out.push_back({left, top, right - left, bottom - top});
            };
            for (auto [left, right] : occupied) {
                if (left > first) gap(first, (std::min)(left, end));
                first = (std::max)(first, right);
            }
            if (first < end) gap(first, end);
        }
        return out;
    }
    for (auto& [h, b] : t_arcWin) {
        auto bar = b.toolbar.get();
        // (Not loaded: left in a tab's toolbar that Dia took out of the window. Its spot would be made up.)
        if (!bar || !bar.IsLoaded() || bar.XamlRoot() != root || !ShownOnScreen(bar) || bar.ActualWidth() <= 0) continue;
        auto at = bar.TransformToVisual(nullptr).TransformPoint({0, 0});
        double top = at.Y, bottom = at.Y + bar.ActualHeight();
        if (bottom <= 0) continue;  // slid away (Hide toolbar)
        std::vector<std::pair<double, double>> taken;  // x ranges with buttons
        auto take = [&](const mux::FrameworkElement& fe) {
            if (!fe || fe.Visibility() != mux::Visibility::Visible || fe.ActualWidth() <= 0) return;
            double x = fe.TransformToVisual(nullptr).TransformPoint({0, 0}).X;
            taken.push_back({x, x + fe.ActualWidth()});
        };
        for (auto name : {L"diatweaksArcWinLeft", L"diatweaksArcWinRight"})
            if (auto p = FindByName(bar, name).try_as<muxc::Panel>())
                for (auto const& c : p.Children()) take(c.try_as<mux::FrameworkElement>());
        take(b.pill.get());
        for (auto& [w, tr] : b.moved) take(w.get());
        std::sort(taken.begin(), taken.end());
        double x = at.X, end = at.X + bar.ActualWidth();
        auto add = [&](double l, double r) {
            if (r - l < 2) return;
            out.push_back({(int)std::ceil(l * sc), (int)std::floor((std::max)(0.0, top) * sc), (int)std::floor((r - l) * sc),
                           (int)std::floor((bottom - (std::max)(0.0, top)) * sc)});
        };
        for (auto& [l, r] : taken) {
            if (l > x) add(x, (std::min)(l, end));
            x = (std::max)(x, r);
        }
        if (x < end) add(x, end);
    }
    return out;
}

static std::vector<winrt::Windows::Graphics::RectInt32> ArcHeaderButtons(const mux::XamlRoot& root);

static void UpdateArcWinCaption(CaptionState& c, const mux::XamlRoot& root) {
    if (!c.src) return;
    using R = winrt::Windows::Graphics::RectInt32;
    auto same = [](const std::vector<R>& a, const std::vector<R>& b) {
        if (a.size() != b.size()) return false;
        for (size_t i = 0; i < a.size(); i++)
            if (a[i].X != b[i].X || a[i].Y != b[i].Y || a[i].Width != b[i].Width || a[i].Height != b[i].Height) return false;
        return true;
    };
    auto curView = c.src.GetRegionRects(mui::NonClientRegionKind::Caption);
    std::vector<R> cur(curView.begin(), curView.end());
    auto mine = ToolbarDragRects(root);
    if (mine.empty()) {
        if (c.arcOn) {  // off (or the toolbar slid away): Dia's own areas back
            if (same(cur, c.arcApplied)) {
                c.self = true;
                c.src.SetRegionRects(mui::NonClientRegionKind::Caption, c.arcDia);
                c.self = false;
            }
            c.arcOn = false;
        }
        return;
    }
    if (!c.arcOn || !same(cur, c.arcApplied)) c.arcDia = cur;  // Dia set new ones (or first time)
    std::vector<R> want = c.arcDia;
    // Dia's saved caption regions can describe an earlier toolbar layout. In particular, switching
    // from Centered back to Dia's toolbar can leave them over the restored controls until a tab change.
    // Keep those native regions everywhere else, but give the current controls their pointer input.
    for (auto cut : ArcHeaderButtons(root)) {
        std::vector<R> pieces;
        for (auto rect : want) {
            int left = (std::max)(rect.X, cut.X), right = (std::min)(rect.X + rect.Width, cut.X + cut.Width);
            int top = (std::max)(rect.Y, cut.Y), bottom = (std::min)(rect.Y + rect.Height, cut.Y + cut.Height);
            if (left >= right || top >= bottom) { pieces.push_back(rect); continue; }
            if (rect.Y < top) pieces.push_back({rect.X, rect.Y, rect.Width, top - rect.Y});
            if (bottom < rect.Y + rect.Height) pieces.push_back({rect.X, bottom, rect.Width, rect.Y + rect.Height - bottom});
            if (rect.X < left) pieces.push_back({rect.X, top, left - rect.X, bottom - top});
            if (right < rect.X + rect.Width) pieces.push_back({right, top, rect.X + rect.Width - right, bottom - top});
        }
        want = std::move(pieces);
    }
    want.insert(want.end(), mine.begin(), mine.end());
    if (c.arcOn && same(want, cur)) return;
    c.self = true;
    c.src.SetRegionRects(mui::NonClientRegionKind::Caption, want);
    c.self = false;
    c.arcApplied = want;
    c.arcOn = true;
}

static bool SameRects(const std::vector<winrt::Windows::Graphics::RectInt32>& a,
                      const std::vector<winrt::Windows::Graphics::RectInt32>& b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); i++)
        if (a[i].X != b[i].X || a[i].Y != b[i].Y || a[i].Width != b[i].Width || a[i].Height != b[i].Height) return false;
    return true;
}

// The Arc URL bar's header row in window pixels: the Dia logo, our sidebar / back / forward / reload
// buttons, the space name while it's there and Dia's ⌄.
static std::vector<winrt::Windows::Graphics::RectInt32> ArcHeaderButtons(const mux::XamlRoot& root) {
    std::vector<winrt::Windows::Graphics::RectInt32> out;
    if (!root) return out;
    double sc = root.RasterizationScale();
    auto take = [&](const mux::FrameworkElement& fe) {
        if (!fe || fe.Visibility() != mux::Visibility::Visible || fe.ActualWidth() <= 0 || fe.ActualHeight() <= 0) return;
        if (fe.try_as<muxc::TextBlock>()) return;  // (the profile emoji: nothing to click)
        auto at = fe.TransformToVisual(nullptr).TransformPoint({0, 0});
        int left = (std::max)(0, (int)std::floor(at.X * sc));
        int top = (std::max)(0, (int)std::floor(at.Y * sc));
        int right = (int)std::ceil((at.X + fe.ActualWidth()) * sc);
        int bottom = (int)std::ceil((at.Y + fe.ActualHeight()) * sc);
        if (right > left && bottom > top) out.push_back({left, top, right - left, bottom - top});
    };
    for (auto& st : t_titleBars)
        if (st.chrome && st.chrome.XamlRoot() == root)
            for (auto& [button, index] : st.chromeButtons) take(button);
    auto regular = RegularToolbarClickRects(root);
    out.insert(out.end(), regular.begin(), regular.end());
    if (ArcWindowsOn())
        for (auto& [h, b] : t_arcWin) {
            auto bar = b.toolbar.get();
            if (!bar || !bar.IsLoaded() || bar.XamlRoot() != root || !ShownOnScreen(bar)) continue;
            // Dia's native title-bar regions still describe the buttons' old positions.
            take(b.pill.get());
            for (auto& [w, transform] : b.moved) take(w.get());
            for (auto name : {L"diatweaksArcWinLeft", L"diatweaksArcWinRight"})
                if (auto panel = FindByName(bar, name).try_as<muxc::Panel>())
                    for (auto const& child : panel.Children()) take(child.try_as<mux::FrameworkElement>());
        }
    // The native sidebar header buttons (logo, tab search chevron, space switcher) also need passthrough
    // with the regular and Centered toolbars, or Dia's caption drag region swallows clicks on them.
    if (auto header = FindInRoot(L"WindowDragHeader", root); header && header.IsLoaded() && ShownOnScreen(header)) {
        for (auto name : {L"AppMenuButton", L"OverflowButton", L"SpaceSwitcherButton"})
            if (auto btn = FindByName(header, name); btn && btn.IsLoaded() && ShownOnScreen(btn)) take(btn);
    }
    if (!ArcSidebarOn()) return out;
    for (auto& [h, st] : t_arc) {
        auto header = st.header.get();
        if (!header || header.XamlRoot() != root || !ShownOnScreen(header)) continue;
        for (auto const& child : header.Children()) {
            auto fe = child.try_as<mux::FrameworkElement>();
            if (!fe) continue;
            if (auto panel = fe.try_as<muxc::Panel>(); panel && std::wstring_view(fe.Name()).starts_with(L"diatweaksArc"))
                for (auto const& c : panel.Children()) take(c.try_as<mux::FrameworkElement>());
            else take(fe);
        }
    }
    return out;
}

// The window's top 32 px are its title bar, which drags the window, except where Dia marks areas as
// passthrough (its buttons). Dia leaves out the sidebar header's buttons, so the top halves of the Dia logo
// (and, with the Arc URL bar, of the sidebar / back / forward / reload buttons put there) took no clicks.
// With the Arc URL bar the header's buttons are added; the gaps between them still drag.
static void UpdateArcHeaderPassthrough(CaptionState& c, const mux::XamlRoot& root) {
    if (!c.src) return;
    using R = winrt::Windows::Graphics::RectInt32;
    const auto kind = mui::NonClientRegionKind::Passthrough;
    auto set = [&](const std::vector<R>& rects) {
        c.self = true;
        if (rects.empty()) c.src.ClearRegionRects(kind);
        else c.src.SetRegionRects(kind, rects);
        c.self = false;
    };
    auto buttons = ArcHeaderButtons(root);
    auto curView = c.src.GetRegionRects(kind);
    std::vector<R> cur(curView.begin(), curView.end());
    if (buttons.empty()) {
        if (c.passOn) {
            if (SameRects(cur, c.passApplied)) set(c.passDia);
            c.passOn = false;
        }
        return;
    }
    if (!c.passOn || !SameRects(cur, c.passApplied)) c.passDia = cur;  // Dia set new ones (or first time)
    std::vector<R> want = c.passDia;
    // Native passthrough can still cover the whole old address field. Its empty ends now drag;
    // remove those pieces before adding the actual text and button click areas.
    for (auto cut : ToolbarDragRects(root)) {
        std::vector<R> pieces;
        for (auto rect : want) {
            int left = (std::max)(rect.X, cut.X), right = (std::min)(rect.X + rect.Width, cut.X + cut.Width);
            int top = (std::max)(rect.Y, cut.Y), bottom = (std::min)(rect.Y + rect.Height, cut.Y + cut.Height);
            if (left >= right || top >= bottom) { pieces.push_back(rect); continue; }
            if (rect.Y < top) pieces.push_back({rect.X, rect.Y, rect.Width, top - rect.Y});
            if (bottom < rect.Y + rect.Height) pieces.push_back({rect.X, bottom, rect.Width, rect.Y + rect.Height - bottom});
            if (rect.X < left) pieces.push_back({rect.X, top, left - rect.X, bottom - top});
            if (right < rect.X + rect.Width) pieces.push_back({right, top, rect.X + rect.Width - right, bottom - top});
        }
        want = std::move(pieces);
    }
    want.insert(want.end(), buttons.begin(), buttons.end());
    if (c.passOn && SameRects(want, cur)) return;
    set(want);
    c.passApplied = want;
    c.passOn = true;
}

// While a window's toolbar is hidden, its old drag areas over the page are trimmed away.
void UpdateCaptionTrim() {
    for (auto& [h, c] : t_caption) {
        auto grid = c.grid.get();
        if (!grid || !c.src) continue;
        auto root = grid.XamlRoot();
        if (!root) continue;
        bool hiddenBar = false;
        double left = 0;
        for (auto& [bh, a] : t_bars) {
            auto g = a.group.get();
            if (!g || !a.managed || g.XamlRoot() != root) continue;
            hiddenBar = a.to < -a.lift - 0.5;
            left = g.TransformToVisual(nullptr).TransformPoint({0, 0}).X * root.RasterizationScale();
        }
        HWND top = TopWindowFor(root);
        if (hiddenBar && !ArcWindowsOn()) UpdateArcWinCaption(c, root);
        if (hiddenBar) {
            int pl = (int)left;
            if (pl != c.pageLeft) {
                c.pageLeft = pl, UntrimCaption(c);  // sidebar resized: start from Dia's again
                if (top) TrimSink(top, false, pl);
            }
            TrimCaption(c);
        } else
            UntrimCaption(c);
        if (top) TrimSink(top, hiddenBar, c.pageLeft);
        if (!hiddenBar || ArcWindowsOn()) UpdateArcWinCaption(c, root);  // (the sidebar header's drag areas too)
        UpdateArcHeaderPassthrough(c, root);
    }
}

// Window buttons follow the toolbar: they fade out as it slides away and back in as it comes back.
void UpdateCaptionsForToolbar() {
    UpdateCaptionButtons([](const mux::FrameworkElement& grid) {
        auto root = grid.XamlRoot();
        for (auto& [h, a] : t_bars) {
            auto g = a.group.get();
            if (!g || !a.managed || g.XamlRoot() != root) continue;
            return a.to < -a.lift - 0.5;  // heading to (or at) hidden
        }
        return false;
    }, [](const mux::FrameworkElement& grid) {
        auto root = grid.XamlRoot();
        for (auto& [h, a] : t_bars) {
            auto g = a.group.get();
            if (!g || !a.managed || g.XamlRoot() != root) continue;
            if (a.animating) return std::numeric_limits<double>::quiet_NaN();  // layout may lag a frame
            return a.offset + a.lift;  // the group's margin carries it (from where it rests out)
        }
        return 0.0;
    });
    UpdateCaptionTrim();
}
