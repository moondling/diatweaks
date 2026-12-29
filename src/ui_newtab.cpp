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
static void HookPageBar(const mux::FrameworkElement& layout, const mux::FrameworkElement& bar);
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
    HookPageBar(layout, bar);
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
// or search query directly in a new foreground tab (see RedirectLaunchToSelf), never showing the New Tab page.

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

static void EndSiteSearch();
static void HideTopSites();

// The same bar opened with Ctrl+L, for the page you're on (Arc URL bar). It's Dia's to run, but it gets the top
// sites and Tab too; what's picked there opens in the same tab.
struct PageBar {
    winrt::weak_ref<mux::FrameworkElement> layout, bar;
    double openedAt = 0;
    std::wstring address;  // what it opened with
    bool changed = false;  // something else was typed since
    bool done = false;     // something was picked: on its way out
    bool start = false;    // the New Tab page's own box (HookStartPageBoxes), g_pageBar while it has the cursor
};
static thread_local PageBar t_page;
static thread_local winrt::weak_ref<mux::FrameworkElement> t_newTabServed;  // the bar open (or closing) as the new tab's
static std::atomic<bool> g_pageBar{false};
static std::atomic<bool> g_chatPicked{false};  // (see PickChatRow)
static bool BarOpen() { return InNewTabMode() || (g_pageBar.load() && FloatingNewTabOn()); }

static void ResetPageBar() {
    if (!g_pageBar.exchange(false) && !t_page.start) return;
    g_chatPicked = false;
    EndSiteSearch();
    HideTopSites();
    t_page = {};
}

static void ResetNewTabMode() {
    EndSiteSearch();
    HideTopSites();
    g_newTabMode = false;
    g_newTabClearOnOpen = false;
    g_newTabUserArrowed = false;
    g_newTabLayoutVisible = false;
    g_chatPicked = false;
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

static bool ReadJsonFile(const std::wstring& path, winrt::Windows::Data::Json::JsonObject& out) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return winrt::Windows::Data::Json::JsonObject::TryParse(winrt::to_hstring(text), out);
}

static winrt::Windows::Data::Json::JsonObject JsonChild(const winrt::Windows::Data::Json::JsonObject& o, const wchar_t* key) {
    if (!o) return nullptr;
    auto v = o.TryLookup(key);
    return v && v.ValueType() == winrt::Windows::Data::Json::JsonValueType::Object ? v.GetObject() : nullptr;
}

