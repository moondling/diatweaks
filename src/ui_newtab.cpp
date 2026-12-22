// ui_newtab.cpp - the command bar (placement, popovers), the New Tab page, Floating New Tab and opening a
// New Tab when the last tab closes.

#include "ui_common.h"

// The address editor opens in one of Dia's popovers (PopoverLayoutRoot on a placement canvas), which
// Dia stretches across the page under the old toolbar spot. In Arc mode it becomes Arc's command bar:
// anchored over the sidebar pill and capped in width. Re-applied the moment Dia positions it.
static const double kCommandBarWidth = 600;
static thread_local std::vector<winrt::weak_ref<mux::FrameworkElement>> t_popoverHooked;

static mux::FrameworkElement ArcPill(const mux::XamlRoot& root) {
    for (auto& [h, st] : t_arc) {
        if (auto url = st.url.get().try_as<mux::FrameworkElement>(); url && st.address.get() && url.XamlRoot() == root)
            return url;
        for (auto& m : st.moved)
            if (auto el = m.el.get().try_as<mux::FrameworkElement>(); el && el.Name() == L"AssistantBarHost" && el.XamlRoot() == root)
                return el;
    }
    return nullptr;
}

// Dia's popovers live in a layer that the floating sidebar (sidebar closed, shown by hovering the left
// edge) is drawn above, so the command bar would open underneath it. Lift that layer above its siblings.
static thread_local std::vector<std::pair<winrt::weak_ref<mux::UIElement>, int>> t_raised;

static void RaisePopoverLayer(const mux::FrameworkElement& layout) {
    mux::DependencyObject d = layout;
    while (d) {
        auto fe = d.try_as<mux::FrameworkElement>();
        if (fe && fe.Name() == L"DynamicPopoverRoot") break;
        d = muxm::VisualTreeHelper::GetParent(d);
    }
    if (!d) return;
    auto layer = muxm::VisualTreeHelper::GetParent(d).try_as<mux::UIElement>();
    auto panel = layer ? muxm::VisualTreeHelper::GetParent(layer).try_as<muxc::Panel>() : nullptr;
    if (!panel) return;
    int top = 0;
    for (auto const& c : panel.Children())
        if (c != layer) top = (std::max)(top, muxc::Canvas::GetZIndex(c));
    int z = muxc::Canvas::GetZIndex(layer);
    if (z > top) return;
    bool known = false;
    for (auto& [w, orig] : t_raised)
        if (w.get() == layer) known = true;
    if (!known) t_raised.push_back({winrt::make_weak(layer), z});
    muxc::Canvas::SetZIndex(layer, top + 1);
}

static const double kCenteredWidth = 760;

// The sidebar is docked (open, beside the page) rather than closed or only floating out on hover.
static bool SidebarDocked(const mux::XamlRoot& root) {
    for (auto h : FindNodes(L"SidebarBorder")) {
        auto sb = Obj<mux::FrameworkElement>(h);
        if (!sb || sb.XamlRoot() != root) continue;
        if (!ShownOnScreen(sb) || sb.ActualWidth() < 1) return false;  // closed
        // Floating out over the page, Dia shows the sidebar in a popup of its own, outside the window's
        // tree (and drawn above all of it).
        auto top = [](mux::DependencyObject d) {
            while (auto p = muxm::VisualTreeHelper::GetParent(d)) d = p;
            return d;
        };
        if (auto content = root.Content(); content && top(sb) != top(content)) return false;
        auto host = muxm::VisualTreeHelper::GetParent(sb);
        auto floating = host ? FindVisual(host, [](const mux::DependencyObject& d) {
            auto fe = d.try_as<mux::FrameworkElement>();
            return fe && fe.Name() == L"SidebarFloatingSurface";
        }).try_as<mux::UIElement>() : nullptr;
        return !(floating && floating.Visibility() == mux::Visibility::Visible);
    }
    return true;
}

// Puts a bar we sized back to Dia's own layout (Dia positions it itself each time it opens).
static void UnplaceCommandBar(const mux::FrameworkElement& layout, const mux::FrameworkElement& bar) {
    if (layout.MaxWidth() > kCenteredWidth) return;  // not ours
    for (mux::DependencyObject d = bar; d && d != layout; d = muxm::VisualTreeHelper::GetParent(d))
        if (auto fe = d.try_as<mux::FrameworkElement>()) fe.MaxWidth(std::numeric_limits<double>::infinity());
    layout.MaxWidth(std::numeric_limits<double>::infinity());
}

// With the sidebar floating, Dia shows it in a windowed popup (its own window over Dia's), which nothing
// in Dia's window can be drawn above. While the command bar is open over it, the bar's card is lent to a
// popup of ours, opened after the sidebar's so it sits on top; it goes back when the bar closes.
struct LiftedBar {
    winrt::weak_ref<mux::FrameworkElement> layout;
    winrt::weak_ref<muxc::Panel> from;  // Dia's placement canvas
    uint32_t index = 0;
    muxc::Primitives::Popup popup{nullptr};
};
static thread_local LiftedBar t_lift;

static bool SidebarInPopup(const mux::XamlRoot& root) {
    try {
        for (auto const& p : muxm::VisualTreeHelper::GetOpenPopupsForXamlRoot(root)) {
            if (p == t_lift.popup) continue;
            if (auto ch = p.Child(); ch && FindVisual(ch, [](const mux::DependencyObject& d) {
                    auto fe = d.try_as<mux::FrameworkElement>();
                    return fe && fe.Name() == L"SidebarBorder";
                }))
                return true;
        }
    } catch (...) {
    }
    return false;
}

static void UnliftCommandBar() {
    if (!t_lift.popup) return;
    auto popup = t_lift.popup;
    auto layout = t_lift.layout.get();
    auto from = t_lift.from.get();
    uint32_t index = t_lift.index;
    t_lift = {};
    popup.Child(nullptr);
    popup.IsOpen(false);
    if (layout) {
        layout.ClearValue(mux::FrameworkElement::WidthProperty());
        layout.ClearValue(mux::FrameworkElement::MinHeightProperty());
        if (from && from.IsLoaded()) {
            from.Children().InsertAt((std::min)(index, from.Children().Size()), layout);
            return Log("arc: command bar back in Dia's popover layer");
        }
    }
    Log("arc: command bar closed over the floating sidebar");
}

static void PlaceCommandBar(const mux::FrameworkElement& layout);
static void LiftCommandBar(const mux::FrameworkElement& layout, double x, double y) {
    if (t_lift.popup && t_lift.layout.get() != layout) UnliftCommandBar();
    // Dia sizes the card from its own placement canvas, which doesn't run out here (it keeps the size the
    // card had when it opened): same width as over the docked sidebar, and as tall as its content.
    if (layout.Width() != kCommandBarWidth) layout.Width(kCommandBarWidth);
    auto content = FindByName(layout, L"CommandBarContainerRoot");
    if (content && content.ActualHeight() > 0 && std::abs(layout.MinHeight() - content.ActualHeight()) > 0.5)
        layout.MinHeight(content.ActualHeight());  // (wins over the Height Dia keeps setting)
    if (!t_lift.popup) {
        auto from = muxm::VisualTreeHelper::GetParent(layout).try_as<muxc::Panel>();
        uint32_t i;
        if (!from || !from.Children().IndexOf(layout, i)) return;
        auto root = layout.XamlRoot();
        from.Children().RemoveAt(i);
        muxc::Primitives::Popup popup;
        popup.XamlRoot(root);
        popup.ShouldConstrainToRootBounds(false);
        popup.Child(layout);
        t_lift.layout = winrt::make_weak(layout);
        t_lift.from = winrt::make_weak(from);
        t_lift.index = i;
        t_lift.popup = popup;
        popup.HorizontalOffset(x);
        popup.VerticalOffset(y);
        popup.IsOpen(true);
        // Taking the card out of the window dropped keyboard focus: give it back to the bar's box.
        if (auto box = FindVisual(layout, [](const mux::DependencyObject& d) {
                auto fe = d.try_as<mux::FrameworkElement>();
                return fe && fe.Name() == L"QueryTextBox";
            }).try_as<muxc::Control>())
            box.Focus(mux::FocusState::Programmatic);
        // Dia removes its popover when the bar closes: hand the card back then.
        from.Unloaded([](wf::IInspectable const& sender, auto&&) {
            if (t_lift.popup && t_lift.from.get() == sender.try_as<muxc::Panel>()) UnliftCommandBar();
        });
        // Suggestions appear as you type: keep the card as tall as its content.
        if (content)
            content.SizeChanged([weak = winrt::make_weak(layout)](auto&&, auto&&) {
                if (auto l = weak.get(); l && t_lift.popup && t_lift.layout.get() == l) PlaceCommandBar(l);
            });
        Log("arc: command bar lifted above the floating sidebar");
        return;
    }
    if (std::abs(t_lift.popup.HorizontalOffset() - x) > 0.5) t_lift.popup.HorizontalOffset(x);
    if (std::abs(t_lift.popup.VerticalOffset() - y) > 0.5) t_lift.popup.VerticalOffset(y);
}

// Every pass: let go of the card once Dia removed its popover, or give it back if the sidebar docked.
void CheckLiftedBar() {
    if (!t_lift.popup) return;
    auto layout = t_lift.layout.get();
    auto from = t_lift.from.get();
    if (!layout || !from || !from.IsLoaded() || !ArcSidebarOn()) return UnliftCommandBar();
    // Open, but the sidebar is no longer floating: back to Dia's layer, placed for the docked sidebar.
    if (layout.Visibility() == mux::Visibility::Visible && !SidebarInPopup(layout.XamlRoot())) UnliftCommandBar();
}

// Toolbar in the title bar: Dia places its address box from where the toolbar sits in the page's pane,
// but the toolbar now lives in our row above it. With a side panel open the pane is narrower, so the box
// opened off to one side. Center it under the address field it belongs to instead (Dia's top is kept).
static void AnchorToTitleBar(const mux::FrameworkElement& layout) {
    if (!TitleBarMoveOn() || ArcWindowsOn()) return;  // (Centered opens its box over the window: PlaceCommandBar)
    auto canvas = muxm::VisualTreeHelper::GetParent(layout).try_as<mux::UIElement>();
    // A box that just opened isn't measured yet: Dia gives it its width up front, so use that.
    double width = layout.Width();
    if (std::isnan(width) || width < 1) width = layout.ActualWidth();
    if (width < 1) width = layout.DesiredSize().Width;
    if (!canvas || width < 1) return;
    for (auto h : FindNodes(L"AssistantBarHost")) {
        auto host = Obj<mux::FrameworkElement>(h);
        if (!host || host.XamlRoot() != layout.XamlRoot() || !ShownOnScreen(host) || host.ActualWidth() < 1) continue;
        bool inTitleBar = false;
        for (mux::DependencyObject d = host; d && !inTitleBar; d = muxm::VisualTreeHelper::GetParent(d))
            if (auto fe = d.try_as<mux::FrameworkElement>()) inTitleBar = fe.Name() == L"diatweaksTitleBar";
        if (!inTitleBar) continue;
        auto at = host.TransformToVisual(canvas).TransformPoint({0, 0});
        double left = at.X + host.ActualWidth() / 2 - width / 2;
        if (auto cfe = canvas.try_as<mux::FrameworkElement>(); cfe && cfe.ActualWidth() > width)
            left = (std::clamp)(left, 0.0, cfe.ActualWidth() - width);  // stays inside the window
        if (std::abs(muxc::Canvas::GetLeft(layout) - left) > 0.5) muxc::Canvas::SetLeft(layout, left);
        return;
    }
}

// Toolbar in the title bar (sidebar colors). Dia themes its popovers after the toolbar they open from, which
// follows the site (a light site gave a light site menu): they take the sidebar's theme instead, as the
// toolbar does.
struct PopoverTheme {
    winrt::weak_ref<mux::FrameworkElement> layout;
    mux::ElementTheme dia = mux::ElementTheme::Default;
};
static thread_local std::map<void*, PopoverTheme> t_popoverThemes;

static void ThemePopover(const mux::FrameworkElement& layout) {
    void* id = winrt::get_abi(layout);
    auto it = t_popoverThemes.find(id);
    if (it != t_popoverThemes.end() && it->second.layout.get() != layout) t_popoverThemes.erase(it), it = t_popoverThemes.end();
    if (!TitleBarOn()) {
        if (it != t_popoverThemes.end()) {
            layout.RequestedTheme(it->second.dia);
            t_popoverThemes.erase(it);
        }
        return;
    }
    if (layout.Visibility() != mux::Visibility::Visible) return;  // themed when it next shows
    // The sidebar's theme, looked up again at most every half second (this runs as the popover moves).
    static thread_local void* cachedRoot = nullptr;
    static thread_local double cachedAt = -1e9;
    static thread_local mux::ElementTheme cached = mux::ElementTheme::Default;
    auto root = layout.XamlRoot();
    if (!root) return;
    if (cachedRoot != winrt::get_abi(root) || NowMs() - cachedAt > 500) {
        auto sidebar = FindInRoot(L"SidebarBorder", root);
        if (!sidebar) return;
        cached = sidebar.ActualTheme();
        cachedRoot = winrt::get_abi(root);
        cachedAt = NowMs();
    }
    auto want = cached;
    if (it == t_popoverThemes.end()) {
        // Popovers Dia has since destroyed are let go first, so the map holds only live ones.
        for (auto d = t_popoverThemes.begin(); d != t_popoverThemes.end();)
            d = d->second.layout.get() ? std::next(d) : t_popoverThemes.erase(d);
        it = t_popoverThemes.emplace(id, PopoverTheme{winrt::make_weak(layout), layout.RequestedTheme()}).first;
    }
    if (layout.RequestedTheme() != want) layout.RequestedTheme(want);
}

void UnthemePopovers() {
    for (auto& [id, t] : t_popoverThemes)
        if (auto l = t.layout.get()) l.RequestedTheme(t.dia);
    t_popoverThemes.clear();
}

static mux::FrameworkElement FindCommandBarInLayout(const mux::FrameworkElement& layout);
static mux::FrameworkElement CommandBarIn(const mux::FrameworkElement& layout);
static void OnCommandBarPopoverVisibility(const mux::FrameworkElement& layout);
static void HookFloatingCommandBar(const mux::FrameworkElement& layout, const mux::FrameworkElement& bar);

static void DressFloatingBar(const mux::FrameworkElement& bar, bool on);
static void PlaceCommandBar(const mux::FrameworkElement& layout) {
    ThemePopover(layout);
    OnCommandBarPopoverVisibility(layout);
    bool lifted = t_lift.popup && t_lift.layout.get() == layout;
    if (layout.Visibility() != mux::Visibility::Visible) {
        if (auto closed = FindCommandBarInLayout(layout)) DressFloatingBar(closed, false);
        return;
    }
    auto bar = FindCommandBarInLayout(layout);
    if (!bar) return;  // some other popover (site menu, tab list, ...): leave it alone
    HookFloatingCommandBar(layout, bar);
    bool floating = InNewTabMode() || ArcWindowsOn();
    if (!floating) DressFloatingBar(bar, false);
    bool arc = ArcSidebarOn();
    if (!floating && !arc) {
        if (lifted) UnliftCommandBar();
        UnplaceCommandBar(layout, bar);
        return AnchorToTitleBar(layout);
    }
    auto pill = ArcPill(layout.XamlRoot());
    // Arc mode with the sidebar floating out over the page: anchored over the pill, above the sidebar.
    bool overFloating = !floating && pill && SidebarInPopup(layout.XamlRoot());
    if (overFloating) {
        double width = kCommandBarWidth;
        for (mux::DependencyObject d = bar; d && d != layout; d = muxm::VisualTreeHelper::GetParent(d))
            if (auto fe = d.try_as<mux::FrameworkElement>()) {
                if (fe.MaxWidth() != width) fe.MaxWidth(width);
                if (!std::isnan(fe.Width()) && fe.Width() > width) fe.Width(width);
            }
        if (layout.MaxWidth() != width) layout.MaxWidth(width);
        layout.HorizontalAlignment(mux::HorizontalAlignment::Left);
        auto at = pill.TransformToVisual(nullptr).TransformPoint({0, 0});
        LiftCommandBar(layout, at.X - 4, at.Y - 6);
        return;
    }
    if (lifted) UnliftCommandBar();
    auto canvas = muxm::VisualTreeHelper::GetParent(layout).try_as<mux::UIElement>();
    if (!canvas || (!floating && !pill)) return;
    RaisePopoverLayer(layout);
    // Ctrl+T bar, or Arc mode with the sidebar closed: a large bar centered over the page, like Dia's New
    // Tab box. Arc mode with the sidebar docked: anchored over the pill.
    bool docked = !floating && SidebarDocked(layout.XamlRoot());
    auto cfe = canvas.as<mux::FrameworkElement>();
    double width, left, top;
    if (docked) {
        auto at = pill.TransformToVisual(canvas).TransformPoint({0, 0});
        width = kCommandBarWidth;
        left = at.X - 4;
        top = at.Y - 6;
    } else {
        // Centered over the page: right of the sidebar when it is docked, else the whole window.
        double areaL = 0;
        if (SidebarDocked(layout.XamlRoot()))
            if (auto sb = FindInRoot(L"SidebarBorder", layout.XamlRoot()))
                try {
                    areaL = (std::max)(0.0, (double)sb.TransformToVisual(canvas).TransformPoint({0, 0}).X + sb.ActualWidth());
                } catch (...) {
                }
        double areaW = cfe.ActualWidth() - areaL;
        width = (std::min)(kCenteredWidth, areaW - 64);
        left = areaL + (areaW - width) / 2;
        // As in Arc (measured from its UI tree): the search box ~40% down the window, suggestions growing
        // below it, so the open bar sits around the middle and its box doesn't move as you type. Moved up
        // only as far as needed to keep the whole bar on screen.
        double h = cfe.ActualHeight();
        double cardH = bar.ActualHeight();
        top = h * 0.4 - 28;  // (the box's middle at 40%)
        if (cardH > 0 && top + cardH > h - 24) top = h - 24 - cardH;
        top = (std::max)(48.0, top);
    }
    if (std::abs(muxc::Canvas::GetLeft(layout) - left) > 0.5) muxc::Canvas::SetLeft(layout, left);
    if (std::abs(muxc::Canvas::GetTop(layout) - top) > 0.5) muxc::Canvas::SetTop(layout, top);
    for (mux::DependencyObject d = bar; d && d != layout; d = muxm::VisualTreeHelper::GetParent(d))
        if (auto fe = d.try_as<mux::FrameworkElement>()) {
            if (fe.MaxWidth() != width) fe.MaxWidth(width);
            if (!std::isnan(fe.Width()) && fe.Width() > width) fe.Width(width);
        }
    if (layout.MaxWidth() != width) layout.MaxWidth(width);
    layout.HorizontalAlignment(mux::HorizontalAlignment::Left);
    DressFloatingBar(bar, floating);
}

// place: also place every popover now (else only newly found ones are hooked and placed; after that they're
// placed when Dia moves, sizes, shows or hides them).
void HookCommandBarPopovers(bool place) {
    static thread_local unsigned long long t_lastPopoverRev = 0;
    unsigned long long rev = Engine_TreeRevision();
    if (!place && rev == t_lastPopoverRev) return;
    t_lastPopoverRev = rev;
    for (auto h : FindNodes(L"PopoverLayoutRoot")) {
        auto layout = Obj<mux::FrameworkElement>(h);
        if (!layout) continue;
        bool fresh = FirstSeen(t_popoverHooked, layout);
        if (fresh) {
            auto weak = winrt::make_weak(layout);
            auto again = [weak](auto&&...) {
                try {
                    if (auto l = weak.get()) PlaceCommandBar(l);
                } catch (...) {
                }
            };
            layout.RegisterPropertyChangedCallback(muxc::Canvas::LeftProperty(), again);
            layout.RegisterPropertyChangedCallback(muxc::Canvas::TopProperty(), again);
            layout.RegisterPropertyChangedCallback(mux::UIElement::VisibilityProperty(), again);
            layout.SizeChanged(again);
        }
        if (place || fresh) PlaceCommandBar(layout);
    }
}

void ResetCommandBars() {
    UnliftCommandBar();
    for (auto& [w, orig] : t_raised)
        if (auto l = w.get()) muxc::Canvas::SetZIndex(l, orig);
    t_raised.clear();
    for (auto h : FindNodes(L"CommandBarContainerRoot")) {
        auto bar = Obj<mux::FrameworkElement>(h);
        for (mux::DependencyObject d = bar; d; d = muxm::VisualTreeHelper::GetParent(d)) {
            auto fe = d.try_as<mux::FrameworkElement>();
            if (!fe) continue;
            if (fe.MaxWidth() <= kCenteredWidth) fe.MaxWidth(std::numeric_limits<double>::infinity());
            if (fe.Name() == L"PopoverLayoutRoot") break;
        }
    }
}

// ---------------------------------------------------------------- Arc: New Tab page = the command bar
// In Arc mode Dia's New Tab page (Ctrl+T) shows only its box, sized and placed exactly like the centered
// Ctrl+L command bar; the logo effect, cards and promo text are hidden (they're also what made it lag).
// The box is Dia's own, so typing and one Enter open the URL right in that new tab.

struct StartPageState {
    winrt::weak_ref<mux::FrameworkElement> box;
    mux::Thickness margin{};
    mux::VerticalAlignment valign{};
    double width = 0, maxWidth = 0;
    std::vector<std::pair<winrt::weak_ref<mux::UIElement>, mux::Visibility>> hidden;
};
static thread_local std::vector<StartPageState> t_start;