// The folder of the profile last used.
static std::wstring DiaProfileDir(const std::wstring& root) {
    namespace json = winrt::Windows::Data::Json;
    std::wstring profile = L"Default";
    json::JsonObject state{nullptr};
    if (ReadJsonFile(root + L"\\Local State", state))
        if (auto p = JsonChild(state, L"profile"))
            if (auto last = p.TryLookup(L"last_used");
                last && last.ValueType() == json::JsonValueType::String && !last.GetString().empty())
                profile = last.GetString();
    return root + L"\\" + profile;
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
        for (const auto& root : DiaUserDataRoots()) {
            json::JsonObject prefs{nullptr};
            if (!ReadJsonFile(DiaProfileDir(root) + L"\\Preferences", prefs)) continue;
            if (auto dsp = JsonChild(prefs, L"default_search_provider_data"))
                if (auto tpl = JsonChild(dsp, L"template_url_data"))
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

// Your site shortcuts (Dia's Settings: "yt" for YouTube), from the profile's Web Data: only that table is
// read.
static std::mutex g_shortcutsMx;
static std::vector<newtab::Site> g_shortcuts;
static double g_shortcutsAt = -1e9;

static std::vector<newtab::Site> DiaShortcuts() {
    std::lock_guard<std::mutex> lk(g_shortcutsMx);
    return g_shortcuts;
}

// One of Dia's profile databases, read with the SQLite that comes with Windows: read-only and without locking,
// as Dia keeps them open. (A write by Dia midway can make a read fail: callers keep what they had.)
class DiaDb {
    using Open = int(const char*, void**, int, const char*);
    using Prepare = int(void*, const char*, int, void**, const char**);
    using Step = int(void*);
    using Column = const void*(void*, int);
    using Int = int(void*, int);
    using Int64 = int64_t(void*, int);
    using Bind = int(void*, int, const char*, int, void*);
    Open* open_; Prepare* prepare_; Step *step_, *finalize_, *close_; Column *text_, *blob_; Int* bytes_; Int64* int_; Bind* bind_;
    void *db_ = nullptr, *st_ = nullptr;

public:
    explicit DiaDb(const std::wstring& file) {
        static HMODULE lib = LoadLibraryExW(L"winsqlite3.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!lib || GetFileAttributesW(file.c_str()) == INVALID_FILE_ATTRIBUTES) return;
        bool all = true;
        auto get = [&](auto*& fn, const char* name) {
            fn = (std::remove_reference_t<decltype(fn)>)GetProcAddress(lib, name);
            all = all && fn;
        };
        get(open_, "sqlite3_open_v2"), get(prepare_, "sqlite3_prepare_v2"), get(step_, "sqlite3_step");
        get(finalize_, "sqlite3_finalize"), get(close_, "sqlite3_close"), get(text_, "sqlite3_column_text");
        get(blob_, "sqlite3_column_blob"), get(bytes_, "sqlite3_column_bytes"), get(int_, "sqlite3_column_int64");
        get(bind_, "sqlite3_bind_text");
        if (!all) return;
        std::string uri = "file:///";
        for (char c : winrt::to_string(file)) {
            if (c == '\\') uri += '/';
            else if (c == '%') uri += "%25";
            else if (c == '#') uri += "%23";
            else if (c == '?') uri += "%3f";
            else uri += c;
        }
        uri += "?mode=ro&immutable=1";
        void* db = nullptr;
        if (open_(uri.c_str(), &db, 0x01 | 0x40, nullptr) == 0) db_ = db;  // SQLITE_OPEN_READONLY | SQLITE_OPEN_URI
        else if (db) close_(db);
    }
    ~DiaDb() {
        if (st_) finalize_(st_);
        if (db_) close_(db_);
    }
    DiaDb(const DiaDb&) = delete;
    DiaDb& operator=(const DiaDb&) = delete;

    // Calls row for every row found. False when it couldn't be read to the end.
    template <class F>
    bool Each(const char* sql, const std::string& arg, F&& row) {
        if (!db_) return false;
        if (st_) finalize_(st_), st_ = nullptr;
        if (prepare_(db_, sql, -1, &st_, nullptr) != 0) return false;
        if (!arg.empty() && bind_(st_, 1, arg.c_str(), (int)arg.size(), nullptr) != 0) return false;
        int r;
        while ((r = step_(st_)) == 100) row();  // SQLITE_ROW
        return r == 101;                       // SQLITE_DONE
    }
    std::wstring Text(int i) {
        auto p = (const char*)text_(st_, i);
        return p ? std::wstring(winrt::to_hstring(p)) : std::wstring();
    }
    int64_t Int64At(int i) { return int_(st_, i); }
    std::vector<uint8_t> Blob(int i) {
        auto p = (const uint8_t*)blob_(st_, i);
        int n = bytes_(st_, i);
        return p && n > 0 ? std::vector<uint8_t>(p, p + n) : std::vector<uint8_t>();
    }
};

static bool ReadShortcuts(const std::wstring& file, std::vector<newtab::Site>& out) {
    DiaDb db(file);
    return db.Each("SELECT short_name, keyword, url FROM keywords WHERE is_active = 1", "", [&] {
        std::wstring name = db.Text(0), key = db.Text(1), url = db.Text(2);
        if (!key.empty() && newtab::IsWebTemplate(url)) out.push_back(newtab::ShortcutSite(name, key, url));
    });
}

// On a worker thread, as the bar opens. A failed read keeps what was read before.
static void RefreshShortcuts() {
    {
        std::lock_guard<std::mutex> lk(g_shortcutsMx);
        if (NowMs() - g_shortcutsAt < 10000) return;
        g_shortcutsAt = NowMs();
    }
    for (const auto& root : DiaUserDataRoots()) {
        std::vector<newtab::Site> found;
        if (!ReadShortcuts(DiaProfileDir(root) + L"\\Web Data", found)) continue;
        std::lock_guard<std::mutex> lk(g_shortcutsMx);
        if (found.size() != g_shortcuts.size()) Log("site search: %zu shortcuts of yours", found.size());
        g_shortcuts = std::move(found);
        return;
    }
    Log("site search: couldn't read your shortcuts");
}

// Your top and recent sites, from the profile's history. Only while the patch is on, kept in memory only, and
// never logged.
struct TopSite {
    std::wstring url, title;
    std::wstring tabTitle;  // an open tab with this title is the page (empty: can't be told)
    winrt::Windows::Storage::Streams::IRandomAccessStream icon{nullptr};
    bool whole = false;  // stands for the site, not for one page of it
};
static std::mutex g_topSitesMx;
static std::vector<TopSite> g_topSites;
static double g_topSitesAt = -1e9;
static void PostTopSitesReady();

static bool TopSitesOn() { return FloatingNewTabOn() && Engine_TweakOn(L"floatingNewTabSites"); }

// The sites you hid with a row's x, one host per line. Delete a line to have it back.
static std::wstring HiddenSitesFile() { return Engine_Dir() + L"\\hidden-sites.txt"; }

static std::vector<std::wstring> HiddenSites() {
    std::vector<std::wstring> out;
    std::ifstream in(HiddenSitesFile());
    for (std::string line; std::getline(in, line);)
        if (auto host = newtab::Trim(std::wstring(winrt::to_hstring(line))); !host.empty()) out.push_back(host);
    return out;
}

static bool ReadTopSites(const std::wstring& profile, std::vector<TopSite>& out) {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    int64_t now = (int64_t)(((uint64_t)ft.dwHighDateTime << 32 | ft.dwLowDateTime) / 10);  // as Chromium: us since 1601
    std::vector<newtab::Visited> history;
    {
        DiaDb db(profile + L"\\History");
        if (!db.Each("SELECT url, title, visit_count, typed_count, last_visit_time FROM urls "
                     "WHERE hidden = 0 AND url LIKE 'http%' ORDER BY last_visit_time DESC LIMIT 4000", "", [&] {
                history.push_back({db.Text(0), db.Text(1), (int)db.Int64At(2), (int)db.Int64At(3),
                                   (std::max)(0.0, (double)(now - db.Int64At(4)) / 86400e6)});
            }))
            return false;
    }
    DiaDb icons(profile + L"\\Favicons");
    for (auto const& v : newtab::PickSites(history, 3, 2, HiddenSites())) {
        TopSite site{v.url, v.title, newtab::TellingTitle(v, history)};
        std::wstring host, path;
        newtab::SplitUrl(v.url, host, path);
        site.whole = out.size() < 3 || path == L"/";
        std::vector<uint8_t> image;
        icons.Each("SELECT b.image_data FROM icon_mapping m JOIN favicon_bitmaps b ON b.icon_id = m.icon_id "
                   "WHERE m.page_url = ? ORDER BY b.width DESC LIMIT 1", winrt::to_string(v.url), [&] { image = icons.Blob(0); });
        if (!image.empty()) try {
            namespace wss = winrt::Windows::Storage::Streams;
            wss::InMemoryRandomAccessStream mem;
            wss::DataWriter writer(mem);
            writer.WriteBytes(image);
            writer.StoreAsync().get();
            writer.DetachStream();
            mem.Seek(0);
            site.icon = mem;
        } catch (...) {
        }
        out.push_back(std::move(site));
    }
    return true;
}

// On a worker thread, as the bar opens.
static std::atomic<bool> g_topSitesChanged{false};  // put up the new list, though one is showing

static void RefreshTopSites(bool changed = false) {
    if (!TopSitesOn()) {
        std::lock_guard<std::mutex> lk(g_topSitesMx);
        g_topSites.clear();
        g_topSitesAt = -1e9;
        return;
    }
    {
        std::lock_guard<std::mutex> lk(g_topSitesMx);
        if (NowMs() - g_topSitesAt < 5000) return;
        g_topSitesAt = NowMs();
    }
    double started = NowMs();
    for (const auto& root : DiaUserDataRoots()) {
        std::vector<TopSite> found;
        if (!ReadTopSites(DiaProfileDir(root), found)) continue;
        Log("top sites: %zu read in %.0f ms", found.size(), NowMs() - started);
        {
            std::lock_guard<std::mutex> lk(g_topSitesMx);
            g_topSites = std::move(found);
        }
        if (changed) g_topSitesChanged = true;
        return PostTopSitesReady();
    }
    Log("top sites: couldn't read the history");
}

// Hands `url` to Dia's own launch handler the way a second `Dia.exe <url>` does (Windows App SDK AppInstance
// redirection, see newtab_url.h), but from inside Dia: no second Dia.exe to start (that takes ~0.5 s,
// loading Swift, ArcCore, crashpad and Sentry just to pass the URL on). This is Dia's path, so the
// new tab opens like an external link. (Chromium's own way, ProcessSingleton's WM_COPYDATA, won't do: Dia 1.13
// answers it and opens nothing; 1.12 flashed white.) False when the request couldn't be queued: the caller starts Dia.exe.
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
// site: a site's search template to use in place of the default search engine's; search: never an address.
static void OpenInNewTabDirect(const std::wstring& rawInput, const std::wstring& site = L"", bool search = false) {
    std::wstring trimmed = newtab::Trim(rawInput);
    if (trimmed.empty()) return;
    std::thread([trimmed, site, search] {
        HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        try {
            std::wstring searchTpl = site.empty() ? DiaDefaultSearchTemplate() : site;
            std::wstring url = search ? newtab::FormatSearchUrl(searchTpl, trimmed)
                                      : newtab::ResolveCommandBarInput(trimmed, searchTpl);
            if (url.empty()) {
                if (SUCCEEDED(co)) CoUninitialize();
                return;
            }
            wchar_t exeBuf[MAX_PATH * 2] = {};
            DWORD exeLen = GetModuleFileNameW(nullptr, exeBuf, (DWORD)std::size(exeBuf));
            std::wstring exePath(exeBuf, exeLen);
            std::wstring folder = exePath.substr(0, exePath.find_last_of(L'\\'));
            std::wstring cmd = L"\"" + exePath + L"\" \"" + url + L"\"";
            if (RedirectLaunchToSelf(exePath, url)) {
                Log("floating new tab: opened via AppInstance redirect");
            } else {  // a second Dia.exe passes it on and exits (~0.5 s)
                STARTUPINFOW si{sizeof(si)};
                PROCESS_INFORMATION pi{};
                BOOL created = CreateProcessW(exePath.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                                              nullptr, folder.c_str(), &si, &pi);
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

static std::vector<std::wstring> RowTexts(const mux::DependencyObject& row) {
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
    return texts;
}

// The row that asks Dia's chat what was typed: Dia's to open, it's neither an address nor a search.
static bool IsChatRow(const mux::DependencyObject& row) {
    bool first = true;
    for (auto const& t : RowTexts(row)) {
        if (t.size() == 1 && (uint16_t)t[0] >= 0xE000) continue;  // an icon
        if (!std::exchange(first, false) && newtab::IsChatLabel(t)) return true;  // (the first is what was typed)
    }
    return false;
}

// Extracts the target URL or query from a suggestion row inside CommandBarContainerRoot.
// Sets isSwitchToTab=true when the row is a "Switch to tab" action (which Dia should handle natively).
static std::wstring ExtractSuggestionRowDestination(const mux::DependencyObject& row, bool& isSwitchToTab) {
    isSwitchToTab = false;
    if (!row) return L"";
    std::vector<std::wstring> texts = RowTexts(row);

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

static void DismissPopoverAndOpen(const std::wstring& destination, const std::wstring& site = L"", bool search = false) {
    Log("floating new tab: submit (%zu chars%s)", destination.size(), site.empty() ? "" : ", site search");
    ResetNewTabMode();
    SendKeys({{VK_ESCAPE, true}, {VK_ESCAPE, false}});
    OpenInNewTabDirect(destination, site, search);
}

// ---------------------------------------------------------------- Site search with Tab
// As in Arc: type a site's name or shortcut in the floating bar and it offers "Ask ChatGPT  Tab". Tab empties
// the box and what you type next is searched for there; Backspace in the empty box goes back.
struct SiteSearch {
    winrt::weak_ref<muxc::RichEditBox> box;
    newtab::Site site;     // offered, or searched when on
    bool on = false;
    muxc::Border hint{nullptr};  // on the right of the box: the offer, then the site's name
    muxc::TextBlock label{nullptr};
    muxc::Border key{nullptr};
    winrt::weak_ref<mux::FrameworkElement> host;  // the text's area, kept clear of the hint while on
    mux::Thickness hostMargin{};
    winrt::hstring placeholder;
    winrt::weak_ref<muxc::TextBlock> button;  // the send button's words: Dia would name its own search engine
    winrt::hstring buttonText;                // what Dia last wanted there
    int64_t buttonToken = 0;
    // Dia's suggestions are for its own search engine, not the site: kept away while on.
    winrt::weak_ref<mux::FrameworkElement> suggestions, bar;
    int64_t suggestionsToken = 0;
    mux::VerticalAlignment barAlign = mux::VerticalAlignment::Stretch;
    // Nor is the address Dia fills in after what you type ("red" + "dit.com"): taken out again while on.
    std::wstring text;      // the box's text as last seen, and since when
    double textAt = -1e9;
    std::wstring filled;    // the last text with something filled in
    std::wstring typed;     // what it was last taken out after, and how often in a row
    int stripped = 0;
    bool stripping = false;
    std::wstring clean;     // the box's text without it
    unsigned masked = 0;    // it's kept out of sight until it's gone (counted up)
    winrt::weak_ref<mux::FrameworkElement> icon, image;  // Dia's, which would follow what's filled in, and ours over it
    double iconOpacity = 1;
    muxc::Border iconOver{nullptr};
};
static thread_local SiteSearch t_site;
static thread_local std::vector<winrt::weak_ref<muxc::RichEditBox>> t_siteBoxes;
static std::atomic<bool> g_siteOn{false};
static std::atomic<bool> g_siteEmpty{false};  // searching a site, nothing typed yet (for the key hook)

static void EndSiteSearch() {
    g_siteOn = g_siteEmpty = false;
    auto s = std::move(t_site);
    t_site = {};
    try {
        if (s.on) {
            if (auto b = s.button.get()) {
                b.UnregisterPropertyChangedCallback(muxc::TextBlock::TextProperty(), s.buttonToken);
                b.Text(s.buttonText);
            }
            if (auto l = s.suggestions.get()) {
                l.UnregisterPropertyChangedCallback(mux::UIElement::VisibilityProperty(), s.suggestionsToken);
                l.Visibility(mux::Visibility::Visible);
            }
            if (auto b = s.bar.get()) b.VerticalAlignment(s.barAlign);
            if (auto h = s.host.get()) h.Margin(s.hostMargin);
            if (auto b = s.box.get()) {
                b.PlaceholderText(s.placeholder);
                if (s.masked) b.Clip(nullptr);
            }
            if (auto i = s.icon.get()) i.Opacity(s.iconOpacity);
            if (auto i = s.image.get()) i.Opacity(s.iconOpacity);
            if (s.iconOver) {
                auto parent = muxm::VisualTreeHelper::GetParent(s.iconOver).try_as<muxc::Panel>();
                uint32_t at;
                if (parent && parent.Children().IndexOf(s.iconOver, at)) parent.Children().RemoveAt(at);
            }
        }
        if (s.hint) {
            auto parent = muxm::VisualTreeHelper::GetParent(s.hint).try_as<muxc::Panel>();
            uint32_t i;
            if (parent && parent.Children().IndexOf(s.hint, i)) parent.Children().RemoveAt(i);
        }
    } catch (...) {
    }
}

// What was typed, without the rest of an address Dia fills in, selected, after it ("youtube" + ".com").
static std::wstring TypedPart(const muxc::RichEditBox& box) {
    std::wstring text = ReadQueryText(box);
    auto sel = box.Document().Selection();
    int from = (std::min)(sel.StartPosition(), sel.EndPosition()), to = (std::max)(sel.StartPosition(), sel.EndPosition());
    if (from > 0 && to > from && from < (int)text.size() && to >= (int)newtab::Trim(text).size()) text.resize(from);
    return text;
}

static double BoxTextLeft(const muxc::RichEditBox& box);
static std::wstring NoLineEnd(std::wstring s) {
    while (!s.empty() && (s.back() == L'\r' || s.back() == L'\n')) s.pop_back();
    return s;
}

static void Unmask(const muxc::RichEditBox& box) {
    if (!t_site.masked) return;
    t_site.masked = 0;
    box.Clip(nullptr);
}

// The text has changed and isn't drawn yet. What Dia fills in is gone a moment later, but would flash with each
// letter: only what was there before is shown until then.
static void MaskFilledIn(const muxc::RichEditBox& box) {
    if (!t_site.on || t_site.box.get() != box) return;
    std::wstring text = NoLineEnd(ReadQueryText(box));
    auto& clean = t_site.clean;
    bool filled = !clean.empty() && text.size() >= clean.size() + 2 &&
                  _wcsnicmp(text.c_str(), clean.c_str(), clean.size()) == 0 && t_site.stripped <= 3;
    if (!filled) {
        clean = text;
        return Unmask(box);
    }
    muxc::TextBlock words;
    words.FontFamily(box.FontFamily());
    words.FontSize(box.FontSize());
    words.FontWeight(box.FontWeight());
    words.Text(clean);
    words.Measure({100000, 1000});
    double right = BoxTextLeft(box) + words.DesiredSize().Width + 1;
    if (right > box.ActualWidth()) return;  // (scrolled along)
    muxm::RectangleGeometry shown;
    shown.Rect({-20, -20, (float)(right + 20), (float)(box.ActualHeight() + 40)});
    box.Clip(shown);
    static thread_local unsigned count = 0;
    if (!++count) count = 1;
    t_site.masked = count;
    AfterFrames(20, [id = count, weak = winrt::make_weak(box)] {  // (whatever happens, not for long)
        if (auto b = weak.get(); b && t_site.masked == id) Unmask(b);
    });
}

static void StripFilledIn(const muxc::RichEditBox& box) {
    if (t_site.stripping) return;
    std::wstring text = ReadQueryText(box);
    double now = NowMs();
    if (text != t_site.text) t_site.text = text, t_site.textAt = now;
    std::wstring typed = TypedPart(box);
    // (Selected by you, the text was there already.)
    if (typed.size() >= text.size()) {  // nothing filled in (pasted, say)
        t_site.clean = NoLineEnd(text);
        return Unmask(box);
    }
    if (now - t_site.textAt > 150) return;
    t_site.filled = text;
    if (typed != t_site.typed) t_site.typed = typed, t_site.stripped = 0;
    if (++t_site.stripped > 3) return Unmask(box);  // (Dia insists: no tug of war)
    // Deleted as you would, so that Dia doesn't fill it in again; it does when the text is changed behind its back.
    bool held = (GetAsyncKeyState(VK_SHIFT) | GetAsyncKeyState(VK_CONTROL) | GetAsyncKeyState(VK_MENU)) & 0x8000;
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    if (!held && t_site.stripped < 3 && pid == GetCurrentProcessId()) return SendKeys({{VK_DELETE, true}, {VK_DELETE, false}});
    t_site.stripping = true;
    try {
        box.Document().Selection().SetText(winrt::Microsoft::UI::Text::TextSetOptions::None, L"");
    } catch (...) {
    }
    t_site.stripping = false;
    t_site.text = ReadQueryText(box);
    t_site.textAt = NowMs();
}

// What to search the site for.
static std::wstring SiteQuery(const muxc::RichEditBox& box) {
    std::wstring text = ReadQueryText(box);
    return newtab::Trim(!text.empty() && text == t_site.filled ? TypedPart(box) : text);
}

static bool MakeSiteHint(const muxc::RichEditBox& box) {
    if (t_site.hint) return true;
    muxc::Grid area{nullptr};
    for (auto d = muxm::VisualTreeHelper::GetParent(box); d && !area; d = muxm::VisualTreeHelper::GetParent(d))
        if (auto g = d.try_as<muxc::Grid>(); g && g.Name() == L"QueryInputArea") area = g;
    if (!area) return false;
    muxc::TextBlock label, tab;
    for (auto const& t : {label, tab}) {
        t.Foreground(box.Foreground());
        t.FontSize(12);
        t.VerticalAlignment(mux::VerticalAlignment::Center);
    }
    label.Opacity(0.65);
    tab.Text(L"Tab");
    tab.Opacity(0.8);
    muxc::Border key;
    key.Child(tab);
    key.Padding({6, 1, 6, 2});
    key.Margin({8, 0, 0, 0});
    key.CornerRadius({4, 4, 4, 4});
    key.Background(muxm::SolidColorBrush({0x38, 0x80, 0x80, 0x80}));
    key.VerticalAlignment(mux::VerticalAlignment::Center);
    muxc::StackPanel row;
    row.Orientation(muxc::Orientation::Horizontal);
    row.Children().Append(label);
    row.Children().Append(key);
    muxc::Border hint;
    hint.Child(row);
    hint.Height(24);
    hint.Padding({8, 0, 0, 0});
    hint.Margin({0, 4, 36, 0});  // (left of Dia's clear button, level with the text)
    hint.CornerRadius({6, 6, 6, 6});
    hint.HorizontalAlignment(mux::HorizontalAlignment::Right);
    hint.VerticalAlignment(mux::VerticalAlignment::Top);
    hint.IsHitTestVisible(false);
    if (auto n = area.ColumnDefinitions().Size()) muxc::Grid::SetColumnSpan(hint, (int)n);
    area.Children().Append(hint);
    t_site.hint = hint;
    t_site.label = label;
    t_site.key = key;
    return true;
}

// The offer beside the text: "Search YouTube  Tab", or "Ask Dia  Tab"; chosen, it's a filled label without the key.
static void PaintHint(const std::wstring& text, bool chosen) {
    auto& s = t_site;
    if (s.label.Text() != text) s.label.Text(text);
    s.label.Opacity(chosen ? 0.9 : 0.65);
    s.key.Visibility(chosen ? mux::Visibility::Collapsed : mux::Visibility::Visible);
    s.hint.Padding({8, 0, chosen ? 8.0 : 0.0, 0});
    s.hint.Background(chosen ? muxm::SolidColorBrush({0x38, 0x80, 0x80, 0x80}) : nullptr);
    s.hint.Visibility(mux::Visibility::Visible);
}

static void RefreshSiteSearch() {
    auto box = t_site.box.get();
    if (!box || !BarOpen()) return;
    if (t_site.on) {
        StripFilledIn(box);
        g_siteEmpty = newtab::Trim(ReadQueryText(box)).empty();
        return;
    }
    auto mine = DiaShortcuts();
    auto site = g_newTabClearOnOpen.load() ? nullptr : newtab::MatchSite(TypedPart(box), mine);
    if (!site) {
        t_site.site = {};
        // No site: Tab is for Dia's chat. (Not for the address the Ctrl+L bar opens with.)
        std::wstring text = newtab::Trim(ReadQueryText(box));
        bool typed = !text.empty() && !g_newTabClearOnOpen.load() && (InNewTabMode() || t_page.start || t_page.changed);
        if (typed && MakeSiteHint(box)) PaintHint(L"Ask Dia", g_chatPicked.load());
        else if (t_site.hint) t_site.hint.Visibility(mux::Visibility::Collapsed);
        return;
    }
    if (!MakeSiteHint(box)) return;
    t_site.site = *site;
    PaintHint((site->ask ? L"Ask " : L"Search ") + site->name, false);
}

// ---------------------------------------------------------------- Top and recent sites
// While nothing is typed, the floating bar lists them where Dia's suggestions come once you type: rows of ours in
// Dia's own card, which grows around them. Up and Down pick one, Enter or a click opens it in the new tab.
struct TopSiteRows {
    muxc::StackPanel panel{nullptr};
    std::vector<std::wstring> urls, tabs;  // tabs: the title of the open tab to switch to, or empty
    std::vector<bool> whole;
    std::vector<winrt::weak_ref<muxc::UserControl>> tiles;  // or the pinned icon to switch to
    int selected = -1, hovered = -1, pressed = -1;
    winrt::weak_ref<mux::FrameworkElement> layout;  // made taller by us
    // Dia's own suggestions, in the same place (for the address Ctrl+L starts with): kept away meanwhile.
    winrt::weak_ref<mux::UIElement> list;
    int64_t listToken = 0;
    bool listShown = false;  // Dia wants them seen
};
static muxc::UserControl OpenTabTitled(const mux::XamlRoot& root, const std::wstring& title);
static void SwitchToTab(const mux::XamlRoot& root, const std::wstring& title);
static std::vector<muxc::UserControl> DockTiles(const mux::XamlRoot& root);
static bool InSidebarView(const mux::FrameworkElement& el);
static thread_local TopSiteRows t_rows;
static std::atomic<bool> g_topSitesShown{false}, g_topSitePicked{false};  // (for the key hook)

static void HideTopSites() {
    g_topSitesShown = g_topSitePicked = false;
    auto r = std::move(t_rows);
    t_rows = {};
    try {
        if (auto l = r.layout.get()) l.ClearValue(mux::FrameworkElement::MinHeightProperty());
        if (auto l = r.list.get()) {
            l.UnregisterPropertyChangedCallback(mux::UIElement::VisibilityProperty(), r.listToken);
            if (r.listShown) l.Visibility(mux::Visibility::Visible);
        }
        if (!r.panel) return;
        // Out of sight now, out of the tree a little later: a row taken away while WinUI is still handling the
        // pointer on it crashes Dia.
        r.panel.IsHitTestVisible(false);
        r.panel.Visibility(mux::Visibility::Collapsed);
        AfterFrames(3, [panel = r.panel] {
            auto parent = muxm::VisualTreeHelper::GetParent(panel).try_as<muxc::Panel>();
            uint32_t i;
            if (parent && parent.Children().IndexOf(panel, i)) parent.Children().RemoveAt(i);
        });
    } catch (...) {
    }
}

static void PaintTopSites() {
    if (!t_rows.panel) return;
    bool light = t_rows.panel.ActualTheme() == mux::ElementTheme::Light;
    uint8_t c = light ? 0 : 255;
    int i = 0;
    for (auto const& row : t_rows.panel.Children()) {
        uint8_t a = i == t_rows.selected ? (light ? 0x24 : 0x30) : i == t_rows.hovered ? 0x12 : 0;
        auto border = row.as<muxc::Border>();
        border.Background(muxm::SolidColorBrush({a, c, c, c}));  // (clear, not none: it takes clicks)
        border.Child().as<muxc::Grid>().Children().GetAt(4).Opacity(i == t_rows.selected || i == t_rows.hovered ? 0.8 : 0);
        i++;
    }
}

// Dia may hold its popover at the height it worked out without our rows: then we make room.
static void FitTopSites() {
    if (!t_rows.panel || t_rows.layout.get()) return;
    mux::FrameworkElement card{nullptr}, layout{nullptr};
    for (mux::DependencyObject d = t_rows.panel; d && !layout; d = muxm::VisualTreeHelper::GetParent(d))
        if (auto fe = d.try_as<mux::FrameworkElement>()) {
            if (fe.Name() == L"CommandBarCard") card = fe;
            if (fe.Name() == L"PopoverLayoutRoot") layout = fe;
        }
    auto grid = muxm::VisualTreeHelper::GetParent(t_rows.panel).try_as<muxc::Grid>();
    if (!card || !layout || !grid) return;
    double need = 24;  // (the card's padding)
    for (auto const& r : grid.RowDefinitions()) need += r.ActualHeight();
    bool grew = layout.ActualHeight() >= need - 1;
    Log("top sites: %d rows, bar %.0f high, needs %.0f%s", (int)t_rows.urls.size(), layout.ActualHeight(), need, grew ? "" : ": made taller");
    if (grew) return;
    layout.MinHeight(need);
    t_rows.layout = winrt::make_weak(layout);
}

static void ShowDressedBar();
static unsigned HideDressedBar();
static bool DressedBarIs(unsigned id);
// From the Ctrl+L bar, in the tab you're on: Dia opens what's in its box on Enter, so the address goes there. Out
// of sight, as it's Dia's suggestions for that address that would show.
static void OpenInThisTab(const std::wstring& url) {
    auto box = t_site.box.get();
    if (!box || !g_pageBar.load() || t_page.done) return;
    Log("page bar: open (%zu chars)", url.size());
    t_page.done = true;
    EndSiteSearch();
    HideTopSites();
    if (t_page.start) box.Focus(mux::FocusState::Programmatic);  // (a click on the button took it)
    unsigned id = t_page.start ? 0 : HideDressedBar();
    box.Document().SetText(winrt::Microsoft::UI::Text::TextSetOptions::None, url);
    box.Document().Selection().SetRange((int)url.size(), (int)url.size());
    AfterFrames(8, [layout = t_page.layout] {
        auto l = layout.get();
        if (!l || !l.IsLoaded() || l.Visibility() != mux::Visibility::Visible) return;
        DWORD pid = 0;
        GetWindowThreadProcessId(GetForegroundWindow(), &pid);
        if (pid == GetCurrentProcessId()) SendKeys({{VK_RETURN, true}, {VK_RETURN, false}});
    });
    AfterFrames(60, [id] {
        if (DressedBarIs(id)) ShowDressedBar();  // (still open: something went wrong, don't leave it unseen)
    });
}

// The tabs pinned as icons above the list have no title anywhere, only their icon: a site whose icon is the same
// as one of them is that tab.
static thread_local std::map<std::wstring, winrt::weak_ref<muxc::UserControl>> t_siteTiles;  // as last found, by address

static void SetRowTile(size_t i, const muxc::UserControl& tile) {
    if (!t_rows.panel || i >= t_rows.tiles.size() || !t_rows.tabs[i].empty()) return;
    t_rows.tiles[i] = tile ? winrt::make_weak(tile) : winrt::weak_ref<muxc::UserControl>{};
    auto cells = t_rows.panel.Children().GetAt((uint32_t)i).as<muxc::Border>().Child().as<muxc::Grid>().Children();
    cells.GetAt(1).as<muxc::TextBlock>().MaxWidth(tile ? 360 : 430);
    cells.GetAt(3).as<muxc::TextBlock>().Text(tile ? L"Switch to tab" : L"");
}

static winrt::fire_and_forget MatchDockTiles(int tries) {
    try {
        auto panel = t_rows.panel;
        if (!panel || !panel.XamlRoot()) co_return;
        auto pixels = [](mux::UIElement el) -> wf::IAsyncOperation<winrt::Windows::Storage::Streams::IBuffer> {
            muxm::Imaging::RenderTargetBitmap shot;
            co_await shot.RenderAsync(el);
            co_return co_await shot.GetPixelsAsync();
        };
        auto bytes = [](const winrt::Windows::Storage::Streams::IBuffer& b) {
            return b ? std::vector<uint8_t>(b.data(), b.data() + b.Length()) : std::vector<uint8_t>{};
        };
        std::vector<muxc::UserControl> tiles;
        std::vector<std::vector<uint8_t>> tileIcons;
        for (auto const& tile : DockTiles(panel.XamlRoot())) {
            auto img = FindVisual(tile, [](const mux::DependencyObject& d) {
                auto i = d.try_as<muxc::Image>();
                return i && i.Source() && i.ActualWidth() >= 8 && ShownOnScreen(i);
            }).try_as<muxc::Image>();
            if (!img) continue;
            tileIcons.push_back(bytes(co_await pixels(img)));
            tiles.push_back(tile);
        }
        if (tiles.empty() || t_rows.panel != panel) co_return;
        std::vector<std::vector<double>> diff;
        bool blank = false;
        for (uint32_t r = 0; r < panel.Children().Size(); r++) {
            diff.emplace_back();
            if (t_rows.panel != panel) co_return;
            if (!t_rows.whole[r] || !t_rows.tabs[r].empty()) continue;
            auto img = panel.Children().GetAt(r).as<muxc::Border>().Child().as<muxc::Grid>().Children().GetAt(0).try_as<muxc::Image>();
            if (!img) continue;
            auto icon = bytes(co_await pixels(img));
            if (newtab::IconDifference(icon, icon) == 255) blank = true;  // (not loaded yet)
            for (auto const& t : tileIcons) diff.back().push_back(newtab::IconDifference(icon, t));
        }
        if (t_rows.panel != panel) co_return;  // (closed, or typing began)
        if (blank && tries > 1) {
            AfterFrames(6, [tries] { MatchDockTiles(tries - 1); });
            co_return;
        }
        auto pairs = newtab::PairIcons(diff, 16);
        std::string scores;
        for (size_t r = 0; r < pairs.size(); r++) {
            if (diff[r].empty()) continue;
            char s[32];
            sprintf_s(s, " %.0f%s", *std::min_element(diff[r].begin(), diff[r].end()), pairs[r] >= 0 ? "=" : "");
            scores += s;
            auto tile = pairs[r] >= 0 ? tiles[pairs[r]] : muxc::UserControl{nullptr};
            SetRowTile(r, tile);
            if (tile) t_siteTiles[t_rows.urls[r]] = winrt::make_weak(tile);
            else t_siteTiles.erase(t_rows.urls[r]);
        }
        Log("top sites: %zu pinned icons, closest%s", tiles.size(), scores.c_str());
    } catch (winrt::hresult_error const& e) {
        Log("top sites: pinned icons 0x%08lx", (unsigned long)e.code());
    } catch (...) {
    }
}

static void HideSite(int index) {
    if (!t_rows.panel || index < 0 || index >= (int)t_rows.urls.size()) return;
    std::wstring host, path;
    newtab::SplitUrl(t_rows.urls[index], host, path);
    t_rows.panel.Children().GetAt((uint32_t)index).Opacity(0.4);  // (until the list is read again)
    std::thread([host] {
        try {
            {
                std::ofstream file(HiddenSitesFile(), std::ios::app);
                file << winrt::to_string(host) << "\n";
                if (!file.flush()) return Log("top sites: couldn't write hidden-sites.txt");
            }
            Log("top sites: one hidden");
            {
                std::lock_guard<std::mutex> lk(g_topSitesMx);
                g_topSitesAt = -1e9;
            }
            HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            RefreshTopSites(true);
            if (SUCCEEDED(co)) CoUninitialize();
        } catch (...) {
        }
    }).detach();
}

static void OpenTopSite(int index) {
    if (!t_rows.panel || index < 0 || index >= (int)t_rows.urls.size()) return;
    std::wstring url = t_rows.urls[index], tab = t_rows.tabs[index];
    auto root = t_rows.panel.XamlRoot();
    bool page = !InNewTabMode();
    auto tile = t_rows.tiles[index].get();
    if (tile && !(tile.IsLoaded() && tile.XamlRoot() == root && InSidebarView(tile))) tile = nullptr;
    if (!tile && (tab.empty() || !OpenTabTitled(root, tab))) return page ? OpenInThisTab(url) : DismissPopoverAndOpen(url);
    auto layout = page ? t_page.layout : t_newTabLayout;
    if (page) EndSiteSearch(), HideTopSites(), t_page.done = true;
    else ResetNewTabMode();
    SendKeys({{VK_ESCAPE, true}, {VK_ESCAPE, false}});
    auto pinned = tile ? winrt::make_weak(tile) : winrt::weak_ref<muxc::UserControl>{};
    AfterFrames(8, [weak = winrt::make_weak(root), layout, tab, pinned] {  // (once the bar is gone)
        auto l = layout.get();
        bool open = l && l.IsLoaded() && l.Visibility() == mux::Visibility::Visible;
        if (open) SendKeys({{VK_ESCAPE, true}, {VK_ESCAPE, false}});  // (with an address in it, it may take two)
        AfterFrames(open ? 8 : 1, [weak, tab, pinned] {
            if (tab.empty()) {
                auto t = pinned.get();
                if (!t || !t.IsLoaded() || !Media_TapTab(winrt::get_abi(t))) Log("top sites: the pinned tab is gone");
            } else if (auto r = weak.get()) SwitchToTab(r, tab);
        });
    });
}

constexpr int kHidePressed = 1000;  // TopSiteRows::pressed for a row's x: this + the row

static muxc::Border TopSiteRow(const TopSite& site, bool open, int index, const muxm::Brush& ink) {
    muxc::Grid cells;
    for (auto width : {mux::GridLength{26, mux::GridUnitType::Pixel}, mux::GridLength{0, mux::GridUnitType::Auto},
                       mux::GridLength{1, mux::GridUnitType::Star}, mux::GridLength{0, mux::GridUnitType::Auto},
                       mux::GridLength{30, mux::GridUnitType::Pixel}}) {
        muxc::ColumnDefinition col;
        col.Width(width);
        cells.ColumnDefinitions().Append(col);
    }
    mux::FrameworkElement icon{nullptr};
    if (site.icon) {
        muxm::Imaging::BitmapImage bmp;
        bmp.DecodePixelWidth(32);
        bmp.SetSourceAsync(site.icon.CloneStream());
        muxc::Image img;
        img.Source(bmp);
        icon = img;
    } else {
        muxc::FontIcon globe;
        globe.Glyph(L"\uE774");
        globe.FontSize(16);
        globe.Foreground(ink);
        globe.Opacity(0.7);
        icon = globe;
    }
    icon.Width(16);
    icon.Height(16);
    icon.HorizontalAlignment(mux::HorizontalAlignment::Left);
    icon.VerticalAlignment(mux::VerticalAlignment::Center);
    cells.Children().Append(icon);
    muxc::TextBlock title, address, tab;
    for (auto const& t : {title, address, tab}) {
        t.Foreground(ink);
        t.FontSize(14);
        t.TextTrimming(mux::TextTrimming::CharacterEllipsis);
        t.TextWrapping(mux::TextWrapping::NoWrap);
        t.VerticalAlignment(mux::VerticalAlignment::Center);
        cells.Children().Append(t);
    }
    title.Text(site.title);
    title.FontWeight({600});
    title.MaxWidth(open ? 360 : 430);
    muxc::Grid::SetColumn(title, 1);
    address.Text(L" \u2014 " + newtab::ShownAddress(site.url));
    address.Opacity(0.55);
    muxc::Grid::SetColumn(address, 2);
    tab.Text(open ? L"Switch to tab" : L"");
    tab.FontSize(12);
    tab.Opacity(0.7);
    tab.Margin({12, 0, 0, 0});
    muxc::Grid::SetColumn(tab, 3);
    // The x that hides the site, shown on the row you're on (PaintTopSites).
    muxc::FontIcon cross;
    cross.Glyph(L"\uE711");
    cross.FontSize(11);
    cross.Foreground(ink);
    muxc::Border hide;
    hide.Child(cross);
    hide.Width(24);
    hide.Height(24);
    hide.CornerRadius({6, 6, 6, 6});
    hide.HorizontalAlignment(mux::HorizontalAlignment::Right);
    hide.VerticalAlignment(mux::VerticalAlignment::Center);
    hide.Background(muxm::SolidColorBrush({0, 0, 0, 0}));  // (clear, not none: it takes clicks)
    hide.Opacity(0);
    muxc::ToolTipService::SetToolTip(hide, winrt::box_value(L"Don't suggest this site"));
    muxc::Grid::SetColumn(hide, 4);
    cells.Children().Append(hide);
    auto shade = [](wf::IInspectable const& s, uint8_t alpha) {
        auto b = s.as<muxc::Border>();
        uint8_t c = b.ActualTheme() == mux::ElementTheme::Light ? 0 : 255;
        b.Background(muxm::SolidColorBrush({alpha, c, c, c}));
    };
    hide.PointerEntered([shade](auto&& s, auto&&) { shade(s, 0x24); });
    hide.PointerExited([shade, index](auto&& s, auto&&) {
        shade(s, 0);
        if (t_rows.pressed == kHidePressed + index) t_rows.pressed = -1;
    });
    hide.PointerPressed([index](wf::IInspectable const& s, mux::Input::PointerRoutedEventArgs const& e) {
        try {
            if (!BarOpen() || !e.GetCurrentPoint(s.as<mux::UIElement>()).Properties().IsLeftButtonPressed()) return;
            e.Handled(true);  // (or the row would open)
            t_rows.pressed = kHidePressed + index;
        } catch (...) {
        }
    });
    hide.PointerReleased([index](auto&&, mux::Input::PointerRoutedEventArgs const& e) {
        try {
            if (t_rows.pressed != kHidePressed + index) return;
            t_rows.pressed = -1;
            e.Handled(true);
            AfterFrames(1, [index, panel = winrt::make_weak(t_rows.panel)] {
                if (auto p = panel.get(); p && p == t_rows.panel) HideSite(index);
            });
        } catch (...) {
        }
    });
    muxc::Border row;
    row.Child(cells);
    row.Height(40);
    row.Padding({8, 0, 8, 0});
    row.CornerRadius({8, 8, 8, 8});
    row.PointerEntered([index](auto&&, auto&&) { t_rows.hovered = index, PaintTopSites(); });
    row.PointerExited([index](auto&&, auto&&) {
        if (t_rows.pressed == index) t_rows.pressed = -1;
        if (t_rows.hovered == index) t_rows.hovered = -1, PaintTopSites();
    });
    row.PointerPressed([index](wf::IInspectable const& s, mux::Input::PointerRoutedEventArgs const& e) {
        try {
            if (!BarOpen() || index >= (int)t_rows.urls.size()) return;
            if (!e.GetCurrentPoint(s.as<mux::UIElement>()).Properties().IsLeftButtonPressed()) return;
            e.Handled(true);
            t_rows.pressed = index;
        } catch (...) {
        }
    });
    // Opened once the click is over, never from inside it (see HideTopSites).
    row.PointerReleased([index](auto&&, mux::Input::PointerRoutedEventArgs const& e) {
        try {
            if (t_rows.pressed != index) return;
            t_rows.pressed = -1;
            e.Handled(true);
            AfterFrames(1, [index, panel = winrt::make_weak(t_rows.panel)] {
                if (auto p = panel.get(); p && p == t_rows.panel) OpenTopSite(index);
            });
        } catch (...) {
        }
    });
    return row;
}

static void RefreshTopSiteRows() {
    auto box = t_site.box.get();
    bool want = box && BarOpen() && !t_site.on && TopSitesOn() && (InNewTabMode() || !t_page.start);
    if (want) {
        std::wstring text = newtab::Trim(ReadQueryText(box));
        if (InNewTabMode()) {
            want = text.empty();
        } else {  // the page's address counts as nothing typed, until it's changed
            if (!text.empty() && !t_page.changed && text != t_page.address) {
                bool opening = NowMs() - t_page.openedAt < 400;
                if (opening && (t_page.address.empty() || text.find_first_of(L".:/") != std::wstring::npos)) t_page.address = text;
                else t_page.changed = true;
            }
            want = !t_page.done && (text.empty() || !t_page.changed);
        }
    }
    if (!want) return HideTopSites();
    if (t_rows.panel && g_topSitesChanged.exchange(false)) HideTopSites();  // (you hid one)
    if (t_rows.panel) return;  // (newer ones wait for the next time: the rows don't change under you)
    std::vector<TopSite> sites;
    {
        std::lock_guard<std::mutex> lk(g_topSitesMx);
        sites = g_topSites;
    }
    if (sites.empty()) return;
    muxc::Grid grid{nullptr};
    for (auto d = muxm::VisualTreeHelper::GetParent(box); d && !grid; d = muxm::VisualTreeHelper::GetParent(d))
        if (auto g = d.try_as<muxc::Grid>(); g && g.Name() == L"CommandBarContentGrid") grid = g;
    auto list = grid ? FindByName(grid, L"SuggestionsContent").try_as<mux::FrameworkElement>() : nullptr;
    if (!list) return;
    muxc::StackPanel panel;
    panel.Margin({0, 4, 0, 0});
    muxc::Grid::SetRow(panel, muxc::Grid::GetRow(list));
    if (auto n = grid.ColumnDefinitions().Size()) muxc::Grid::SetColumnSpan(panel, (int)n);
    int i = 0;
    for (auto const& site : sites) {
        bool open = !site.tabTitle.empty() && OpenTabTitled(box.XamlRoot(), site.tabTitle);
        panel.Children().Append(TopSiteRow(site, open, i++, box.Foreground()));
        t_rows.urls.push_back(site.url);
        t_rows.tabs.push_back(open ? site.tabTitle : L"");
        t_rows.whole.push_back(site.whole);
        t_rows.tiles.emplace_back();
    }
    t_rows.panel = panel;
    for (size_t r = 0; r < t_rows.urls.size(); r++)
        if (auto it = t_siteTiles.find(t_rows.urls[r]); it != t_siteTiles.end() && t_rows.whole[r])
            if (auto t = it->second.get(); t && t.IsLoaded() && t.XamlRoot() == box.XamlRoot() && InSidebarView(t)) SetRowTile(r, t);
    AfterFrames(4, [] { MatchDockTiles(5); });
    panel.SizeChanged([](auto&&, auto&&) {
        AfterFrames(2, [] { FitTopSites(); });
    });
    grid.Children().Append(panel);
    t_rows.list = winrt::make_weak(list.as<mux::UIElement>());
    t_rows.listShown = list.Visibility() == mux::Visibility::Visible;
    list.Visibility(mux::Visibility::Collapsed);
    t_rows.listToken = list.RegisterPropertyChangedCallback(
        mux::UIElement::VisibilityProperty(), [](mux::DependencyObject const& d, auto&&) {
            auto l = d.try_as<mux::UIElement>();
            if (!l || !t_rows.panel || t_rows.list.get() != l || l.Visibility() != mux::Visibility::Visible) return;
            t_rows.listShown = true;
            l.Visibility(mux::Visibility::Collapsed);
        });
    PaintTopSites();
    g_topSitesShown = true;
}

static void MoveTopSite(int by) {
    if (!t_rows.panel) return;
    t_rows.selected = (std::clamp)(t_rows.selected + by, -1, (int)t_rows.urls.size() - 1);
    g_topSitePicked = t_rows.selected >= 0;
    PaintTopSites();
}

static void HookSiteSearch(const mux::FrameworkElement& qbox) {
    auto box = qbox.try_as<muxc::RichEditBox>();
    if (!box || t_site.box.get() == box) return;
    EndSiteSearch();
    t_site.box = winrt::make_weak(box);
    if (!FirstSeen(t_siteBoxes, box)) return;
    auto changed = [](auto&&, auto&&) {
        try {
            RefreshSiteSearch();
            RefreshTopSiteRows();
        } catch (...) {
        }
    };
    box.TextChanging([](muxc::RichEditBox const& b, auto&&) {
        try {
            MaskFilledIn(b);
        } catch (...) {
        }
    });
    box.TextChanged(changed);
    box.SelectionChanged(changed);  // (Dia selects what it filled in after it sets the text)
}

static void MoveSelection(int by) {
    WORD key = by < 0 ? VK_UP : VK_DOWN;
    for (int k = std::abs(by); k > 0; k--) SendKeys({{key, true}, {key, false}});
}

// Tab chose Dia's chat, until you type or move on: Enter asks it, also when Dia's suggestions change in between
// (which puts the selection back on the search).

struct ChatRow {
    muxc::ListViewBase list{nullptr};
    int rows = 0, at = -1, selected = -1;  // at: the row for Dia's chat
};
static ChatRow FindChatRow() {
    ChatRow r;
    auto box = t_site.box.get();
    if (!box) return r;
    for (auto h : FindNodes(L"SuggestionsListView")) {
        auto lv = Obj<muxc::ListViewBase>(h);
        if (!lv || lv.XamlRoot() != box.XamlRoot() || !ShownOnScreen(lv)) continue;
        r = {};
        r.list = lv;
        r.selected = lv.SelectedIndex();
        // (By its rows, not lv.Items(): the list is filled by Dia.)
        for (int i = 0; i < 30; i++) {
            auto row = lv.ContainerFromIndex(i);
            if (!row) break;
            r.rows++;
            if (IsChatRow(row)) {
                r.at = i;
                return r;
            }
        }
    }
    return r;
}

// Tab, with no site to search: chooses Dia's chat for what's typed, and moves to its row where Dia has one (it often
// has none: for a word or two it only offers searches and pages). False: nothing typed, the key is Dia's.
static bool PickChatRow() {
    auto box = t_site.box.get();
    if (!box || !BarOpen() || t_site.on || newtab::Trim(ReadQueryText(box)).empty()) return false;
    auto r = FindChatRow();
    g_newTabClearOnOpen = false;
    g_chatPicked = true;
    if (MakeSiteHint(box)) PaintHint(L"Ask Dia", true);
    Log("floating bar: Tab, chat chosen (row %d, from %d, %d rows)", r.at, r.selected, r.rows);
    if (r.at < 0) return true;
    MoveSelection(r.at - (std::max)(r.selected, 0));
    AfterFrames(6, [] {  // (there may have been none selected yet)
        if (!g_chatPicked.load() || !BarOpen()) return;
        if (auto n = FindChatRow(); n.at >= 0 && n.selected >= 0 && n.selected != n.at) MoveSelection(n.at - n.selected);
    });
    return true;
}

// Dia's own shortcut that sends what's typed to its chat, whatever it suggests. If it doesn't, the bar stays as it is:
// a search isn't what was asked for.
static void ForceChat() {
    auto box = t_site.box.get();
    if (!box) return;
    Log("floating bar: asking the chat (no row, Ctrl+Alt+Enter)");
    SendKeys({{VK_CONTROL, true}, {VK_MENU, true}, {VK_RETURN, true}, {VK_RETURN, false}, {VK_MENU, false}, {VK_CONTROL, false}});
    AfterFrames(40, [weak = winrt::make_weak(box), text = ReadQueryText(box)] {
        auto b = weak.get();
        if (b && b.IsLoaded() && ShownOnScreen(b) && ReadQueryText(b) == text) return Log("floating bar: the chat didn't open");
        Log("floating bar: the bar is gone, chat asked");
        g_chatPicked = false;
        if (InNewTabMode() && (!t_site.box.get() || t_site.box.get() == b)) ResetNewTabMode();
    });
}

// Enter, after Tab chose the chat: Dia's own Enter, once its row is the selected one.
static void SubmitToChat(int tries = 20) {
    if (!BarOpen()) {
        g_chatPicked = false;
        return;
    }
    auto r = FindChatRow();
    if (r.at >= 0 && r.selected == r.at) {
        g_chatPicked = false;
        Log("floating bar: asking the chat (row %d)", r.at);
        if (InNewTabMode()) ResetNewTabMode();
        return SendKeys({{VK_RETURN, true}, {VK_RETURN, false}});
    }
    if (tries <= 0) {
        Log("floating bar: couldn't reach the chat row (%d, at %d, %d rows)", r.at, r.selected, r.rows);
        return ForceChat();
    }
    if (r.at < 0) return ForceChat();
    if (tries % 4 == 0) MoveSelection(r.at - (std::max)(r.selected, 0));
    AfterFrames(2, [tries] {
        if (g_chatPicked.load()) SubmitToChat(tries - 1);
    });
}

// Tab in the floating bar. False when there's no site to search: the key is Dia's then.
static bool StartSiteSearch() {
    auto box = t_site.box.get();
    if (!box || !BarOpen()) return false;
    if (t_site.on) return true;
    g_newTabClearOnOpen = false;
    RefreshSiteSearch();
    if (t_site.site.url.empty() || !t_site.hint) return false;
    HideTopSites();  // (first: it brings Dia's suggestions back, which are then put away for the site)
    auto& s = t_site;
    s.on = true;
    g_newTabUserArrowed = false;
    s.placeholder = box.PlaceholderText();
    box.PlaceholderText((s.site.ask ? L"Ask " : L"Search ") + s.site.name + L"\u2026");
    PaintHint(s.site.name, true);
    mux::FrameworkElement top = box;
    for (mux::DependencyObject d = box; d; d = muxm::VisualTreeHelper::GetParent(d)) {
        auto fe = d.try_as<mux::FrameworkElement>();
        if (!fe) continue;
        if (fe.Name() == L"QueryTextBoxHost") {
            s.host = winrt::make_weak(fe);
            s.hostMargin = fe.Margin();
            s.hint.Measure({10000, 10000});
            auto m = s.hostMargin;
            m.Right += (std::max)(0.0, (double)s.hint.DesiredSize().Width - 24);  // (it ends left of the clear button)
            fe.Margin(m);
        }
        top = fe;
        if (fe.Name() == L"CommandBarContainerRoot") break;
    }
    auto icon = FindByName(top, L"QueryIcon").try_as<mux::FrameworkElement>();
    if (auto parent = icon ? muxm::VisualTreeHelper::GetParent(icon).try_as<muxc::Grid>() : nullptr) {
        muxc::FontIcon glass;
        glass.Glyph(L"\uE721");
        glass.FontSize(16);
        glass.Foreground(box.Foreground());
        glass.Opacity(0.7);
        muxc::Border over;
        over.Child(glass);
        over.Width(16);
        over.Height(16);
        over.Margin(icon.Margin());
        over.HorizontalAlignment(icon.HorizontalAlignment());
        over.VerticalAlignment(icon.VerticalAlignment());
        over.IsHitTestVisible(false);
        muxc::Grid::SetRow(over, muxc::Grid::GetRow(icon));
        muxc::Grid::SetColumn(over, muxc::Grid::GetColumn(icon));
        parent.Children().Append(over);
        s.iconOver = over;
        s.icon = winrt::make_weak(icon);
        s.iconOpacity = icon.Opacity();
        icon.Opacity(0);
        if (auto image = FindByName(top, L"QueryIconImage")) s.image = winrt::make_weak(image), image.Opacity(0);
    }
    if (auto button = FindByName(top, L"SubmitButtonText").try_as<muxc::TextBlock>()) {
        s.button = winrt::make_weak(button);
        s.buttonText = button.Text();
        s.buttonToken = button.RegisterPropertyChangedCallback(
            muxc::TextBlock::TextProperty(), [](mux::DependencyObject const& d, auto&&) {
                auto b = d.try_as<muxc::TextBlock>();
                if (!b || !t_site.on || b.Text() == t_site.site.name) return;
                t_site.buttonText = b.Text();
                b.Text(t_site.site.name);
            });
        button.Text(s.site.name);
    }
    if (auto list = FindByName(top, L"SuggestionsContent").try_as<mux::FrameworkElement>();
        list && list.Visibility() == mux::Visibility::Visible) {
        s.suggestions = winrt::make_weak(list);
        s.suggestionsToken = list.RegisterPropertyChangedCallback(
            mux::UIElement::VisibilityProperty(), [](mux::DependencyObject const& d, auto&&) {
                if (auto l = d.try_as<mux::UIElement>(); l && t_site.on && l.Visibility() == mux::Visibility::Visible)
                    l.Visibility(mux::Visibility::Collapsed);
            });
        list.Visibility(mux::Visibility::Collapsed);
        s.bar = winrt::make_weak(top);  // as tall as what's left in it, whatever room Dia keeps for them
        s.barAlign = top.VerticalAlignment();
        top.VerticalAlignment(mux::VerticalAlignment::Top);
    }
    ClearQueryText(box);
    g_siteOn = g_siteEmpty = true;
    Log("site search: on");
    return true;
}

// Backspace in the empty box: back to the ordinary bar.
static void LeaveSiteSearch() {
    auto box = t_site.box.get();
    if (!box || !t_site.on || !newtab::Trim(ReadQueryText(box)).empty()) return;
    EndSiteSearch();
    t_site.box = winrt::make_weak(box);
    RefreshTopSiteRows();
}

// The search a picked suggestion's words belong to: the site's, also when typed as "yt cats".
static std::wstring CurrentSiteTemplate(const mux::FrameworkElement& bar) {
    if (t_site.on) return t_site.site.url;
    auto qbox = FindQueryBoxInBar(bar);
    std::wstring query;
    auto mine = DiaShortcuts();
    auto site = qbox ? newtab::TypedShortcut(ReadQueryText(qbox), mine, query) : nullptr;
    return site ? site->url : L"";
}

static void OnCommandBarPopoverVisibility(const mux::FrameworkElement& layout) {
    bool vis = layout.Visibility() == mux::Visibility::Visible;
    if (!vis) {
        if (auto b = t_newTabServed.get(); b && FindCommandBarInLayout(layout) == b) t_newTabServed = nullptr;
        if (t_page.layout.get() == layout) ResetPageBar();
        if (t_newTabLayout.get() == layout) ResetNewTabMode();
    } else if (g_newTabMode.load() && FindCommandBarInLayout(layout)) {
        g_newTabLayoutVisible = true;
        t_newTabLayout = winrt::make_weak(layout);
    }
}

static void NoteCloseAsked(void* list);
static void HandleFloatingNewTabSubmit() {
    if (g_chatPicked.load() && !t_site.on) return SubmitToChat();
    if (!InNewTabMode() && g_pageBar.load() && t_site.box.get()) {  // Ctrl+L: a site's search or a picked row
        if (t_rows.selected >= 0) return OpenTopSite(t_rows.selected);
        if (t_site.on) {
            std::wstring text = SiteQuery(t_site.box.get());
            return OpenInThisTab(text.empty() ? newtab::SiteHome(t_site.site.url) : newtab::FormatSearchUrl(t_site.site.url, text));
        }
        return SendKeys({{VK_RETURN, true}, {VK_RETURN, false}});
    }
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
    if (t_rows.selected >= 0 && t_rows.selected < (int)t_rows.urls.size())
        return OpenTopSite(t_rows.selected);
    std::wstring dest;
    if (g_newTabUserArrowed.load() && !t_site.on) {  // (searching a site, the suggestions are hidden)
        if (auto row = SelectedSuggestionContainer(bar)) {
            bool isSwitch = IsChatRow(row);
            if (!isSwitch) dest = ExtractSuggestionRowDestination(row, isSwitch);
            if (isSwitch) {
                // Dia switches to the open tab, or asks its chat, itself.
                ResetNewTabMode();
                SendKeys({{VK_RETURN, true}, {VK_RETURN, false}});
                return;
            }
        }
    }
    if (!dest.empty()) return DismissPopoverAndOpen(dest, CurrentSiteTemplate(bar));
    if (auto qbox = FindQueryBoxInBar(bar)) dest = newtab::Trim(ReadQueryText(qbox));
    if (t_site.on) {
        std::wstring site = t_site.site.url;
        if (auto box = t_site.box.get()) dest = SiteQuery(box);
        if (dest.empty()) return DismissPopoverAndOpen(newtab::SiteHome(site));
        return DismissPopoverAndOpen(dest, site, true);
    }
    std::wstring query;
    auto mine = DiaShortcuts();
    if (auto site = newtab::TypedShortcut(dest, mine, query)) return DismissPopoverAndOpen(query, site->url, true);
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
        // Dia closes the bar by taking it out of the window, not by hiding it: what's known about it ends then.
        bar.Unloaded([weakBar](auto&&, auto&&) {
            try {
                auto b = weakBar.get();
                if (!b || b.IsLoaded()) return;  // (only moved)
                if (t_newTabServed.get() == b) t_newTabServed = nullptr;
                if (t_page.bar.get() == b) ResetPageBar();
            } catch (...) {
            }
        });
        // And may put the same one back.
        bar.Loaded([weakBar](auto&&, auto&&) {
            try {
                for (mux::DependencyObject d = weakBar.get(); d; d = muxm::VisualTreeHelper::GetParent(d))
                    if (auto fe = d.try_as<mux::FrameworkElement>(); fe && fe.Name() == L"PopoverLayoutRoot")
                        return PlaceCommandBar(fe);
            } catch (...) {
            }
        });
        bar.AddHandler(
            mux::UIElement::PointerPressedEvent(),
            winrt::box_value(mux::Input::PointerEventHandler([weakBar](wf::IInspectable const&,
                                                                       mux::Input::PointerRoutedEventArgs const& e) {
                try {
                    if (!InNewTabMode() && !(g_pageBar.load() && t_site.on)) return;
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
                        AfterFrames(1, [] { HandleFloatingNewTabSubmit(); });  // (not from inside the click)
                        return;
                    }
                    if (!rowItem || !InNewTabMode()) return;
                    bool isSwitch = IsChatRow(rowItem);
                    std::wstring dest = isSwitch ? L"" : ExtractSuggestionRowDestination(rowItem, isSwitch);
                    if (isSwitch) {
                        ResetNewTabMode();
                        return;  // Dia switches to the open tab, or asks its chat, itself.
                    }
                    if (dest.empty()) return;
                    rowItem.ReleasePointerCaptures();
                    e.Handled(true);
                    AfterFrames(1, [dest, site = CurrentSiteTemplate(barEl)] {
                        if (InNewTabMode()) DismissPopoverAndOpen(dest, site);
                    });
                } catch (...) {
                }
            })),
            true);
    }

    if (InNewTabMode()) {
        g_newTabLayoutVisible = true;
        t_newTabLayout = winrt::make_weak(layout);
        t_newTabServed = winrt::make_weak(bar);
        if (!t_site.box.get())
            if (auto qbox = FindQueryBoxInBar(bar)) {
                HookSiteSearch(qbox);
                RefreshTopSiteRows();  // (a box that opens empty sends no change)
            }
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

// Reads what the bar needs, off the UI thread (no disk I/O there): the search engine (Preferences JSON, cached
// 60 s), so Enter needn't, your site shortcuts and your top sites.
static void ReadForBar() {
    std::thread([] {
        HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        try { DiaDefaultSearchTemplate(); } catch (...) {}
        try { RefreshShortcuts(); } catch (...) {}
        try { RefreshTopSites(); } catch (...) {}
        if (SUCCEEDED(co)) CoUninitialize();
    }).detach();
}

// The Ctrl+L bar, centered like the new tab's: also called as it moves or grows while open.
static void HookPageBar(const mux::FrameworkElement& layout, const mux::FrameworkElement& bar) {
    if (InNewTabMode() || !FloatingNewTabOn() || !ArcWindowsOn() || t_newTabServed.get() == bar) return;
    if (!g_pageBar.load() || t_page.layout.get() != layout || t_page.bar.get() != bar) {
        ResetPageBar();
        EndSiteSearch();  // (Escape leaves the new tab's box and rows behind)
        HideTopSites();
        t_page.bar = winrt::make_weak(bar);
        t_page.layout = winrt::make_weak(layout);
        t_page.openedAt = NowMs();
        g_pageBar = true;
        ReadForBar();
    }
    if (t_page.done || t_site.box.get()) return;
    if (auto qbox = FindQueryBoxInBar(bar)) {
        HookSiteSearch(qbox);
        RefreshTopSiteRows();
    }
}

// The New Tab page's own box, while it has the cursor: Tab works there as in the Ctrl+L bar (a site's search, the
// row for Dia's chat), and what's picked opens in the same tab. All else is Dia's.
static void EnterStartPageBox(const mux::FrameworkElement& bar) {
    if (InNewTabMode() || !FloatingNewTabOn() || !bar.IsLoaded()) return;
    auto qbox = FindQueryBoxInBar(bar);
    if (!qbox) return;
    if (t_page.bar.get() != bar || t_page.done || !t_site.box.get()) {
        ResetPageBar();
        EndSiteSearch();
        HideTopSites();
        t_page.start = true;
        t_page.bar = t_page.layout = winrt::make_weak(bar);
        t_page.openedAt = NowMs();
        g_pageBar = true;
        ReadForBar();
        HookSiteSearch(qbox);
    }
    g_pageBar = true;
    g_siteOn = t_site.on;
}

void HookStartPageBoxes() {
    static thread_local unsigned long long t_rev = ~0ull;
    static thread_local std::vector<winrt::weak_ref<mux::FrameworkElement>> hooked;
    unsigned long long rev = Engine_TreeRevision();
    if (!FloatingNewTabOn() || rev == t_rev) return;
    t_rev = rev;
    for (auto h : FindNodes(L"CommandBarContainerRoot")) {
        auto bar = Obj<mux::FrameworkElement>(h);
        if (!bar || !bar.IsLoaded() || InPopover(bar)) continue;
        auto box = FindQueryBoxInBar(bar);
        if (!box || !FirstSeen(hooked, box)) continue;
        HookFloatingCommandBar(nullptr, bar);  // (clicks on its button, and its end)
        auto weak = winrt::make_weak(bar);
        box.GotFocus([weak](auto&&, auto&&) {
            try {
                if (auto b = weak.get(); b && !InPopover(b)) EnterStartPageBox(b);
            } catch (...) {
            }
        });
        box.LostFocus([weak](auto&&, auto&&) {
            try {
                auto b = weak.get();
                if (!b || !t_page.start || t_page.bar.get() != b) return;
                auto root = b.XamlRoot();
                auto now = root ? mux::Input::FocusManager::GetFocusedElement(root).try_as<mux::DependencyObject>() : nullptr;
                if (!now || !InsideOf(now, b)) g_pageBar = false;
            } catch (...) {
            }
        });
        if (box.as<muxc::Control>().FocusState() != mux::FocusState::Unfocused) EnterStartPageBox(bar);
    }
}

// The floating bar, Ctrl+T's or Ctrl+L's, is on screen.
bool CommandBarShowing() {
    for (auto h : FindNodes(L"CommandBarContainerRoot")) {
        auto bar = Obj<mux::FrameworkElement>(h);
        if (!bar || !bar.IsLoaded() || !ShownOnScreen(bar)) continue;
        for (mux::DependencyObject d = bar; d; d = muxm::VisualTreeHelper::GetParent(d))
            if (auto fe = d.try_as<mux::FrameworkElement>(); fe && fe.Name() == L"PopoverLayoutRoot") return true;
    }
    return false;
}

static bool HasVisibleCommandBarPopover() {
    for (auto h : FindNodes(L"PopoverLayoutRoot")) {
        auto l = Obj<mux::FrameworkElement>(h);
        if (l && l.Visibility() == mux::Visibility::Visible && FindCommandBarInLayout(l)) return true;
    }
    return false;
}

static bool EmptyRowHidden();
// The window in front shows a New Tab page: Dia has no bar to float over its own box there.
static bool OnNewTabPage() {
    for (auto h : FindNodes(L"CommandBarContainerRoot")) {
        auto bar = Obj<mux::FrameworkElement>(h);
        if (!bar || !bar.XamlRoot() || InPopover(bar) || bar.ActualWidth() < 1 || !ShownOnScreen(bar)) continue;
        if (TopWindowFor(bar.XamlRoot()) == GetForegroundWindow()) return true;
    }
    return false;
}

// On the empty page (see HideEmptyRows) its own box is the one to type in: a second New Tab would only be in the way.
static bool FocusEmptyPageBox() {
    if (!EmptyRowHidden()) return false;
    for (auto h : FindNodes(L"CommandBarContainerRoot")) {
        auto bar = Obj<mux::FrameworkElement>(h);
        if (!bar || !bar.XamlRoot() || InPopover(bar) || bar.ActualWidth() < 1 || !ShownOnScreen(bar)) continue;
        if (TopWindowFor(bar.XamlRoot()) != GetForegroundWindow()) continue;
        auto box = FindQueryBoxInBar(bar);
        if (box && box.as<muxc::Control>().Focus(mux::FocusState::Programmatic)) return true;
    }
    return false;
}

static void OpenFloatingNewTab() {
    if (!FloatingNewTabOn()) return;
    if (!InNewTabMode() && OnNewTabPage() && FocusEmptyPageBox()) return Log("floating new tab: on the empty page, to its box");
    if (!InNewTabMode() && OnNewTabPage()) {  // another New Tab, as Dia's own Ctrl+T (our hook lets sent keys by)
        Log("floating new tab: on a New Tab page, left to Dia");
        return SendKeys({{VK_CONTROL, true}, {'T', true}, {'T', false}, {VK_CONTROL, false}});
    }
    if (InNewTabMode() && HasVisibleCommandBarPopover()) {
        ResetNewTabMode();
        SendKeys({{VK_ESCAPE, true}, {VK_ESCAPE, false}});
        return;
    }
    ResetPageBar();
    EndSiteSearch();
    HideTopSites();
    g_newTabMode = true;
    g_newTabClearOnOpen = true;
    g_newTabUserArrowed = false;
    g_newTabLayoutVisible = false;
    g_newTabTriggeredAt = NowMs();
    ReadForBar();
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
static std::atomic<bool> g_newTabSwallowedTab{false};
static DWORD g_newTabKeyThread = 0;
static constexpr UINT WM_FLOATING_NEW_TAB = WM_APP + 0x574;
static constexpr UINT WM_FLOATING_NEW_TAB_SUBMIT = WM_APP + 0x575;
static constexpr UINT WM_FLOATING_NEW_TAB_SITE = WM_APP + 0x576;  // wParam: the key, or 0: top sites read

static void PostTopSitesReady() {
    if (HWND target = g_newTabKeyWindow.load()) PostMessageW(target, WM_FLOATING_NEW_TAB_SITE, 0, 0);
}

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
    if (msg == WM_FLOATING_NEW_TAB_SITE) {
        try {
            if (wp == 0) RefreshTopSiteRows();
            else if (wp == VK_UP || wp == VK_DOWN) MoveTopSite(wp == VK_UP ? -1 : 1);
            else if (wp == VK_BACK) LeaveSiteSearch();
            else if (!StartSiteSearch() && !PickChatRow()) SendKeys({{VK_TAB, true}, {VK_TAB, false}});
        } catch (winrt::hresult_error const& e) {
            Log("floating bar: key %d failed, 0x%08lx", (int)wp, (unsigned long)e.code());
        } catch (...) {
            Log("floating bar: key %d failed", (int)wp);
        }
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
                    NoteCloseAsked(nullptr);
                    if (HWND target = g_newTabKeyWindow.load()) PostMessageW(target, WM_FLOATING_NEW_TAB, 1, 0);
                }
            }
            if (down && vk != VK_TAB && vk != VK_RETURN && vk != VK_CONTROL && vk != VK_LCONTROL && vk != VK_RCONTROL &&
                vk != VK_SHIFT && vk != VK_LSHIFT && vk != VK_RSHIFT && vk != VK_MENU && vk != VK_LMENU && vk != VK_RMENU)
                g_chatPicked = false;  // (typing, or another row)
            if (vk == VK_TAB && up && g_newTabSwallowedTab.exchange(false)) return 1;
            bool barOpen = g_newTabMode.load() ? g_newTabLayoutVisible.load() : g_pageBar.load();
            if (vk == VK_TAB && down && barOpen &&
                !((GetAsyncKeyState(VK_CONTROL) | GetAsyncKeyState(VK_SHIFT) | GetAsyncKeyState(VK_MENU) |
                   GetAsyncKeyState(VK_LWIN) | GetAsyncKeyState(VK_RWIN)) & 0x8000)) {
                DWORD fgPid = 0;
                GetWindowThreadProcessId(GetForegroundWindow(), &fgPid);
                HWND target = g_newTabKeyWindow.load();
                if (fgPid == GetCurrentProcessId() && target && PostMessageW(target, WM_FLOATING_NEW_TAB_SITE, VK_TAB, 0)) {
                    g_newTabSwallowedTab = true;
                    return 1;
                }
            }
            if (vk == VK_BACK && down && barOpen && g_siteEmpty.load())
                if (HWND target = g_newTabKeyWindow.load()) PostMessageW(target, WM_FLOATING_NEW_TAB_SITE, VK_BACK, 0);
            if ((vk == VK_UP || vk == VK_DOWN) && down && barOpen && g_topSitesShown.load()) {
                DWORD fgPid = 0;
                GetWindowThreadProcessId(GetForegroundWindow(), &fgPid);
                HWND target = g_newTabKeyWindow.load();
                if (fgPid == GetCurrentProcessId() && target && PostMessageW(target, WM_FLOATING_NEW_TAB_SITE, vk, 0)) {
                    g_newTabClearOnOpen = false;
                    return 1;
                }
            }
            // The Ctrl+L bar's Enter is Dia's, but for a picked top site, a site's search or the chat.
            if (vk == VK_RETURN && down && !g_newTabMode.load() && g_pageBar.load() && (g_siteOn.load() || g_topSitePicked.load() || g_chatPicked.load()) &&
                !((GetAsyncKeyState(VK_CONTROL) | GetAsyncKeyState(VK_SHIFT) | GetAsyncKeyState(VK_MENU)) & 0x8000)) {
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
    if (!on) ResetPageBar();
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
        g_newTabSwallowedTab = false;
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
    winrt::weak_ref<muxc::Grid> shadow;  // ours, behind the card
    double areaMin = 0, fontSize = 0;
    winrt::weak_ref<mux::FrameworkElement> image;  // a site's icon, which takes the icon's place
    winrt::weak_ref<mux::FrameworkElement> clear;  // the x that empties the box
    mux::Thickness iconMargin{}, imageMargin{}, textMargin{}, clearMargin{};
    double opacity = 1;
    bool hidden = false;
    double lastX = 1e9, lastY = 1e9;  // where the text was a frame ago
    std::vector<std::pair<winrt::weak_ref<mux::FrameworkElement>, mux::VerticalAlignment>> pinned;
    unsigned id = 0;
};
static thread_local DressedBar t_dressed;
// How far Dia's icons, text and clear button are moved, to sit where the New Tab box has them, level. Fixed: measured as the bar opens
// they'd depend on how far Dia is with settling it.
static const double kIconShiftX = 2.4, kIconShiftY = 4, kTextShiftX = -0.8, kTextShiftY = 4.8, kClearShiftY = 2.4;

static mux::Thickness Shifted(mux::Thickness m, double dx, double dy) {
    return {m.Left + dx, m.Top + dy, m.Right, m.Bottom - dy};  // (the row's height stays as it is)
}

static void ShowDressedBar() {
    if (!t_dressed.hidden) return;
    t_dressed.hidden = false;
    if (auto bar = t_dressed.bar.get()) bar.Opacity(t_dressed.opacity);
}

static unsigned HideDressedBar() {
    if (auto bar = t_dressed.bar.get()) t_dressed.hidden = true, bar.Opacity(0);
    return t_dressed.id;
}
static bool DressedBarIs(unsigned id) { return t_dressed.id == id && t_dressed.bar.get(); }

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

// A deep, soft shadow under the floating bar, as Arc's had: it stands out from the page without dimming it.
// Drawn the way Dia draws the fainter ones of its New Tab box: composition shadows on an element of their own
// in the bar's grid, under the card (the card has ZIndex 1 and is opaque). It fades and moves with the bar.
static muxc::Grid AddBarShadow(const mux::FrameworkElement& bar) {
    auto grid = bar.try_as<muxc::Grid>();
    auto card = FindByName(bar, L"CommandBarCard").try_as<mux::FrameworkElement>();
    if (!grid || !card || muxm::VisualTreeHelper::GetParent(card) != bar || muxc::Canvas::GetZIndex(card) < 1) return nullptr;
    muxc::Grid host;
    host.IsHitTestVisible(false);
    muxc::Grid::SetRow(host, muxc::Grid::GetRow(card));
    muxc::Grid::SetColumn(host, muxc::Grid::GetColumn(card));
    auto compositor = mux::Hosting::ElementCompositionPreview::GetElementVisual(host).Compositor();
    auto layers = compositor.CreateContainerVisual();
    struct Layer { float blur, down, opacity; };
    for (auto l : {Layer{120, 16, 0.55f}, Layer{32, 5, 0.18f}}) {  // the wide one, and one that grounds the edge
        auto shadow = compositor.CreateDropShadow();
        shadow.BlurRadius(l.blur);
        shadow.Offset({0, l.down, 0});
        shadow.Color({0xFF, 0, 0, 0});
        shadow.Opacity(l.opacity);
        auto visual = compositor.CreateSpriteVisual();
        visual.Shadow(shadow);
        layers.Children().InsertAtTop(visual);
    }
    mux::Hosting::ElementCompositionPreview::SetElementChildVisual(host, layers);
    host.SizeChanged([layers](auto&&, mux::SizeChangedEventArgs const& e) {  // (grows with the suggestions)
        winrt::Windows::Foundation::Numerics::float2 size{e.NewSize().Width, e.NewSize().Height};
        for (auto const& v : layers.Children()) v.Size(size);
    });
    grid.Children().Append(host);
    return host;
}

static void RemoveBarShadow(const muxc::Grid& host) {
    if (!host) return;
    auto grid = muxm::VisualTreeHelper::GetParent(host).try_as<muxc::Panel>();
    uint32_t i;
    if (grid && grid.Children().IndexOf(host, i)) grid.Children().RemoveAt(i);
}

static void UndressBar() {
    ShowDressedBar();
    ShowSendButton();
    try {
        RemoveBarShadow(t_dressed.shadow.get());
    } catch (...) {
    }
    if (auto e = t_dressed.area.get()) e.MinHeight(t_dressed.areaMin);
    if (auto e = t_dressed.icon.get()) e.Margin(t_dressed.iconMargin);
    if (auto e = t_dressed.image.get()) e.Margin(t_dressed.imageMargin);
    if (auto e = t_dressed.text.get()) e.Margin(t_dressed.textMargin);
    if (auto e = t_dressed.clear.get()) e.Margin(t_dressed.clearMargin);
    for (auto& [w, align] : t_dressed.pinned)
        if (auto e = w.get()) e.VerticalAlignment(align);
    if (auto e = t_dressed.box.get()) e.FontSize(t_dressed.fontSize);
    unsigned id = t_dressed.id;
    t_dressed = {};
    t_dressed.id = id + 1;
}

// True once the bar can be seen: the text stays where it is and, for a new tab, the address is gone.
static bool DressedBarSettled() {
    auto bar = t_dressed.bar.get();
    auto box = t_dressed.box.get();
    if (!box) return false;
    auto at = box.TransformToVisual(bar).TransformPoint({0, 0});
    bool still = std::abs(at.X - t_dressed.lastX) < 0.3 && std::abs(at.Y - t_dressed.lastY) < 0.3;
    t_dressed.lastX = at.X, t_dressed.lastY = at.Y;
    if (!InNewTabMode()) return still;
    auto hint = FindByName(box, L"PlaceholderTextContentPresenter").try_as<muxc::TextBlock>();
    return still && hint && hint.Visibility() == mux::Visibility::Visible && hint.ActualWidth() >= 1;
}

// Where the text starts in the box, as the bar was aligned.
static double BoxTextLeft(const muxc::RichEditBox& box) {
    auto bar = t_dressed.bar.get();
    if (!bar) return 1e6;
    return kBoxTextX - box.TransformToVisual(bar).TransformPoint({0, 0}).X;
}

static void SettleDressedBar(unsigned id, int frame) {
    AfterFrames(1, [id, frame] {
        if (t_dressed.id != id || !t_dressed.hidden) return;
        auto bar = t_dressed.bar.get();
        bool ready = false;
        try {
            ready = bar && bar.IsLoaded() && DressedBarSettled();
        } catch (...) {
        }
        if (!ready && frame < 10) return SettleDressedBar(id, frame + 1);
        if (auto button = bar && InNewTabMode() && !SendButtonPlain(bar) ? FindByName(bar, L"SubmitButton") : nullptr) {
            t_dressed.button = winrt::make_weak(button);
            button.Opacity(0);
            SettleSendButton(id, 1);
        }
        ShowDressedBar();
        Log("floating bar: shown after %d frames (%s), %.0f high", frame, ready ? "in place" : "gave up waiting",
            bar ? bar.ActualHeight() : 0.0);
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
    if (auto image = FindByName(bar, L"QueryIconImage")) {
        d.image = winrt::make_weak(image);
        d.imageMargin = image.Margin();
        image.Margin(Shifted(d.imageMargin, kIconShiftX, kIconShiftY));
    }
    if (auto clear = FindByName(bar, L"QueryClearButton")) {
        d.clear = winrt::make_weak(clear);
        d.clearMargin = clear.Margin();
        clear.Margin(Shifted(d.clearMargin, 0, kClearShiftY));
    }
    d.textMargin = text.Margin();
    d.fontSize = box.FontSize();
    d.opacity = bar.Opacity();
    d.id++;
    area.MinHeight(48);
    icon.Margin(Shifted(d.iconMargin, kIconShiftX, kIconShiftY));
    text.Margin(Shifted(d.textMargin, kTextShiftX, kTextShiftY));
    // Dia grows the text field to the row's height over some 75 ms. In the middle of the row the text would slide
    // up meanwhile: from the top down, it's in place from the start.
    for (auto const& e : {text, host, box.as<mux::FrameworkElement>()}) {
        d.pinned.push_back({winrt::make_weak(e), e.VerticalAlignment()});
        e.VerticalAlignment(mux::VerticalAlignment::Top);
    }
    box.FontSize(std::round(d.fontSize * 106.3 / 93.55));  // the same words' width in the box and in the bar
    try {
        if (auto shadow = AddBarShadow(bar)) d.shadow = winrt::make_weak(shadow);
        else Log("floating bar: no shadow (not the layout we know)");
    } catch (...) {
        Log("floating bar: shadow failed");
    }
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
    double oneSince = 0;     // since when the list has had just one ordinary tab (0: it hasn't)
    winrt::weak_ref<muxc::Panel> panel;
    double selectedAt = -1e9;  // when an ordinary tab of this space was last seen selected
    std::wstring title;        // that tab's title, and how many tabs had it / were in the dock then
    int sameTitle = 0, docked = 0;
    bool had = false;          // it had ordinary tabs when last looked at
    double goneAt = 0;         // when its last ordinary tab went; 0: not waiting to open a new one
    double openedAt = -1e9;    // when a new tab was last opened for it
    double clearedAt = -1e9;   // when its "close all" button was pressed, with one of its tabs on screen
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

static std::wstring WindowTitle(const mux::XamlRoot& root) {
    HWND top = root ? TopWindowFor(root) : nullptr;
    wchar_t buf[512];
    int n = top ? GetWindowTextW(top, buf, ARRAYSIZE(buf)) : 0;
    return std::wstring(buf, n > 0 ? n : 0);
}

// The row of the tab a window shows, among its rows: the opaque one or, where none is (Dia 1.13), the only one whose
// title the window has. Null when that's not clear.
muxc::UserControl CurrentTabRow(const std::vector<muxc::UserControl>& rows, const mux::XamlRoot& root) {
    for (auto const& row : rows)
        if (TabRowSelected(row)) return row;
    std::wstring name = WindowTitle(root);
    muxc::UserControl found{nullptr};
    for (auto const& row : rows) {
        auto title = TabRowTitle(row);
        if (!newtab::WindowShows(name, title)) continue;
        if (found) return nullptr;
        found = row;
    }
    return found;
}

// The ordinary tab on screen in each window. Its row usually has an opaque background; where no row has one,
// it's the row whose title the window has.
static std::vector<LastTabRow> OrdinaryTabsOnScreen() {
    std::vector<LastTabRow> out;
    std::vector<mux::XamlRoot> marked;  // windows with an opaque row, pinned ones included
    for (auto& r : t_lastTabRows)
        if (auto row = r.row.get(); row && row.IsLoaded() && row.XamlRoot() && TabRowSelected(row)) {
            marked.push_back(row.XamlRoot());
            if (r.ordinary) out.push_back(r);
        }
    std::map<void*, std::wstring> names;
    for (auto& r : t_lastTabRows) {
        auto row = r.ordinary ? r.row.get() : nullptr;
        auto root = row && row.IsLoaded() ? row.XamlRoot() : nullptr;
        if (!root || std::find(marked.begin(), marked.end(), root) != marked.end()) continue;
        auto [name, fresh] = names.try_emplace(winrt::get_abi(root));
        if (fresh) name->second = WindowTitle(root);
        auto title = TabRowTitle(row);
        if (newtab::WindowShows(name->second, title)) out.push_back(r);
    }
    return out;
}

// The title of the tab a window shows. Dia names the window "<space>: <tab title>"; the selected row in the
// sidebar tells where the title starts (either part can have a ": " of its own).
std::wstring ActiveTabTitle(const mux::XamlRoot& root) {
    std::wstring name = WindowTitle(root);
    if (name.empty()) return name;
    if (FloatingNewTabOn()) {  // (the rows are only kept up to date then)
        std::vector<muxc::UserControl> rows;
        for (auto& r : t_lastTabRows)
            if (auto row = r.row.get(); row && row.IsLoaded() && row.XamlRoot() == root) rows.push_back(row);
        if (auto row = CurrentTabRow(rows, root))
            if (auto title = TabRowTitle(row); newtab::WindowShows(name, title)) return title;
    }
    auto colon = name.find(L": ");
    return colon == std::wstring::npos ? name : name.substr(colon + 2);
}

// The tabs pinned as icons above the tab lists, in all spaces.
static std::vector<muxc::UserControl> AllDockTiles(const mux::XamlRoot& root) {
    std::vector<muxc::UserControl> out;
    for (auto h : FindNodes(L"DockHost")) {
        auto dock = Obj<muxc::Panel>(h);
        if (!dock || dock.XamlRoot() != root) continue;
        for (auto const& c : dock.Children())
            if (auto canvas = c.try_as<muxc::Canvas>())
                for (auto const& el : canvas.Children())
                    if (auto tile = el.try_as<muxc::UserControl>()) out.push_back(tile);
    }
    return out;
}

static int DockedTabs(const mux::XamlRoot& root) { return (int)AllDockTiles(root).size(); }

// In the space on screen: the other spaces' lists lie beside it, out of view.
static bool InSidebarView(const mux::FrameworkElement& el) {
    if (!el.XamlRoot() || !ShownOnScreen(el) || el.ActualHeight() <= 0) return false;
    double x = el.TransformToVisual(nullptr).TransformPoint({(float)(el.ActualWidth() / 2), 0}).X;
    bool inView = x > 0 && x < el.XamlRoot().Size().Width;
    for (mux::DependencyObject d = el; d && inView; d = muxm::VisualTreeHelper::GetParent(d))
        if (auto sv = d.try_as<muxc::ScrollViewer>()) {
            double left = sv.TransformToVisual(nullptr).TransformPoint({0, 0}).X;
            inView = x > left && x < left + sv.ActualWidth();
        }
    return inView;
}

static std::vector<muxc::UserControl> DockTiles(const mux::XamlRoot& root) {
    auto tiles = AllDockTiles(root);
    tiles.erase(std::remove_if(tiles.begin(), tiles.end(), [](auto& t) { return !InSidebarView(t); }), tiles.end());
    return tiles;
}

static int TabsTitled(const mux::XamlRoot& root, const std::wstring& title) {
    int n = 0;
    for (auto& r : t_lastTabRows)
        if (auto row = r.row.get(); row && row.IsLoaded() && row.XamlRoot() == root && TabRowTitle(row) == title) n++;
    return n;
}

static void HookTabCloses(const mux::XamlRoot& root);
static void ReadLastTabRows();

// The row of an open tab in the space on screen; null when there's none, or the sidebar is away.
static muxc::UserControl OpenTabTitled(const mux::XamlRoot& root, const std::wstring& title) {
    if (!root || title.empty()) return nullptr;
    ReadLastTabRows();
    for (auto& r : t_lastTabRows) {
        auto row = r.row.get();
        if (!row || !row.IsLoaded() || row.XamlRoot() != root) continue;
        if (newtab::PlainTitle(TabRowTitle(row)) == title && InSidebarView(row)) return row;
    }
    return nullptr;
}

static void SwitchToTab(const mux::XamlRoot& root, const std::wstring& title) {
    auto row = OpenTabTitled(root, title);
    if (!row) return Log("top sites: the tab is gone");
    if (TabRowSelected(row)) return;  // it's the one you're on
    if (Media_TapTab(winrt::get_abi(row))) return;
    mux::BringIntoViewOptions opts;
    opts.AnimationDesired(false);
    row.StartBringIntoView(opts);
    AfterFrames(4, [weak = winrt::make_weak(row)] {
        if (auto r = weak.get(); r && !Media_TapTab(winrt::get_abi(r))) Log("top sites: couldn't reach the tab");
    });
}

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
static std::atomic<void*> g_closeList{nullptr};    // ... the space's list its row is in; null for Ctrl+W (the tab on screen)
static void NoteCloseAsked(void* list) {
    g_closeList = list;
    g_closeAskedAt = NowMs();
}

// The button on the separator that closes all ordinary tabs of its space. Noted on the press, as Dia closes them
// before the release gets here; pressing anything else in the sidebar takes it back.
static void NoteCloseAll(const mux::DependencyObject& source, const mux::FrameworkElement& root) {
    for (auto& [id, st] : t_lastTab) st.clearedAt = -1e9;
    bool button = false;
    for (auto d = source; d && d != root; d = muxm::VisualTreeHelper::GetParent(d)) {
        auto fe = d.try_as<mux::FrameworkElement>();
        if (!fe) continue;
        if (fe.Name() == L"CloseAllButton") button = true;
        if (!button || fe.Name() != L"TabSeparatorRow") continue;
        auto panel = muxm::VisualTreeHelper::GetParent(fe);
        auto it = panel ? t_lastTab.find(winrt::get_abi(panel.as<muxc::Panel>())) : t_lastTab.end();
        if (it != t_lastTab.end() && NowMs() - it->second.selectedAt < 600) it->second.clearedAt = NowMs();
        return;
    }
}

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
                if (kind == Kind::LeftButtonPressed) return NoteCloseAll(e.OriginalSource().try_as<mux::DependencyObject>(), self);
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
                            NoteCloseAsked(r.panel);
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

// When a window's title last changed: another tab came on screen (or its page took another title). Dia gives tabs
// shorter names of its own in the sidebar, so a row can't always be told by the window's title.
struct WindowName {
    std::wstring name;
    double changedAt = -1e9;
};
static thread_local std::map<HWND, WindowName> t_windowNames;
static void ReadWindowNames(double now) {
    for (auto it = t_windowNames.begin(); it != t_windowNames.end();) it = IsWindow(it->first) ? std::next(it) : t_windowNames.erase(it);
    for (auto& [id, st] : t_lastTab) {
        auto panel = st.panel.get();
        auto root = panel && panel.IsLoaded() ? panel.XamlRoot() : nullptr;
        HWND top = root ? TopWindowFor(root) : nullptr;
        if (!top) continue;
        auto [it, fresh] = t_windowNames.try_emplace(top);
        auto name = WindowTitle(root);
        if (it->second.name == name) continue;
        it->second.name = name;
        if (!fresh) it->second.changedAt = now;
    }
}
static double WindowNameChangedAt(HWND top) {
    auto it = t_windowNames.find(top);
    return it == t_windowNames.end() ? -1e9 : it->second.changedAt;
}

// Dia moves to a pinned tab at once but keeps the closed tab's row for its ~200 ms animation. When the only
// ordinary tab, on screen until now, was asked to close and another page comes in, that's it closed. (The pinned
// tab lights up in the sidebar only some frames after its page shows.)
static bool LastTabClosing(const muxc::Panel& panel, const LastTabState& st, double now) {
    if (now - g_closeAskedAt.load() > 800 || OrdinaryTabCount(panel) != 1) return false;
    void* list = g_closeList.load();  // (every space has a list: only the one the tab was closed in counts)
    if (list ? list != winrt::get_abi(panel) : now - st.selectedAt > 600) return false;
    double changedAt = (std::max)(t_viewAddedAt, WindowNameChangedAt(TopWindowFor(panel.XamlRoot())));
    // It was the only one before it was closed. (With a New Tab beside the closed tab, that's what is left: enough.)
    if (!st.oneSince || st.oneSince > (std::min)(g_closeAskedAt.load(), changedAt)) return false;
    if (now - changedAt < 300 && changedAt > g_closeAskedAt.load() - 100) return true;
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

// ---- With no tabs left there's an empty page, as in Arc: Dia's New Tab page, kept out of the sidebar's list. Its row
// comes back once a page opens in it, or another tab joins it.
static thread_local std::vector<winrt::weak_ref<mux::FrameworkElement>> t_emptyRows;  // the rows hidden, in their list

static bool EmptyRowHidden() {
    return std::any_of(t_emptyRows.begin(), t_emptyRows.end(), [](auto& w) { return w.get() != nullptr; });
}

static thread_local std::wstring t_newTabTitle = L"New Tab";  // as Dia titles it (learned, for other languages)

static void ShowEmptyRows() {
    for (auto& w : t_emptyRows)
        if (auto el = w.get()) el.Visibility(mux::Visibility::Visible);
    t_emptyRows.clear();
}

static void HideEmptyRows(double now) {
    std::vector<mux::FrameworkElement> hide;
    for (auto& [id, st] : t_lastTab) {
        auto panel = st.panel.get();
        if (!panel || !panel.IsLoaded() || !panel.XamlRoot()) continue;
        std::vector<mux::FrameworkElement> items;
        bool after = false;
        for (auto const& c : panel.Children()) {
            auto fe = c.try_as<mux::FrameworkElement>();
            if (fe && fe.Name() == L"TabSeparatorRow") after = true;
            else if (after && c.try_as<muxc::Grid>()) items.push_back(fe);
        }
        bool opened = now - st.openedAt < 1000;  // just now, for the last tab (whose row may still be on its way out)
        if (items.empty() || (items.size() > 1 && !opened)) continue;
        for (auto& r : t_lastTabRows) {
            auto row = r.ordinary && r.panel == id ? r.row.get() : nullptr;
            if (!row || !row.IsLoaded()) continue;
            auto item = std::find_if(items.begin(), items.end(), [&](auto& el) { return InsideOf(row, el); });
            if (item == items.end()) continue;
            auto title = TabRowTitle(row);
            if (opened && items.size() == 1 && !title.empty() && title != t_newTabTitle && OnNewTabPage() &&
                newtab::WindowShows(WindowTitle(panel.XamlRoot()), title))
                t_newTabTitle = title;
            if (title == t_newTabTitle || (opened && title.empty())) hide.push_back(*item);
        }
    }
    for (auto& w : t_emptyRows)
        if (auto el = w.get(); el && std::find(hide.begin(), hide.end(), el) == hide.end()) el.Visibility(mux::Visibility::Visible);
    if (hide.size() != t_emptyRows.size()) Log("empty page: %zu rows hidden", hide.size());
    t_emptyRows.clear();
    for (auto& el : hide) {
        if (el.Visibility() != mux::Visibility::Collapsed) el.Visibility(mux::Visibility::Collapsed);
        t_emptyRows.push_back(winrt::make_weak(el));
    }
}

// Dia just started and has no ordinary tab: it would show a pinned one. Once, when its tab lists have all come in
// (they arrive one by one, ordinary tabs last) and stayed the same for a while.
static void OpenNewTabAtStart(double now) {
    static thread_local bool done = false;
    static thread_local size_t rows = 0;
    static thread_local double since = 0;
    if (done) return;
    FILETIME born{}, x{}, at{};
    GetProcessTimes(GetCurrentProcess(), &born, &x, &x, &x);
    GetSystemTimeAsFileTime(&at);
    auto ticks = [](const FILETIME& t) { return (long long)(((unsigned long long)t.dwHighDateTime << 32) | t.dwLowDateTime); };
    if (ticks(at) - ticks(born) > 30ll * 10'000'000) {  // tweaks attached later, or no list ever came
        done = true;
        return;
    }
    if (t_lastTabRows.size() != rows || !since) {
        rows = t_lastTabRows.size();
        since = now;
    }
    if (t_lastTab.empty() || now - since < 1500) return;
    for (auto& [id, st] : t_lastTab) {
        auto panel = st.panel.get();
        auto root = panel && panel.IsLoaded() ? panel.XamlRoot() : nullptr;
        HWND top = root ? TopWindowFor(root) : nullptr;
        if (!top || !IsWindowVisible(top) || !InSidebarView(panel)) continue;
        done = true;
        if (HasOrdinaryTabs(panel)) return;
        Log("floating new tab: started with no tabs, opening a new one");
        st.openedAt = now;
        if (!PressNewTabButton(panel)) Log("floating new tab: no New tab button to press");
        return;
    }
}

void CheckLastTabClosed() {
    if (!FloatingNewTabOn()) {
        ShowEmptyRows();
        t_lastTab.clear();
        return;
    }
    ReadLastTabRows();
    double now = NowMs();
    OpenNewTabAtStart(now);
    HideEmptyRows(now);
    for (auto& r : OrdinaryTabsOnScreen()) {
        auto row = r.row.get();
        auto it = t_lastTab.find(r.panel);
        if (it == t_lastTab.end()) continue;
        auto& st = it->second;
        st.selectedAt = now;
        st.title = TabRowTitle(row);
        st.sameTitle = TabsTitled(row.XamlRoot(), st.title);
        st.docked = DockedTabs(row.XamlRoot());
    }
    ReadWindowNames(now);
    std::vector<muxc::Panel> open;  // (pressed after the loop: Dia may change the lists right then)
    for (auto& [id, st] : t_lastTab) {
        auto panel = st.panel.get();
        if (!panel || !panel.IsLoaded()) {
            st.goneAt = 0;
            st.had = false;
            continue;
        }
        if (OrdinaryTabCount(panel) != 1) st.oneSince = 0;
        else if (!st.oneSince) st.oneSince = now;
        if (now - st.openedAt < 500) continue;  // the closed tab's row is still on its way out
        auto root = panel.XamlRoot();
        HWND top = root ? TopWindowFor(root) : nullptr;
        if (!top || !IsWindowVisible(top)) continue;
        bool any = HasOrdinaryTabs(panel);
        if (now - st.clearedAt < 5000 && st.selectedAt < now && (!any || t_viewAddedAt > st.clearedAt)) {
            Log("floating new tab: all tabs closed, opening a new one (%.0f ms after the click)", now - st.clearedAt);
            st.goneAt = 0;
        } else if (any) {
            st.goneAt = 0;
            st.had = true;
            if (OrdinaryTabCount(panel) == 1)  // to tell, once it's gone, whether it was only moved
                for (auto& r : t_lastTabRows)
                    if (auto row = r.ordinary && r.panel == id ? r.row.get() : nullptr) {
                        auto title = TabRowTitle(row);
                        if (title.empty()) continue;
                        st.title = title;
                        st.sameTitle = TabsTitled(root, title);
                        st.docked = DockedTabs(root);
                    }
            if (!LastTabClosing(panel, st, now)) continue;
            Log("floating new tab: last tab closing, opening a new one (%.0f ms after the close, %.0f ms after the page changed)",
                now - g_closeAskedAt.load(), now - t_viewAddedAt);
        } else {
            // Closed some other way (its menu), or pinned, docked or moved to another space: then it's still there.
            if (!st.goneAt) {
                if (!st.had) continue;
                st.had = false;
                double seen = (std::max)(st.selectedAt, WindowNameChangedAt(top));
                // Only when the tab that went was the one being looked at (closing one in the background from a
                // pinned tab changes nothing on screen).
                if (now - seen > 600) {
                    Log("floating new tab: last tab gone, left alone (it wasn't on screen)");
                    st.selectedAt = -1e9;
                    continue;
                }
                if (st.title == t_newTabTitle && now - g_closeAskedAt.load() > 1500) {
                    Log("floating new tab: the empty page's tab is gone, left alone (another tab was picked)");
                    st.selectedAt = -1e9;
                    continue;
                }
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
            if (moved) {
                Log("floating new tab: last tab gone, left alone (moved, it seems)");
                continue;
            }
            Log("floating new tab: last tab closed, opening a new one");
        }
        st.openedAt = now;
        st.selectedAt = st.clearedAt = -1e9;
        g_closeAskedAt = -1e9;
        open.push_back(panel);
    }
    for (auto& panel : open)
        if (!PressNewTabButton(panel)) Log("floating new tab: no New tab button to press");
}