static void RestoreStartPages() {
    for (auto& st : t_start) {
        if (auto b = st.box.get()) {
            b.Margin(st.margin);
            b.VerticalAlignment(st.valign);
            b.Width(st.width);
            b.MaxWidth(st.maxWidth);
        }
        for (auto& [w, v] : st.hidden)
            if (auto e = w.get()) e.Visibility(v);
    }
    t_start.clear();
}

void StyleStartPages() {
    // Dia's New Tab page is left exactly as Dia draws it (restyling it broke it); this only undoes any
    // earlier restyle.
    if (true) {
        RestoreStartPages();
        return;
    }
    for (auto vh : FindNodes(L"VariantHost")) {
        auto host = Obj<mux::FrameworkElement>(vh);
        if (!host || !ShownOnScreen(host)) continue;
        auto box = FindByName(host, L"CommandBarContainerRoot");
        if (!box) continue;
        auto page = muxm::VisualTreeHelper::GetParent(box).try_as<muxc::Panel>();
        if (!page) continue;
        StartPageState* st = nullptr;
        for (auto& x : t_start)
            if (x.box.get() == box) st = &x;
        if (!st) {
            StartPageState n;
            n.box = winrt::make_weak(box);
            n.margin = box.Margin();
            n.valign = box.VerticalAlignment();
            n.width = box.Width();
            n.maxWidth = box.MaxWidth();
            t_start.push_back(n);
            st = &t_start.back();
        }
        // Everything on the page except the box goes.
        for (auto const& c : page.Children()) {
            if (c == box || c.Visibility() != mux::Visibility::Visible) continue;
            st->hidden.push_back({winrt::make_weak(c), c.Visibility()});
            c.Visibility(mux::Visibility::Collapsed);
        }
        // Same size and spot as the centered Ctrl+L command bar.
        auto root = host.XamlRoot();
        if (!root) continue;  // (a window being made or closed: calling through null would crash)
        double winW = root.Size().Width, winH = root.Size().Height;
        double width = (std::min)(kCenteredWidth, winW - 64);
        double pageTop = page.TransformToVisual(nullptr).TransformPoint({0, 0}).Y;
        double top = (std::max)(48.0, winH * 0.2) - pageTop;
        if (box.VerticalAlignment() != mux::VerticalAlignment::Top) box.VerticalAlignment(mux::VerticalAlignment::Top);
        if (box.Width() != width) box.Width(width), box.MaxWidth(width);
        auto m = box.Margin();
        if (std::abs(m.Top - top) > 0.5 || m.Bottom != 0) box.Margin({m.Left, top, m.Right, 0});
    }
    t_start.erase(std::remove_if(t_start.begin(), t_start.end(), [](const StartPageState& x) { return !x.box.get(); }),
                  t_start.end());
}

// ---------------------------------------------------------------- Still New Tab background
// Dia's New Tab page draws its moving background glow/effect in the page's first layer, an empty
// ContentControl under the logo and the bar (the effect is a composition visual inside it). That layer is
// collapsed; the page's own background color, the logo and the bar stay.
struct HiddenLayer {
    winrt::weak_ref<mux::UIElement> el;
    mux::Visibility vis;
};
static thread_local std::vector<HiddenLayer> t_newTabEffects;
static thread_local bool t_newTabEffectPending = false;
static thread_local winrt::event_token t_newTabEffectToken{};

bool InPopover(mux::DependencyObject d) {
    for (; d; d = muxm::VisualTreeHelper::GetParent(d))
        if (auto a = d.try_as<mux::FrameworkElement>(); a && a.Name() == L"PopoverLayoutRoot") return true;
    return false;
}

void UpdateNewTabEffect() {
    if (!Engine_TweakOn(L"stillNewTab")) {
        for (auto& x : t_newTabEffects)
            if (auto e = x.el.get()) e.Visibility(x.vis);
        t_newTabEffects.clear();
        return;
    }
    t_newTabEffects.erase(std::remove_if(t_newTabEffects.begin(), t_newTabEffects.end(),
                                         [](const HiddenLayer& x) { return !x.el.get(); }),
                          t_newTabEffects.end());
    for (auto h : FindNodes(L"CommandBarContainerRoot")) {
        auto bar = Obj<mux::FrameworkElement>(h);
        if (!bar || InPopover(bar)) continue;
        auto page = muxm::VisualTreeHelper::GetParent(bar).try_as<muxc::Panel>();
        if (!page) continue;
        for (auto const& c : page.Children()) {
            if (c == bar) break;
            auto cc = c.try_as<muxc::ContentControl>();
            if (!cc) continue;  // (a backdrop Canvas isn't the moving background)
            bool known = std::any_of(t_newTabEffects.begin(), t_newTabEffects.end(),
                                     [&](const HiddenLayer& x) { return x.el.get() == c; });
            if (!known) {
                t_newTabEffects.push_back({winrt::make_weak(c), c.Visibility()});
                Log("still new tab: hid background layer %.0fx%.0f", cc.ActualWidth(), cc.ActualHeight());
            }
            if (c.Visibility() != mux::Visibility::Collapsed) c.Visibility(mux::Visibility::Collapsed);
            break;  // only the first layer
        }
    }
}

void ScheduleNewTabEffect() {
    if (t_newTabEffectPending || !Engine_TweakOn(L"stillNewTab")) return;
    t_newTabEffectPending = true;
    t_newTabEffectToken = muxm::CompositionTarget::Rendering([](auto&&, auto&&) {
        muxm::CompositionTarget::Rendering(t_newTabEffectToken);
        t_newTabEffectPending = false;
        try {
            UpdateNewTabEffect();
        } catch (...) {
        }
    });
}

// ---------------------------------------------------------------- Floating New Tab (Ctrl+T / + New tab overlay)
// Ctrl+T and sidebar "+ New tab" open Dia's native centered Ctrl+L overlay URL box over the current tab
// (never visiting the New Tab page), clear the pre-filled current URL, and on submit open the resolved URL
// or search query directly in a new foreground tab through Dia's own launch handler (the path external links
// take, see RedirectLaunchToSelf), never showing the New Tab page or its white flash.

bool FloatingNewTabOn() { return Engine_TweakOn(L"floatingNewTab") && !Engine_Disabled(); }

static std::atomic<bool> g_newTabMode{false};
static std::atomic<bool> g_newTabClearOnOpen{false};
static std::atomic<bool> g_newTabUserArrowed{false};
static std::atomic<bool> g_newTabLayoutVisible{false};
static std::atomic<double> g_newTabTriggeredAt{-1e9};
static thread_local winrt::weak_ref<mux::FrameworkElement> t_newTabLayout;
static thread_local std::vector<winrt::weak_ref<mux::FrameworkElement>> t_hookedCommandBars;

bool InNewTabMode() {
    if (!FloatingNewTabOn()) return false;
    if (!g_newTabMode.load()) return false;
    if (!g_newTabLayoutVisible.load() && NowMs() - g_newTabTriggeredAt.load() > 1500) {
        g_newTabMode = false;
        g_newTabClearOnOpen = false;
        g_newTabUserArrowed = false;
        return false;
    }
    return true;
}

static void ResetNewTabMode() {
    g_newTabMode = false;
    g_newTabClearOnOpen = false;
    g_newTabUserArrowed = false;
    g_newTabLayoutVisible = false;
    t_newTabLayout = nullptr;
}

static std::wstring ReadQueryText(const mux::FrameworkElement& box) {
    if (!box) return L"";
    if (auto tb = box.try_as<muxc::TextBox>()) return std::wstring(tb.Text());
    if (auto reb = box.try_as<muxc::RichEditBox>()) {
        winrt::hstring raw;
        reb.Document().GetText(winrt::Microsoft::UI::Text::TextGetOptions::None, raw);
        return std::wstring(raw);
    }
    return L"";
}

static bool QueryHasSelection(const mux::FrameworkElement& box) {
    if (!box) return false;
    if (auto tb = box.try_as<muxc::TextBox>()) return tb.SelectionLength() > 0;
    if (auto reb = box.try_as<muxc::RichEditBox>()) {
        auto sel = reb.Document().Selection();
        return sel.StartPosition() != sel.EndPosition();
    }
    return false;
}

static void ClearQueryText(const mux::FrameworkElement& box) {
    if (!box) return;
    if (auto tb = box.try_as<muxc::TextBox>()) {
        if (!tb.Text().empty()) tb.Text(L"");
    } else if (auto reb = box.try_as<muxc::RichEditBox>()) {
        winrt::hstring raw;
        reb.Document().GetText(winrt::Microsoft::UI::Text::TextGetOptions::None, raw);
        if (!newtab::Trim(std::wstring(raw)).empty())
            reb.Document().SetText(winrt::Microsoft::UI::Text::TextSetOptions::None, L"");
    }
}

static std::vector<std::wstring> DiaUserDataRoots() {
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
    return roots;
}

// Reads Dia's configured default search engine URL template from Preferences JSON (cached for 60s).
// Safe to call from a background worker thread (no UI-thread disk I/O).
static std::wstring DiaDefaultSearchTemplate() {
    static std::mutex mu;
    static std::wstring cached;
    static double cachedAt = -1e9;
    double now = NowMs();
    {
        std::lock_guard<std::mutex> lk(mu);
        if (now - cachedAt < 60000) return cached;
    }
    std::wstring found;
    try {
        namespace json = winrt::Windows::Data::Json;
        auto readJson = [](const std::wstring& path, json::JsonObject& out) -> bool {
            std::ifstream in(path, std::ios::binary);
            if (!in) return false;
            std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            return json::JsonObject::TryParse(winrt::to_hstring(text), out);
        };
        auto childObj = [](const json::JsonObject& o, const wchar_t* key) -> json::JsonObject {
            if (!o) return nullptr;
            auto v = o.TryLookup(key);
            return v && v.ValueType() == json::JsonValueType::Object ? v.GetObject() : nullptr;
        };
        for (const auto& root : DiaUserDataRoots()) {
            std::wstring profile = L"Default";
            json::JsonObject state{nullptr};
            if (readJson(root + L"\\Local State", state))
                if (auto p = childObj(state, L"profile"))
                    if (auto last = p.TryLookup(L"last_used"); last && last.ValueType() == json::JsonValueType::String &&
                                                              !last.GetString().empty())
                        profile = last.GetString();
            json::JsonObject prefs{nullptr};
            if (!readJson(root + L"\\" + profile + L"\\Preferences", prefs)) continue;
            if (auto dsp = childObj(prefs, L"default_search_provider_data"))
                if (auto tpl = childObj(dsp, L"template_url_data"))
                    if (auto u = tpl.TryLookup(L"url"); u && u.ValueType() == json::JsonValueType::String)
                        found = std::wstring(u.GetString());
            if (!found.empty()) break;
        }
    } catch (...) {
    }
    std::lock_guard<std::mutex> lk(mu);
    cached = found;
    cachedAt = now;
    return cached;
}

// Hands `url` to Dia's own launch handler the way a second `Dia.exe <url>` does (Windows App SDK AppInstance
// redirection, see newtab_url.h), but from inside Dia: no second Dia.exe to start (that takes ~0.5 s,
// loading Swift, ArcCore, crashpad and Sentry just to pass the URL on). This is Dia's path, so the
// new tab opens like an external link, without the white flash Chromium's ProcessSingleton
// (WM_COPYDATA) route brings. False when the request couldn't be queued: the caller starts Dia.exe.
static bool RedirectLaunchToSelf(const std::wstring& exePath, const std::wstring& url) {
    const std::wstring proc = newtab::WinAppSdkAppId(exePath) + L"_" + std::to_wstring(GetCurrentProcessId());
    struct Handle {
        HANDLE h = nullptr;
        ~Handle() { if (h) CloseHandle(h); }
    };
    struct View {
        void* p = nullptr;
        ~View() { if (p) UnmapViewOfFile(p); }
    };

    Handle queueMap{OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, (proc + L"_RedirectionQueue").c_str())};
    if (!queueMap.h) return Log("floating new tab: no AppInstance queue for %ls (%lu)", proc.c_str(), GetLastError()), false;
    View queue{MapViewOfFile(queueMap.h, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, 0)};
    if (!queue.p) return false;
    // SharedMemory keeps its data size first: a different queue layout means a WinAppSDK we don't know.
    if (*static_cast<size_t*>(queue.p) != newtab::kRedirectionQueueDataSize)
        return Log("floating new tab: unexpected AppInstance queue size %zu", *static_cast<size_t*>(queue.p)), false;
    Handle mutex{OpenMutexW(SYNCHRONIZE | MUTEX_MODIFY_STATE, FALSE, (proc + L"_Mutex").c_str())};
    Handle activated{OpenEventW(EVENT_MODIFY_STATE, FALSE, (proc + L"_ActivatedEvent").c_str())};
    if (!mutex.h || !activated.h) return Log("floating new tab: AppInstance mutex/event missing"), false;

    GUID id{};
    wchar_t idText[64] = {};
    if (FAILED(CoCreateGuid(&id)) || !StringFromGUID2(id, idText, (int)std::size(idText))) return false;
    const std::wstring requestName = proc + L"_RedirectionRequest_" + idText;
    const std::wstring uri = newtab::BuildLaunchRedirectUri(exePath, url);

    // RedirectionRequest: [size_t data size][bool "URI, not COM marshaled"][UTF-16 URI + NUL].
    const size_t dataSize = sizeof(bool) + (uri.size() + 1) * sizeof(wchar_t);
    auto request = std::make_unique<Handle>();
    request->h = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                    (DWORD)(sizeof(size_t) + dataSize), requestName.c_str());
    if (!request->h || GetLastError() == ERROR_ALREADY_EXISTS) return false;
    {
        View v{MapViewOfFile(request->h, FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, 0)};
        if (!v.p) return false;
        auto* bytes = static_cast<uint8_t*>(v.p);
        *reinterpret_cast<size_t*>(bytes) = dataSize;
        bytes[sizeof(size_t)] = 1;
        memcpy(bytes + sizeof(size_t) + 1, uri.c_str(), (uri.size() + 1) * sizeof(wchar_t));
    }
    // Dia sets this once it has read the request; the mapping must stay open until then.
    auto done = std::make_unique<Handle>();
    done->h = CreateEventW(nullptr, TRUE, FALSE, (requestName + L"_ActivatedEvent").c_str());
    if (!done->h) return false;

    DWORD w = WaitForSingleObject(mutex.h, 2000);
    if (w != WAIT_OBJECT_0 && w != WAIT_ABANDONED) return Log("floating new tab: AppInstance mutex busy"), false;
    bool queued = newtab::RedirectionQueueEnqueue(static_cast<uint8_t*>(queue.p) + sizeof(size_t), id);
    ReleaseMutex(mutex.h);
    if (!queued) return Log("floating new tab: AppInstance queue full or damaged"), false;
    SetEvent(activated.h);

    if (WaitForSingleObject(done->h, 10000) != WAIT_OBJECT_0) {
        // Queued but not read yet: keep the request alive (Dia may still read it) instead of starting a
        // second Dia.exe that would open the URL twice.
        Log("floating new tab: AppInstance request not read after 10 s");
        request.release();
        done.release();
    }
    return true;
}

// Opens a typed URL or search query directly in a new foreground tab without visiting the New Tab page.
static void OpenInNewTabDirect(const std::wstring& rawInput) {
    std::wstring trimmed = newtab::Trim(rawInput);
    if (trimmed.empty()) return;
    std::thread([trimmed] {
        HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        try {
            std::wstring searchTpl = DiaDefaultSearchTemplate();
            std::wstring url = newtab::ResolveCommandBarInput(trimmed, searchTpl);
            if (url.empty()) {
                if (SUCCEEDED(co)) CoUninitialize();
                return;
            }
            wchar_t exeBuf[MAX_PATH * 2] = {};
            DWORD exeLen = GetModuleFileNameW(nullptr, exeBuf, (DWORD)std::size(exeBuf));
            std::wstring exePath(exeBuf, exeLen);
            std::wstring cwd;
            wchar_t cwdBuf[MAX_PATH * 2] = {};
            if (DWORD n = GetCurrentDirectoryW((DWORD)std::size(cwdBuf), cwdBuf); n > 0 && n < std::size(cwdBuf))
                cwd.assign(cwdBuf, n);
            else if (auto slash = exePath.find_last_of(L'\\'); slash != std::wstring::npos)
                cwd = exePath.substr(0, slash);

            if (RedirectLaunchToSelf(exePath, url)) {
                Log("floating new tab: opened via AppInstance redirect");
                if (SUCCEEDED(co)) CoUninitialize();
                return;
            }

            // Fallback: spawn Dia.exe <url>, which makes the same AppInstance redirect and exits (~0.5 s).
            if (!exePath.empty()) {
                std::wstring cmd = L"\"" + exePath + L"\" \"" + url + L"\"";
                std::vector<wchar_t> cmdBuf(cmd.begin(), cmd.end());
                cmdBuf.push_back(L'\0');
                STARTUPINFOW si{sizeof(si)};
                PROCESS_INFORMATION pi{};
                BOOL created = CreateProcessW(exePath.c_str(), cmdBuf.data(), nullptr, nullptr, FALSE,
                                              CREATE_NO_WINDOW, nullptr, cwd.empty() ? nullptr : cwd.c_str(), &si, &pi);
                if (created) {
                    CloseHandle(pi.hThread);
                    CloseHandle(pi.hProcess);
                }
                Log("floating new tab: opened via Dia.exe fallback (ok=%d)", (int)created);
            }
        } catch (...) {
            Log("floating new tab: open worker failed");
        }
        if (SUCCEEDED(co)) CoUninitialize();
    }).detach();
}

void Ui_OpenInNewTab(const std::wstring& text) { OpenInNewTabDirect(text); }

static void SendKeys(std::initializer_list<std::pair<WORD, bool>> keys);

// Extracts the target URL or query from a suggestion row inside CommandBarContainerRoot.
// Sets isSwitchToTab=true when the row is a "Switch to tab" action (which Dia should handle natively).
static std::wstring ExtractSuggestionRowDestination(const mux::DependencyObject& row, bool& isSwitchToTab) {
    isSwitchToTab = false;
    if (!row) return L"";
    std::vector<std::wstring> texts;
    std::function<void(const mux::DependencyObject&, int)> walk = [&](const mux::DependencyObject& d, int depth) {
        if (!d || depth > 25) return;
        if (auto ue = d.try_as<mux::UIElement>(); ue && ue.Visibility() != mux::Visibility::Visible) return;
        if (auto tb = d.try_as<muxc::TextBlock>()) {
            std::wstring t = newtab::Trim(std::wstring(tb.Text()));
            if (!t.empty()) texts.push_back(t);
        }
        int n = muxm::VisualTreeHelper::GetChildrenCount(d);
        for (int i = 0; i < n; i++) walk(muxm::VisualTreeHelper::GetChild(d, i), depth + 1);
    };
    walk(row, 0);

    std::wstring bestUrl;
    std::wstring firstText;
    for (const auto& t : texts) {
        std::wstring low = newtab::LowerAscii(t);
        if (low == L"switch to tab" || low == L"switch to this tab") {
            isSwitchToTab = true;
            return L"";
        }
        // Skip single-glyph icon TextBlocks (Fluent/Segoe icon font codepoints >= 0xE000).
        if (t.size() == 1 && (uint16_t)t[0] >= 0xE000) continue;
        if (firstText.empty()) firstText = t;
        if (bestUrl.empty()) {
            // Prefer explicit URLs or bare hostnames shown in the row's subtitle.
            if (newtab::HasExplicitNavigationScheme(t)) {
                bestUrl = t;
            } else if (t.find(L' ') == std::wstring::npos && t.find(L'.') != std::wstring::npos) {
                std::wstring resolved = newtab::ResolveCommandBarInput(t);
                if (newtab::StartsWithI(resolved, L"https://") || newtab::StartsWithI(resolved, L"http://")) {
                    // Make sure it didn't just turn into a Google search fallback.
                    if (resolved.find(L"google.com/search?q=") == std::wstring::npos) bestUrl = t;
                }
            }
        }
    }
    return !bestUrl.empty() ? bestUrl : firstText;
}

static mux::FrameworkElement FindQueryBoxInBar(const mux::FrameworkElement& bar) {
    for (auto h : FindNodes(L"QueryTextBox")) {
        auto fe = Obj<mux::FrameworkElement>(h);
        if (!fe) continue;
        if (InsideOf(fe, bar)) return fe;
    }
    return nullptr;
}

static mux::DependencyObject SelectedSuggestionContainer(const mux::FrameworkElement& bar) {
    for (auto h : FindNodes(L"SuggestionsListView")) {
        auto lv = Obj<muxc::ListViewBase>(h);
        if (!lv || !InsideOf(lv, bar) || !ShownOnScreen(lv)) continue;
        int idx = lv.SelectedIndex();
        if (idx >= 0) {
            if (auto c = lv.ContainerFromIndex(idx)) return c;
        }
    }
    return nullptr;
}

static void DismissPopoverAndOpen(const std::wstring& destination) {
    Log("floating new tab: submit (%zu chars)", destination.size());
    ResetNewTabMode();
    SendKeys({{VK_ESCAPE, true}, {VK_ESCAPE, false}});
    OpenInNewTabDirect(destination);
}

static void OnCommandBarPopoverVisibility(const mux::FrameworkElement& layout) {
    bool vis = layout.Visibility() == mux::Visibility::Visible;
    if (!vis) {
        if (t_newTabLayout.get() == layout) ResetNewTabMode();
    } else if (g_newTabMode.load() && FindCommandBarInLayout(layout)) {
        g_newTabLayoutVisible = true;
        t_newTabLayout = winrt::make_weak(layout);
    }
}

static void NoteCloseAsked();
static void HandleFloatingNewTabSubmit() {
    auto layout = t_newTabLayout.get();
    auto bar = layout && layout.Visibility() == mux::Visibility::Visible ? FindCommandBarInLayout(layout) : nullptr;
    if (!bar) {
        for (auto h : FindNodes(L"PopoverLayoutRoot")) {
            auto l = Obj<mux::FrameworkElement>(h);
            if (l && l.Visibility() == mux::Visibility::Visible) {
                if (auto b = FindCommandBarInLayout(l)) { layout = l; bar = b; break; }
            }
        }
    }
    if (!bar || !InNewTabMode()) {
        // Overlay wasn't actually open: pass the Enter key back to Dia untouched.
        ResetNewTabMode();
        SendKeys({{VK_RETURN, true}, {VK_RETURN, false}});
        return;
    }
    std::wstring dest;
    if (g_newTabUserArrowed.load()) {
        if (auto row = SelectedSuggestionContainer(bar)) {
            bool isSwitch = false;
            dest = ExtractSuggestionRowDestination(row, isSwitch);
            if (isSwitch) {
                // Let Dia natively switch to the existing tab.
                ResetNewTabMode();
                SendKeys({{VK_RETURN, true}, {VK_RETURN, false}});
                return;
            }
        }
    }
    if (dest.empty()) {
        if (auto qbox = FindQueryBoxInBar(bar)) dest = newtab::Trim(ReadQueryText(qbox));
    }
    if (dest.empty()) {
        ResetNewTabMode();
        SendKeys({{VK_ESCAPE, true}, {VK_ESCAPE, false}});
        return;
    }
    DismissPopoverAndOpen(dest);
}

static void HookFloatingCommandBar(const mux::FrameworkElement& layout, const mux::FrameworkElement& bar) {
    if (!bar) return;

    if (FirstSeen(t_hookedCommandBars, bar)) {
        auto weakBar = winrt::make_weak(bar);
        bar.AddHandler(
            mux::UIElement::PointerPressedEvent(),
            winrt::box_value(mux::Input::PointerEventHandler([weakBar](wf::IInspectable const&,
                                                                       mux::Input::PointerRoutedEventArgs const& e) {
                try {
                    if (!InNewTabMode()) return;
                    auto barEl = weakBar.get();
                    if (!barEl) return;
                    if (!e.GetCurrentPoint(barEl).Properties().IsLeftButtonPressed()) return;
                    auto src = e.OriginalSource().try_as<mux::DependencyObject>();
                    if (!src) return;
                    // Check for click on SubmitButton or a suggestion item (ListViewItem / SelectorItem).
                    mux::FrameworkElement rowItem{nullptr};
                    mux::FrameworkElement submitBtn{nullptr};
                    for (auto d = src; d && d != barEl; d = muxm::VisualTreeHelper::GetParent(d)) {
                        if (auto fe = d.try_as<mux::FrameworkElement>(); fe && fe.Name() == L"SubmitButton") {
                            submitBtn = fe;
                            break;
                        }
                        if (auto lvi = d.try_as<muxc::Primitives::SelectorItem>()) {
                            rowItem = lvi;
                            break;
                        }
                    }
                    if (submitBtn) {
                        submitBtn.ReleasePointerCaptures();
                        e.Handled(true);
                        HandleFloatingNewTabSubmit();
                        return;
                    }
                    if (!rowItem) return;
                    bool isSwitch = false;
                    std::wstring dest = ExtractSuggestionRowDestination(rowItem, isSwitch);
                    if (isSwitch) {
                        ResetNewTabMode();
                        return;  // Let Dia switch to the existing tab natively.
                    }
                    if (dest.empty()) return;
                    rowItem.ReleasePointerCaptures();
                    e.Handled(true);
                    DismissPopoverAndOpen(dest);
                } catch (...) {
                }
            })),
            true);
    }

    if (InNewTabMode()) {
        g_newTabLayoutVisible = true;
        t_newTabLayout = winrt::make_weak(layout);
        if (g_newTabClearOnOpen.load()) {
            if (auto qbox = FindQueryBoxInBar(bar)) {
                ClearQueryText(qbox);
                auto weakBox = winrt::make_weak(qbox);
                AfterFrames(1, [weakBox] {
                    if (!InNewTabMode() || !g_newTabClearOnOpen.load()) return;
                    if (auto b = weakBox.get(); b && QueryHasSelection(b)) ClearQueryText(b);
                });
                AfterFrames(3, [weakBox] {
                    if (!InNewTabMode() || !g_newTabClearOnOpen.load()) return;
                    if (auto b = weakBox.get(); b && QueryHasSelection(b)) ClearQueryText(b);
                    g_newTabClearOnOpen = false;
                });
            }
        }
    }
}

static bool HasVisibleCommandBarPopover() {
    for (auto h : FindNodes(L"PopoverLayoutRoot")) {
        auto l = Obj<mux::FrameworkElement>(h);
        if (l && l.Visibility() == mux::Visibility::Visible && FindCommandBarInLayout(l)) return true;
    }
    return false;
}

static void OpenFloatingNewTab() {
    if (!FloatingNewTabOn()) return;
    if (InNewTabMode() && HasVisibleCommandBarPopover()) {
        ResetNewTabMode();
        SendKeys({{VK_ESCAPE, true}, {VK_ESCAPE, false}});
        return;
    }
    g_newTabMode = true;
    g_newTabClearOnOpen = true;
    g_newTabUserArrowed = false;
    g_newTabLayoutVisible = false;
    g_newTabTriggeredAt = NowMs();
    // Read the search engine now (Preferences JSON, cached 60 s), off the UI thread, so Enter needn't.
    std::thread([] {
        HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        try { DiaDefaultSearchTemplate(); } catch (...) {}
        if (SUCCEEDED(co)) CoUninitialize();
    }).detach();
    HookCommandBarPopovers(false);
    OpenCommandBar();
    AfterFrames(1, [] {
        if (!InNewTabMode()) return;
        HookCommandBarPopovers(true);
    });
    AfterFrames(3, [] {
        if (!InNewTabMode() || g_newTabLayoutVisible.load()) return;
        HookCommandBarPopovers(true);
    });
}

// Low-level keyboard hook (on its own thread via llhook.h) to intercept Ctrl+T (even when focus is
// inside Chromium's Chrome_RenderWidgetHostHWND) and plain Enter while the Floating New Tab overlay
// is open (running strictly before Dia's own QueryTextBox::PreviewKeyDown handler).
static LowLevelHookThread g_newTabKeyHook;
static std::atomic<HWND> g_newTabKeyWindow{nullptr};
static std::atomic<bool> g_newTabKeyPosted{false};
static std::atomic<bool> g_newTabSubmitPosted{false};
static std::atomic<bool> g_newTabSwallowedT{false};
static std::atomic<bool> g_newTabSwallowedEnter{false};
static DWORD g_newTabKeyThread = 0;
static constexpr UINT WM_FLOATING_NEW_TAB = WM_APP + 0x574;
static constexpr UINT WM_FLOATING_NEW_TAB_SUBMIT = WM_APP + 0x575;

static LRESULT CALLBACK FloatingNewTabWindowProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_FLOATING_NEW_TAB && wp == 1) {  // Ctrl+W: watch what it closes
        try { ScheduleLastTabCheck(); } catch (...) {}
        return 0;
    }
    if (msg == WM_FLOATING_NEW_TAB) {
        g_newTabKeyPosted = false;
        try { OpenFloatingNewTab(); } catch (...) {}
        return 0;
    }
    if (msg == WM_FLOATING_NEW_TAB_SUBMIT) {
        g_newTabSubmitPosted = false;
        try { HandleFloatingNewTabSubmit(); } catch (...) {}
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static LRESULT CALLBACK FloatingNewTabKeyProc(int code, WPARAM wp, LPARAM lp) {
    if (code == HC_ACTION && lp) {
        auto* kb = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lp);
        if (!(kb->flags & LLKHF_INJECTED)) {
            DWORD vk = kb->vkCode;
            bool down = (wp == WM_KEYDOWN || wp == WM_SYSKEYDOWN);
            bool up = (wp == WM_KEYUP || wp == WM_SYSKEYUP);

            if (down && (vk == 'W' || vk == VK_F4) && (GetAsyncKeyState(VK_CONTROL) & 0x8000) &&
                !(GetAsyncKeyState(VK_SHIFT) & 0x8000) && !(GetAsyncKeyState(VK_MENU) & 0x8000)) {
                DWORD fgPid = 0;
                GetWindowThreadProcessId(GetForegroundWindow(), &fgPid);
                if (fgPid == GetCurrentProcessId()) {
                    NoteCloseAsked();
                    if (HWND target = g_newTabKeyWindow.load()) PostMessageW(target, WM_FLOATING_NEW_TAB, 1, 0);
                }
            }
            if (vk == 'T') {
                if (down) {
                    bool ctrl = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
                    bool shift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
                    bool alt = (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
                    bool win = ((GetAsyncKeyState(VK_LWIN) | GetAsyncKeyState(VK_RWIN)) & 0x8000) != 0;
                    if (ctrl && !shift && !alt && !win) {
                        DWORD fgPid = 0;
                        GetWindowThreadProcessId(GetForegroundWindow(), &fgPid);
                        HWND target = g_newTabKeyWindow.load();
                        if (fgPid == GetCurrentProcessId() && target) {
                            g_newTabSwallowedT = true;
                            if (!g_newTabKeyPosted.exchange(true))
                                if (!PostMessageW(target, WM_FLOATING_NEW_TAB, 0, 0)) g_newTabKeyPosted = false;
                            return 1;
                        }
                    }
                } else if (up && g_newTabSwallowedT.exchange(false)) {
                    return 1;
                }
            } else if (g_newTabMode.load()) {
                if (vk == VK_RETURN) {
                    if (down && g_newTabLayoutVisible.load()) {
                        bool ctrl = (GetAsyncKeyState(VK_CONTROL) & 0x8000) != 0;
                        bool shift = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
                        bool alt = (GetAsyncKeyState(VK_MENU) & 0x8000) != 0;
                        if (!ctrl && !shift && !alt) {
                            DWORD fgPid = 0;
                            GetWindowThreadProcessId(GetForegroundWindow(), &fgPid);
                            HWND target = g_newTabKeyWindow.load();
                            if (fgPid == GetCurrentProcessId() && target) {
                                g_newTabSwallowedEnter = true;
                                if (!g_newTabSubmitPosted.exchange(true))
                                    if (!PostMessageW(target, WM_FLOATING_NEW_TAB_SUBMIT, 0, 0)) g_newTabSubmitPosted = false;
                                return 1;
                            }
                        }
                    } else if (up && g_newTabSwallowedEnter.exchange(false)) {
                        return 1;
                    }
                } else if (down) {
                    if (vk == VK_ESCAPE) {
                        g_newTabMode = false;
                        g_newTabClearOnOpen = false;
                        g_newTabUserArrowed = false;
                        g_newTabLayoutVisible = false;
                    } else if (vk == VK_UP || vk == VK_DOWN) {
                        g_newTabUserArrowed = true;
                        g_newTabClearOnOpen = false;
                    } else if (vk != VK_CONTROL && vk != VK_LCONTROL && vk != VK_RCONTROL &&
                               vk != VK_SHIFT && vk != VK_LSHIFT && vk != VK_RSHIFT &&
                               vk != VK_MENU && vk != VK_LMENU && vk != VK_RMENU) {
                        g_newTabClearOnOpen = false;
                    }
                }
            } else if (up && vk == VK_RETURN && g_newTabSwallowedEnter.exchange(false)) {
                return 1;
            }
        }
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}

void UpdateFloatingNewTabHook() {
    bool on = FloatingNewTabOn();
    if (!on && g_newTabMode.load()) ResetNewTabMode();
    if (!g_newTabKeyThread) {
        if (!on) return;
        WNDCLASSW wc{};
        wc.lpfnWndProc = FloatingNewTabWindowProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = L"DiaTweaksFloatingNewTab";
        RegisterClassW(&wc);
        HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr, wc.hInstance, nullptr);
        if (!hwnd) return;
        g_newTabKeyWindow = hwnd;
        g_newTabKeyThread = GetCurrentThreadId();
    }
    if (GetCurrentThreadId() != g_newTabKeyThread) return;
    static bool hookFailed = false;
    if (!on) hookFailed = false;
    if (on == g_newTabKeyHook.Running() || (on && hookFailed)) return;
    if (on) {
        if (!g_newTabKeyHook.Start(nullptr, FloatingNewTabKeyProc)) {
            hookFailed = true;
            Log("floating new tab: key hook failed %lu", g_newTabKeyHook.Error());
        } else {
            Log("floating new tab: Ctrl+T hook on");
        }
    } else {
        g_newTabKeyHook.Stop();
        g_newTabKeyPosted = false;
        g_newTabSubmitPosted = false;
        g_newTabSwallowedT = false;
        g_newTabSwallowedEnter = false;
        Log("floating new tab: Ctrl+T hook off");
    }
}

static mux::FrameworkElement FocusedQueryBox() {
    for (auto h : FindNodes(L"QueryTextBox")) {
        auto fe = Obj<mux::FrameworkElement>(h);
        if (!fe || !fe.XamlRoot()) continue;
        auto f = mux::Input::FocusManager::GetFocusedElement(fe.XamlRoot()).try_as<mux::FrameworkElement>();
        if (!f || f != fe) continue;
        for (mux::DependencyObject d = fe; d; d = muxm::VisualTreeHelper::GetParent(d))
            if (auto a = d.try_as<mux::FrameworkElement>(); a && a.Name() == L"PopoverLayoutRoot") return fe;
    }
    return nullptr;
}

static void SendKeys(std::initializer_list<std::pair<WORD, bool>> keys) {
    std::vector<INPUT> in;
    for (auto& [vk, down] : keys) {
        INPUT i{};
        i.type = INPUT_KEYBOARD;
        i.ki.wVk = vk;
        i.ki.dwFlags = down ? 0 : KEYEVENTF_KEYUP;
        in.push_back(i);
    }
    SendInput((UINT)in.size(), in.data(), sizeof(INPUT));
}

void AfterFrames(int frames, std::function<void()> fn) {
    auto token = std::make_shared<winrt::event_token>();
    auto left = std::make_shared<int>(frames);
    *token = muxm::CompositionTarget::Rendering([token, left, fn](auto&&, auto&&) {
        if (--*left > 0) return;
        muxm::CompositionTarget::Rendering(*token);
        try { fn(); } catch (...) {}
    });
}

// Fast lookup: check tracked CommandBarContainerRoot nodes and walk UP to layout instead of walking DOWN the whole popover tree.
static mux::FrameworkElement FindCommandBarInLayout(const mux::FrameworkElement& layout) {
    for (auto h : FindNodes(L"CommandBarContainerRoot")) {
        auto bar = Obj<mux::FrameworkElement>(h);
        if (!bar) continue;
        for (mux::DependencyObject d = bar; d; d = muxm::VisualTreeHelper::GetParent(d))
            if (d == layout) return bar;
    }
    return nullptr;
}

static mux::FrameworkElement CommandBarIn(const mux::FrameworkElement& layout) {
    auto bar = FindCommandBarInLayout(layout);
    if (!bar) return nullptr;
    for (mux::DependencyObject d = bar; d && d != layout; d = muxm::VisualTreeHelper::GetParent(d)) {
        auto el = d.try_as<mux::UIElement>();
        if (el && el.Visibility() != mux::Visibility::Visible) return nullptr;
        if (auto cp = d.try_as<muxc::ContentPresenter>(); cp && cp.Name() == L"ContentHost") {
            auto content = cp.Content().try_as<mux::UIElement>();
            if (!content) continue;
            bool holds = false;
            for (mux::DependencyObject x = bar; x && x != cp && !holds; x = muxm::VisualTreeHelper::GetParent(x)) holds = x == content;
            if (!holds) return nullptr;
        }
    }
    return bar;
}

// Where the New Tab box has its text, from the box's corner.
static const double kBoxTextX = 46.4, kBoxBaseline = 35.2;

// The floating bar takes the New Tab box's layout: Dia's own for its Ctrl+L bar is more compact (smaller text,
// a 32 px input row for 48), made to sit over the address field. For a new tab it also opens holding the
// current tab's address, with a wide dark Go button, until that is cleared: it's kept unseen for those few
// frames.
struct DressedBar {
    winrt::weak_ref<mux::FrameworkElement> bar, area, icon, text;
    winrt::weak_ref<mux::FrameworkElement> button;  // the send button, while it's kept unseen
    winrt::weak_ref<muxc::Control> box;
    double areaMin = 0, fontSize = 0;
    mux::Thickness iconMargin{}, textMargin{};
    double opacity = 1;
    bool hidden = false;
    int nudges = 0;
    unsigned id = 0;
};
static thread_local DressedBar t_dressed;
// How far Dia's text is moved. Measured on the empty box's hint; a bar opened with an address in it shows none,
// so it takes the last measured (until then: worked out from the two layouts).
static thread_local double t_textShiftX = -0.8, t_textShiftY = 5.6;

static mux::Thickness Shifted(mux::Thickness m, double dx, double dy) {
    return {m.Left + dx, m.Top + dy, m.Right, m.Bottom - dy};  // (the row's height stays as it is)
}

static void ShowDressedBar() {
    if (!t_dressed.hidden) return;
    t_dressed.hidden = false;
    if (auto bar = t_dressed.bar.get()) bar.Opacity(t_dressed.opacity);
}

static void ShowSendButton() {
    if (auto e = t_dressed.button.get()) e.ClearValue(mux::UIElement::OpacityProperty());
    t_dressed.button = nullptr;
}

// Dia shrinks the address's wide dark Go to the plain arrow some frames after the address is cleared.
static bool SendButtonPlain(const mux::FrameworkElement& bar) {
    auto button = FindByName(bar, L"SubmitButton"), go = FindByName(bar, L"SubmitButtonText");
    return !button || (button.ActualWidth() <= 36 && (!go || go.Visibility() != mux::Visibility::Visible));
}

static void SettleSendButton(unsigned id, int frame) {
    AfterFrames(1, [id, frame] {
        if (t_dressed.id != id || !t_dressed.button.get()) return;
        auto bar = t_dressed.bar.get();
        if (bar && bar.IsLoaded() && frame < 30 && !SendButtonPlain(bar)) return SettleSendButton(id, frame + 1);
        ShowSendButton();
    });
}

static void UndressBar() {
    ShowDressedBar();
    ShowSendButton();
    if (auto e = t_dressed.area.get()) e.MinHeight(t_dressed.areaMin);
    if (auto e = t_dressed.icon.get()) e.Margin(t_dressed.iconMargin);
    if (auto e = t_dressed.text.get()) e.Margin(t_dressed.textMargin);
    if (auto e = t_dressed.box.get()) e.FontSize(t_dressed.fontSize);
    unsigned id = t_dressed.id;
    t_dressed = {};
    t_dressed.id = id + 1;
}

// Moves the icon and the text to where the box has them. True once they're there.
static bool AlignDressedBar() {
    auto bar = t_dressed.bar.get();
    auto box = t_dressed.box.get();
    auto hint = box ? FindByName(box, L"PlaceholderTextContentPresenter").try_as<muxc::TextBlock>() : nullptr;
    if (!hint || hint.Visibility() != mux::Visibility::Visible || hint.ActualWidth() < 1) return false;
    bool there = true, mayMove = t_dressed.nudges++ < 40;
    auto nudge = [&](const mux::FrameworkElement& what, const mux::FrameworkElement& seen, double x, double y) {
        if (!what || !seen) return;
        auto at = seen.TransformToVisual(bar).TransformPoint({0, 0});
        double dx = x - at.X, dy = y - at.Y;
        if (std::abs(dx) < 0.5 && std::abs(dy) < 0.5) return;
        if (std::abs(dx) > 24 || std::abs(dy) > 24) return;  // not the layout we know: leave it
        if (mayMove) what.Margin(Shifted(what.Margin(), dx, dy));
        there = false;
    };
    auto icon = t_dressed.icon.get();
    nudge(icon, icon, 20, 20);
    nudge(t_dressed.text.get(), hint, kBoxTextX, kBoxBaseline - hint.BaselineOffset());
    if (auto text = t_dressed.text.get(); there && text) {
        t_textShiftX = text.Margin().Left - t_dressed.textMargin.Left;
        t_textShiftY = text.Margin().Top - t_dressed.textMargin.Top;
    }
    return there;
}

static void SettleDressedBar(unsigned id, int frame) {
    AfterFrames(1, [id, frame] {
        if (t_dressed.id != id || !t_dressed.hidden) return;
        auto bar = t_dressed.bar.get();
        bool ready = false;
        try {
            ready = bar && bar.IsLoaded() && AlignDressedBar();
        } catch (...) {
        }
        if (!ready && frame < 10) return SettleDressedBar(id, frame + 1);
        if (auto button = bar && !SendButtonPlain(bar) ? FindByName(bar, L"SubmitButton") : nullptr) {
            t_dressed.button = winrt::make_weak(button);
            button.Opacity(0);
            SettleSendButton(id, 1);
        }
        ShowDressedBar();
        Log("floating bar: shown after %d frames (%s), text moved %.1f,%.1f, %.0f high", frame, ready ? "in place" : "gave up waiting",
            t_textShiftX, t_textShiftY, bar ? bar.ActualHeight() : 0.0);
    });
}

static void DressFloatingBar(const mux::FrameworkElement& bar, bool on) {
    bool dressed = t_dressed.bar.get() == bar;
    if (!on) {
        if (dressed) UndressBar();
        return;
    }
    if (dressed) return;
    if (t_dressed.bar.get()) UndressBar();
    auto area = FindByName(bar, L"QueryInputArea"), icon = FindByName(bar, L"QueryIcon"),
         host = FindByName(bar, L"QueryTextBoxHost");
    auto box = FindByName(bar, L"QueryTextBox").try_as<muxc::Control>();
    auto text = host ? muxm::VisualTreeHelper::GetParent(host).try_as<mux::FrameworkElement>() : nullptr;
    if (!area || !icon || !text || !box) return;  // not built yet, or another layout: as Dia has it
    auto& d = t_dressed;
    d.bar = winrt::make_weak(bar);
    d.area = winrt::make_weak(area);
    d.icon = winrt::make_weak(icon);
    d.text = winrt::make_weak(text);
    d.box = winrt::make_weak(box);
    d.areaMin = area.MinHeight();
    d.iconMargin = icon.Margin();
    d.textMargin = text.Margin();
    d.fontSize = box.FontSize();
    d.opacity = bar.Opacity();
    d.id++;
    area.MinHeight(48);
    icon.Margin(Shifted(d.iconMargin, 2.4, 4));
    text.Margin(Shifted(d.textMargin, t_textShiftX, t_textShiftY));
    box.FontSize(std::round(d.fontSize * 106.3 / 93.55));  // the same words' width in the box and in the bar
    if (!InNewTabMode()) return;  // keeps its address: nothing to wait for
    d.hidden = true;
    bar.Opacity(0);
    SettleDressedBar(d.id, 1);
}

// The sidebar's "+ New tab" button does what Ctrl+T does: with Floating New Tab on, the floating bar
// (as in Arc, where the button and Ctrl+T are the same thing), not a New Tab page. It's Dia's unnamed
// Button right in the tab list's RowsPanel (after the pinned / today / tab rows). Dia's own click is
// stopped by taking the press's pointer capture away (a Button only clicks when the press it captured
// ends on it), so no tab is made; the release then opens the bar. Checked on every press, so turning
// the patch off gives the button back to Dia straight away. Keyboard (Space / Enter on it) stays Dia's.
static thread_local std::vector<winrt::weak_ref<muxc::Button>> t_newTabButtons;
static thread_local winrt::weak_ref<muxc::Button> t_newTabPress;

// Arc modes: the window moves only from the top, as in Arc. Dia also moves it when you drag empty space
// in the sidebar (its header row included), by moving the window itself on each pointer move (laggy,
// the window trails the pointer). That starts from a press Dia handles at the sidebar's border or above
// it; a press on empty space reaches there unhandled. Marked handled lower down, in the space pages'
// scroll viewer, Dia's handler never sees it. The header row's gaps (logo, toggle, name, ← → ↻) are
// registered as caption areas instead (ToolbarDragRects), so there Windows itself moves the window, as on
// a title bar: smooth, with snapping. Presses on tabs, buttons, boxes (anything with a press of its own)
// go through.
static thread_local std::vector<winrt::weak_ref<mux::UIElement>> t_noDragSidebars;

// 0: not empty space (a tab, button, box...), 1: empty sidebar space, 2: empty space in the header row.
// (The header's gaps have no background: a press there lands on the space pages' own grid, so the row
// is found by where the press is, not by what was hit.)
static int PressOnEmptySidebar(const mux::DependencyObject& source, const mux::UIElement& sv,
                               mux::Input::PointerRoutedEventArgs const& e) {
    for (auto d = source; d && d != sv; d = muxm::VisualTreeHelper::GetParent(d))
        if (d.try_as<muxc::Primitives::ButtonBase>() || d.try_as<muxc::UserControl>() || d.try_as<muxc::TextBox>() ||
            d.try_as<muxc::RichEditBox>() || d.try_as<muxc::Primitives::ScrollBar>() || d.try_as<muxc::Primitives::Thumb>())
            return 0;
    int kind = 1;
    FirstIn(sv, [&](const mux::FrameworkElement& fe) {
        if (fe.Name() != L"WindowDragHeader" || !ShownOnScreen(fe)) return false;
        auto p = e.GetCurrentPoint(fe).Position();
        if (p.X >= 0 && p.Y >= 0 && p.X < fe.ActualWidth() && p.Y < fe.ActualHeight()) kind = 2;
        return kind == 2;
    });
    return kind;
}

static void UpdateSidebarNoDrag() {
    if (!ArcSidebarOn() && !ArcWindowsOn()) return;  // (checked again on each press: off gives Dia its drag back)
    for (auto h : FindNodes(L"SpacesScrollViewer")) {
        auto sv = Obj<mux::UIElement>(h);
        if (!sv || !FirstSeen(t_noDragSidebars, sv)) continue;
        sv.AddHandler(
            mux::UIElement::PointerPressedEvent(),
            winrt::box_value(mux::Input::PointerEventHandler([](wf::IInspectable const& s, mux::Input::PointerRoutedEventArgs const& e) {
                try {
                    if (e.Handled() || (!ArcSidebarOn() && !ArcWindowsOn())) return;
                    auto sv = s.try_as<mux::UIElement>();
                    if (!sv || !e.GetCurrentPoint(sv).Properties().IsLeftButtonPressed()) return;
                    auto src = e.OriginalSource().try_as<mux::DependencyObject>();
                    int kind = src ? PressOnEmptySidebar(src, sv, e) : 0;
                    if (!kind) return;
                    e.Handled(true);
                } catch (...) {
                }
            })),
            true);
        Log("arc: sidebar no longer drags the window");
    }
}

void HookSidebarNewTabButtons() {
    if (!FloatingNewTabOn()) return;
    static thread_local unsigned long long t_lastNewTabBtnRev = 0;
    unsigned long long rev = Engine_TreeRevision();
    if (rev == t_lastNewTabBtnRev) return;
    t_lastNewTabBtnRev = rev;
    t_newTabButtons.erase(std::remove_if(t_newTabButtons.begin(), t_newTabButtons.end(),
                                         [](const winrt::weak_ref<muxc::Button>& w) { return !w.get(); }),
                          t_newTabButtons.end());
    for (auto h : FindNodes(L"RowsPanel")) {
        auto panel = Obj<muxc::Panel>(h);
        if (!panel) continue;
        for (auto const& child : panel.Children()) {
            auto btn = child.try_as<muxc::Button>();
            if (!btn || !btn.Name().empty()) continue;
            bool known = std::any_of(t_newTabButtons.begin(), t_newTabButtons.end(),
                                     [&](const winrt::weak_ref<muxc::Button>& w) { return w.get() == btn; });
            if (known) continue;
            t_newTabButtons.push_back(winrt::make_weak(btn));
            auto weakBtn = winrt::make_weak(btn);
            btn.AddHandler(
                mux::UIElement::PointerPressedEvent(),
                winrt::box_value(mux::Input::PointerEventHandler([weakBtn](wf::IInspectable const&,
                                                                           mux::Input::PointerRoutedEventArgs const& e) {
                    try {
                        if (!FloatingNewTabOn()) return;
                        auto b = weakBtn.get();
                        if (!b || !e.GetCurrentPoint(b).Properties().IsLeftButtonPressed()) return;
                        t_newTabPress = weakBtn;
                        b.ReleasePointerCaptures();
                        e.Handled(true);
                    } catch (...) {
                    }
                })),
                true);
            btn.AddHandler(
                mux::UIElement::PointerReleasedEvent(),
                winrt::box_value(mux::Input::PointerEventHandler([weakBtn](wf::IInspectable const&,
                                                                           mux::Input::PointerRoutedEventArgs const& e) {
                    try {
                        auto b = weakBtn.get();
                        if (!b || t_newTabPress.get() != b) return;
                        t_newTabPress = nullptr;
                        if (!FloatingNewTabOn()) return;
                        auto pt = e.GetCurrentPoint(b).Position();
                        if (pt.X < 0 || pt.Y < 0 || pt.X > b.ActualWidth() || pt.Y > b.ActualHeight()) return;
                        e.Handled(true);
                        OpenFloatingNewTab();
                    } catch (...) {
                    }
                })),
                true);
        }
    }
}

// The last ordinary tab closed: Dia jumps to a pinned tab. With Floating New Tab on, Dia's own New Tab opens
// instead (a real one, through the "+ New tab" button).
// In a space's tab list (the RowsPanel holding TabSeparatorRow) the pinned items come before the separator;
// ordinary tabs and groups come after it, next to the "+ New tab" button. The separator stays when they're
// all gone. One tab row in the whole window is selected: the one with an opaque background.
struct LastTabRow {
    winrt::weak_ref<muxc::UserControl> row;
    void* panel;    // the space's tab list
    bool ordinary;  // after the separator
};
struct LastTabState {
    winrt::weak_ref<muxc::Panel> panel;
    double selectedAt = -1e9;  // when an ordinary tab of this space was last seen selected
    std::wstring title;        // that tab's title, and how many tabs had it / were in the dock then
    int sameTitle = 0, docked = 0;
    double goneAt = 0;         // when its last ordinary tab went; 0: not waiting to open a new one
    double openedAt = -1e9;    // when a new tab was last opened for it
};
static thread_local std::map<void*, LastTabState> t_lastTab;
static thread_local std::vector<LastTabRow> t_lastTabRows;
static thread_local bool t_lastTabPending = false;

static std::wstring TabRowTitle(const muxc::UserControl& row) {
    auto g = row.Content().try_as<muxc::Grid>();
    if (!g) return L"";
    for (auto const& c : g.Children()) {
        auto fe = c.try_as<mux::FrameworkElement>();
        if (!fe || muxc::Grid::GetColumn(fe) != 3) continue;
        auto text = FindVisual(fe, [](const mux::DependencyObject& d) {
            auto tb = d.try_as<muxc::TextBlock>();
            return tb && !tb.Text().empty() && tb.Visibility() == mux::Visibility::Visible;
        }).try_as<muxc::TextBlock>();
        if (text) return std::wstring(text.Text());
    }
    return L"";
}

static bool TabRowSelected(const muxc::UserControl& row) {
    auto b = row.Background().try_as<muxm::SolidColorBrush>();
    return b && b.Color().A == 255;
}

// The title of the tab a window shows. Dia names the window "<space>: <tab title>"; the selected row in the
// sidebar tells where the title starts (either part can have a ": " of its own).
std::wstring ActiveTabTitle(const mux::XamlRoot& root) {
    HWND top = root ? TopWindowFor(root) : nullptr;
    wchar_t buf[512];
    int n = top ? GetWindowTextW(top, buf, ARRAYSIZE(buf)) : 0;
    std::wstring name(buf, n > 0 ? n : 0);
    if (name.empty()) return name;
    if (FloatingNewTabOn())  // (the rows are only kept up to date then)
        for (auto& r : t_lastTabRows) {
            auto row = r.row.get();
            if (!row || !row.IsLoaded() || row.XamlRoot() != root || !TabRowSelected(row)) continue;
            auto title = TabRowTitle(row);
            if (!title.empty() && (name == title || name.ends_with(L": " + title))) return title;
        }
    auto colon = name.find(L": ");
    return colon == std::wstring::npos ? name : name.substr(colon + 2);
}

static int DockedTabs(const mux::XamlRoot& root) {
    int n = 0;
    for (auto h : FindNodes(L"DockHost")) {
        auto dock = Obj<muxc::Panel>(h);
        if (!dock || dock.XamlRoot() != root) continue;
        for (auto const& c : dock.Children())
            if (auto canvas = c.try_as<muxc::Canvas>())
                for (auto const& tile : canvas.Children()) n += tile.try_as<muxc::UserControl>() ? 1 : 0;
    }
    return n;
}

static int TabsTitled(const mux::XamlRoot& root, const std::wstring& title) {
    int n = 0;
    for (auto& r : t_lastTabRows)
        if (auto row = r.row.get(); row && row.IsLoaded() && row.XamlRoot() == root && TabRowTitle(row) == title) n++;
    return n;
}

static void HookTabCloses(const mux::XamlRoot& root);
static void ReadLastTabRows() {
    static thread_local unsigned long long t_rev = ~0ull;
    unsigned long long rev = Engine_TreeRevision();
    if (rev == t_rev) return;
    t_rev = rev;
    t_lastTabRows.clear();
    std::function<void(const mux::DependencyObject&, void*, bool, int)> walk =
        [&](const mux::DependencyObject& d, void* panel, bool ordinary, int depth) {
            if (!d || depth > 20) return;
            if (auto uc = d.try_as<muxc::UserControl>())
                if (auto g = uc.Content().try_as<muxc::Grid>(); g && g.ColumnDefinitions().Size() == 5) {
                    t_lastTabRows.push_back({winrt::make_weak(uc), panel, ordinary});
                    return;
                }
            int n = muxm::VisualTreeHelper::GetChildrenCount(d);
            for (int i = 0; i < n; i++) walk(muxm::VisualTreeHelper::GetChild(d, i), panel, ordinary, depth + 1);
        };
    for (auto h : FindNodes(L"TabSeparatorRow")) {
        auto sep = Obj<mux::FrameworkElement>(h);
        auto panel = sep ? muxm::VisualTreeHelper::GetParent(sep).try_as<muxc::Panel>() : nullptr;
        if (!panel) continue;
        void* id = winrt::get_abi(panel);
        t_lastTab[id].panel = winrt::make_weak(panel);
        bool after = false;
        for (auto const& c : panel.Children()) {
            if (c == sep) after = true;
            else walk(c, id, after, 0);
        }
    }
    for (auto it = t_lastTab.begin(); it != t_lastTab.end();)
        it = it->second.panel.get() ? std::next(it) : t_lastTab.erase(it);
    for (auto& [id, st] : t_lastTab)
        if (auto panel = st.panel.get(); panel && panel.XamlRoot()) HookTabCloses(panel.XamlRoot());
}

static std::atomic<double> g_closeAskedAt{-1e9};  // when a tab was last asked to close (Ctrl+W, its x, middle click)
static void NoteCloseAsked() { g_closeAskedAt = NowMs(); }

// Notes a middle click on an ordinary tab (on the press, as Dia may not wait for the release) or a click on a
// button in it (its x). Whether it closes shows in what happens next.
static void HookTabCloses(const mux::XamlRoot& root) {
    static thread_local std::vector<winrt::weak_ref<mux::FrameworkElement>> hooked;
    for (auto h : FindNodes(L"SpacePagingRoot")) {
        auto el = Obj<mux::FrameworkElement>(h);
        if (!el || el.XamlRoot() != root || !FirstSeen(hooked, el)) continue;
        auto note = [](wf::IInspectable const& s, mux::Input::PointerRoutedEventArgs const& e) {
            try {
                using Kind = winrt::Microsoft::UI::Input::PointerUpdateKind;
                auto self = s.try_as<mux::FrameworkElement>();
                if (!self || !FloatingNewTabOn()) return;
                auto kind = e.GetCurrentPoint(self).Properties().PointerUpdateKind();
                bool middle = kind == Kind::MiddleButtonPressed || kind == Kind::MiddleButtonReleased;
                if (!middle && kind != Kind::LeftButtonReleased) return;
                bool button = middle;
                for (auto d = e.OriginalSource().try_as<mux::DependencyObject>(); d && d != self;
                     d = muxm::VisualTreeHelper::GetParent(d)) {
                    if (d.try_as<muxc::Primitives::ButtonBase>()) button = true;
                    auto uc = d.try_as<muxc::UserControl>();
                    if (!uc || !button) continue;
                    for (auto& r : t_lastTabRows)
                        if (r.ordinary && r.row.get() == uc) {
                            NoteCloseAsked();
                            ScheduleLastTabCheck();
                            return;
                        }
                }
                if (!middle) g_closeAskedAt = -1e9;  // another tab was picked
            } catch (...) {
            }
        };
        el.AddHandler(mux::UIElement::PointerPressedEvent(), winrt::box_value(mux::Input::PointerEventHandler(note)), true);
        el.AddHandler(mux::UIElement::PointerReleasedEvent(), winrt::box_value(mux::Input::PointerEventHandler(note)), true);
    }
}

static bool HasOrdinaryTabs(const muxc::Panel& panel) {
    bool after = false;
    for (auto const& c : panel.Children()) {
        auto fe = c.try_as<mux::FrameworkElement>();
        if (fe && fe.Name() == L"TabSeparatorRow") after = true;
        else if (after && c.try_as<muxc::Grid>()) return true;  // a tab or a group (the button is no Grid)
    }
    return !after;  // no separator: a list we don't know, so never "all gone"
}

// Rows after the separator; a group counts as several (it may be folded).
static int OrdinaryTabCount(const muxc::Panel& panel) {
    int grids = 0, rows = 0;
    bool after = false;
    for (auto const& c : panel.Children()) {
        auto fe = c.try_as<mux::FrameworkElement>();
        if (fe && fe.Name() == L"TabSeparatorRow") after = true;
        else if (after && c.try_as<muxc::Grid>()) grids++;
    }
    for (auto& r : t_lastTabRows)
        if (r.ordinary && r.panel == winrt::get_abi(panel) && r.row.get()) rows++;
    return grids == 1 && rows == 1 ? 1 : grids + 1;
}

static thread_local double t_viewAddedAt = -1e9;  // when Dia last put another tab's page on screen
void NoteTabView() { t_viewAddedAt = NowMs(); }

// Dia moves to a pinned tab at once but keeps the closed tab's row for its ~200 ms animation. When the only
// ordinary tab, on screen until now, was asked to close and another page comes in, that's it closed. (The pinned
// tab lights up in the sidebar only some frames after its page shows.)
static bool LastTabClosing(const muxc::Panel& panel, const LastTabState& st, double now) {
    if (now - g_closeAskedAt.load() > 800 || now - st.selectedAt > 600 || OrdinaryTabCount(panel) != 1) return false;
    if (now - t_viewAddedAt < 300 && t_viewAddedAt > g_closeAskedAt.load() - 100) return true;
    for (auto& r : t_lastTabRows) {
        auto row = r.row.get();
        if (row && !r.ordinary && row.IsLoaded() && row.XamlRoot() == panel.XamlRoot() && TabRowSelected(row)) return true;
    }
    return false;
}

static thread_local int t_lastTabFrames = 0;  // frames still to check on
static void CheckLastTabNextFrame() {
    if (t_lastTabPending) return;
    t_lastTabPending = true;
    AfterFrames(1, [] {
        t_lastTabPending = false;
        if (t_lastTabFrames > 0) t_lastTabFrames--;
        CheckLastTabClosed();
        if (t_lastTabFrames > 0) CheckLastTabNextFrame();
    });
}

// A tab's view came in (Dia switches tabs): look before each of the next frames is drawn, so the new
// tab is opened as soon as Dia jumps to a pinned one.
void ScheduleLastTabCheck() {
    if (!FloatingNewTabOn()) return;
    t_lastTabFrames = 20;
    CheckLastTabNextFrame();
}

// Presses the "+ New tab" button of a space's tab list, for a real New Tab. (Not through the pointer, so the
// floating bar's hook on it, HookSidebarNewTabButtons, stays out of it.)
static bool PressNewTabButton(const muxc::Panel& tabs) {
    muxc::Button button{nullptr};
    for (auto const& c : tabs.Children())
        if (auto b = c.try_as<muxc::Button>(); b && b.Name().empty()) button = b;
    if (!button || !button.IsEnabled()) return false;
    winrt::Microsoft::UI::Xaml::Automation::Peers::ButtonAutomationPeer(button).Invoke();
    return true;
}

void CheckLastTabClosed() {
    if (!FloatingNewTabOn()) {
        t_lastTab.clear();
        return;
    }
    ReadLastTabRows();
    double now = NowMs();
    for (auto& r : t_lastTabRows) {
        auto row = r.row.get();
        if (!r.ordinary || !row || !row.IsLoaded() || !TabRowSelected(row)) continue;
        auto it = t_lastTab.find(r.panel);
        if (it == t_lastTab.end()) continue;
        auto& st = it->second;
        st.selectedAt = now;
        st.title = TabRowTitle(row);
        st.sameTitle = TabsTitled(row.XamlRoot(), st.title);
        st.docked = DockedTabs(row.XamlRoot());
    }
    std::vector<muxc::Panel> open;  // (pressed after the loop: Dia may change the lists right then)
    for (auto& [id, st] : t_lastTab) {
        auto panel = st.panel.get();
        if (!panel || !panel.IsLoaded()) {
            st.goneAt = 0;
            continue;
        }
        if (now - st.openedAt < 500) continue;  // the closed tab's row is still on its way out
        auto root = panel.XamlRoot();
        HWND top = root ? TopWindowFor(root) : nullptr;
        if (!top || !IsWindowVisible(top)) continue;
        if (HasOrdinaryTabs(panel)) {
            st.goneAt = 0;
            if (!LastTabClosing(panel, st, now)) continue;
            Log("floating new tab: last tab closing, opening a new one (%.0f ms after the close, %.0f ms after the page changed)",
                now - g_closeAskedAt.load(), now - t_viewAddedAt);
        } else {
            // Closed some other way (its menu), or pinned, docked or moved to another space: then it's still there.
            if (!st.goneAt) {
                // Only when the tab that went was the one being looked at (closing one in the background from a
                // pinned tab changes nothing on screen).
                if (now - st.selectedAt > 600) continue;
                st.goneAt = now;
            }
            // A moment for Dia to show the tab again if it was only moved; a held button may be dragging it.
            if (now - st.goneAt < 60 || (GetAsyncKeyState(VK_LBUTTON) & 0x8000)) {
                CheckLastTabNextFrame();
                continue;
            }
            st.goneAt = 0;
            bool moved = DockedTabs(root) > st.docked || (!st.title.empty() && TabsTitled(root, st.title) >= st.sameTitle);
            st.selectedAt = -1e9;
            if (moved) continue;
            Log("floating new tab: last tab closed, opening a new one");
        }
        st.openedAt = now;
        st.selectedAt = -1e9;
        g_closeAskedAt = -1e9;
        open.push_back(panel);
    }
    for (auto& panel : open)
        if (!PressNewTabButton(panel)) Log("floating new tab: no New tab button to press");
}
