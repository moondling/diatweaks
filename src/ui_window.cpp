// ui_window.cpp - the toolbar in the title bar, the window buttons, the top resize border and the title gap.

#include "ui_common.h"

// ---------------------------------------------------------------- Toolbar in the title bar
// Dia builds a toolbar into every tab's pane, inside the pane's rounded border, so it scales and shows the
// pane's outline when a side panel opens. Here the shown tab's whole toolbar (NavigationBarHost, the real
// element, so everything in it keeps working) moves into a row of its own at the top of the window grid,
// above the page and side panels; the pane's toolbar row is closed up, so the page card starts below it.
// Switching tabs moves the new tab's toolbar up and gives the old one back. Split view keeps Dia's own
// layout (a toolbar in each pane, in the sidebar's colors): while more than one pane shows, the toolbar
// goes back to its pane (TitleBarMoveOn is off then, and the rules have state!=split).

thread_local std::vector<TitleBarState> t_titleBars;

static void RestoreTitleCompact(TitleBarState& st) {
    for (auto it = st.compact.rbegin(); it != st.compact.rend(); ++it) PutBack(*it);
    st.compact.clear();
    if (st.host && st.host.RowDefinitions().Size()) {
        auto row = st.host.RowDefinitions().GetAt(0);
        row.Height(mux::GridLengthHelper::Auto());
        row.MaxHeight(std::numeric_limits<double>::infinity());
        row.MinHeight(st.barHeight);
    }
}

static void TitleSet(TitleBarState& st, const mux::FrameworkElement& fe, const mux::DependencyProperty& dp,
                     const wf::IInspectable& value) {
    if (!fe) return;
    bool known = false;
    for (auto& saved : st.compact) if (saved.el.get() == fe && saved.dp == dp) { known = true; break; }
    if (!known) st.compact.push_back(SaveProp(fe, dp));
    if (fe.ReadLocalValue(dp) != value) fe.SetValue(dp, value);
}

static void RestoreTopTabInset(TitleBarState& st) {
    for (auto& offset : st.tabCanvases) {
        offset.el.UnregisterPropertyChangedCallback(mux::FrameworkElement::MarginProperty(), offset.token);
        PutBack(offset.margin);
    }
    st.tabCanvases.clear();
    st.tabCanvasInset = 0;
}

static void ReturnTopChrome(TitleBarState& st) {
    RestoreTopTabInset(st);
    if (st.chrome) {
        auto from = st.chromeFrom.get();
        for (auto& [button, index] : st.chromeButtons) {
            Detach(button, st.chrome);
            if (from) from.Children().InsertAt((std::min)(index, from.Children().Size()), button);
        }
        Detach(st.chrome, st.host);
    }
    st.chromeButtons.clear();
    st.chromeFrom = nullptr;
    st.chrome = nullptr;
}

static void PlaceTopChrome(TitleBarState& st, const mux::FrameworkElement& strip) {
    if (st.chrome && st.chromeFrom.get() && muxm::VisualTreeHelper::GetParent(st.chromeFrom.get()) == strip) return;
    ReturnTopChrome(st);
    muxc::Canvas canvas{nullptr};
    // Dia's first tab-strip canvas contains the native logo and chevron as its only direct buttons.
    // Its nested canvas holds the tabs; a separate overlay canvas holds the space picker.
    // Borrow only those two controls, keeping their own handlers, automation names and attached positions.
    std::vector<std::pair<muxc::Button, uint32_t>> buttons;
    int count = muxm::VisualTreeHelper::GetChildrenCount(strip);
    for (int c = 0; c < count; ++c) {
        auto candidate = muxm::VisualTreeHelper::GetChild(strip, c).try_as<muxc::Canvas>();
        if (!candidate) continue;
        buttons.clear();
        for (uint32_t i = 0; i < candidate.Children().Size(); ++i)
            if (auto button = candidate.Children().GetAt(i).try_as<muxc::Button>(); button && button.Name().empty())
                buttons.push_back({button, i});
        if (buttons.size() == 2) { canvas = candidate; break; }
    }
    if (!canvas) return;  // another native layout: leave its controls alone
    st.chrome = muxc::StackPanel();
    st.chrome.Name(L"diatweaksTopChrome");
    st.chrome.Orientation(muxc::Orientation::Horizontal);
    st.chrome.Spacing(4);
    st.chrome.HorizontalAlignment(mux::HorizontalAlignment::Left);
    st.chrome.VerticalAlignment(mux::VerticalAlignment::Center);
    muxc::Canvas::SetZIndex(st.chrome, 110);
    st.chromeFrom = winrt::make_weak(canvas);
    st.chromeButtons = buttons;
    st.host.Children().Append(st.chrome);
    for (auto& [button, index] : st.chromeButtons) {
        Detach(button, canvas);
        st.chrome.Children().Append(button);
    }
}

static void RemoveTopTabInset(TitleBarState& st, const mux::FrameworkElement& strip) {
    auto content = st.chromeFrom.get();
    if (!content || !strip) return;
    auto grid = strip.try_as<muxc::Panel>();
    if (!grid) return;
    for (auto it = st.tabCanvases.begin(); it != st.tabCanvases.end();) {
        uint32_t index;
        if (grid.Children().IndexOf(it->el, index)) { ++it; continue; }
        it->el.UnregisterPropertyChangedCallback(mux::FrameworkElement::MarginProperty(), it->token);
        PutBack(it->margin);
        it = st.tabCanvases.erase(it);
    }
    if (st.tabCanvasInset <= 0) {
        // Canvas can have zero size while its positioned children remain visible. Measure the
        // first real item across both regular and pinned sections, ignoring their wrapper bounds.
        double first = std::numeric_limits<double>::infinity();
        std::function<void(const muxc::Canvas&, int)> scan = [&](const muxc::Canvas& canvas, int depth) {
            if (depth > 5) return;
            for (auto const& child : canvas.Children()) {
                auto fe = child.try_as<mux::FrameworkElement>();
                if (!fe || fe.Visibility() != mux::Visibility::Visible || fe.Opacity() == 0) continue;
                if (auto nested = fe.try_as<muxc::Canvas>()) scan(nested, depth + 1);
                else if (fe.ActualWidth() > 0 && fe.ActualHeight() > 0)
                    first = (std::min)(first, (double)fe.TransformToVisual(strip).TransformPoint({0, 0}).X);
            }
        };
        scan(content, 0);
        if (!std::isfinite(first) || first <= 4) return;
        st.tabCanvasInset = first - 4;
    }
    // Pinned tabs, ordinary tabs, the picker and closing-tab animations share one coordinate system.
    // Shift every native layer together so their relative positions and hit areas stay aligned.
    for (auto const& child : grid.Children()) {
        auto canvas = child.try_as<muxc::Canvas>();
        if (!canvas) continue;
        bool known = false;
        for (auto& offset : st.tabCanvases) known |= offset.el == canvas;
        if (known) continue;
        TopTabCanvasOffset offset;
        offset.el = canvas;
        offset.margin = SaveProp(canvas, mux::FrameworkElement::MarginProperty());
        offset.token = canvas.RegisterPropertyChangedCallback(mux::FrameworkElement::MarginProperty(),
            [](mux::DependencyObject const& o, auto&&) {
                for (auto& state : t_titleBars)
                    for (auto& offset : state.tabCanvases) {
                        if (offset.el != o || offset.changing) continue;
                        offset.margin = SaveProp(offset.el, mux::FrameworkElement::MarginProperty());
                        auto margin = offset.el.Margin();
                        margin.Left -= state.tabCanvasInset;
                        offset.changing = true;
                        offset.el.Margin(margin);
                        offset.changing = false;
                    }
            });
        st.tabCanvases.push_back(offset);
        auto margin = canvas.Margin();
        margin.Left -= st.tabCanvasInset;
        st.tabCanvases.back().changing = true;
        canvas.Margin(margin);
        st.tabCanvases.back().changing = false;
    }
}

static double ToolbarHeightChoice() {
    return Engine_TweakOn(L"toolbarHeight") ? 34 : 36;
}

static void CompactTitleBar(TitleBarState& st) {
    auto bar = st.bar.get();
    if (!bar) { RestoreTitleCompact(st); return; }
    double height = ToolbarHeightChoice();
    // Match the compact toolbar in its native pane (1 px above and below at 34 px so 32 px buttons aren't clipped).
    double controlHeight = (std::min)(32.0, height - 2);
    double hoverHeight = controlHeight;
    auto row = st.host.RowDefinitions().GetAt(0);
    if (row.MinHeight() > height) row.MinHeight(height);
    if (row.MaxHeight() != height) row.MaxHeight(height);
    if (row.MinHeight() != height) row.MinHeight(height);
    auto rowHeight = row.Height();
    if (rowHeight.GridUnitType != mux::GridUnitType::Pixel || rowHeight.Value != height)
        row.Height({height, mux::GridUnitType::Pixel});
    auto size = [&](const mux::FrameworkElement& fe, double height) {
        if (!fe) return;
        TitleSet(st, fe, mux::FrameworkElement::MinHeightProperty(), winrt::box_value(0.0));
        TitleSet(st, fe, mux::FrameworkElement::HeightProperty(), winrt::box_value(height));
        TitleSet(st, fe, mux::FrameworkElement::MaxHeightProperty(), winrt::box_value(height));
    };
    size(bar, height);
    if (auto navigation = FindByName(bar, L"NavigationBarContent").try_as<muxc::Grid>()) {
        auto padding = navigation.Padding();
        TitleSet(st, navigation, muxc::Grid::PaddingProperty(),
                 winrt::box_value(mux::Thickness{padding.Left, 0, padding.Right, 0}));
    }
    // Keep the address host's layout slot the same height as the controls.
    if (auto address = FindByName(bar, L"AssistantBarHost"))
        if (auto slot = muxm::VisualTreeHelper::GetParent(address).try_as<muxc::Grid>()) {
            size(slot, controlHeight);
            TitleSet(st, slot, mux::FrameworkElement::VerticalAlignmentProperty(),
                     winrt::box_value(mux::VerticalAlignment::Center));
        }
    for (auto name : {L"NavigationBarContent", L"diatweaksArcWinStrip", L"diatweaksArcWinPill", L"AssistantBarHost", L"AssistantBar", L"TitleGrid", L"UrlBarHitTarget"}) {
        auto fe = FindByName(bar, name);
        if (!fe) continue;
        auto elementName = std::wstring_view(name);
        size(fe, elementName == L"NavigationBarContent" ? height :
                 elementName == L"diatweaksArcWinPill" ? hoverHeight : controlHeight);
        // The centered URL layout owns the pill's margin and changes it as the site changes.
        if (elementName != L"diatweaksArcWinPill") {
            auto m = fe.Margin();
            // Dia gives its toolbar a right margin for the window buttons when it thinks they're beside it;
            // up here the title bar already leaves their room (ReserveTitleButtons), so it went twice and the
            // page buttons (downloads, chat) stood 120 px off the window buttons.
            double right = elementName == L"NavigationBarContent" ? 0 : m.Right;
            TitleSet(st, fe, mux::FrameworkElement::MarginProperty(), winrt::box_value(mux::Thickness{m.Left, 0, right, 0}));
        }
        TitleSet(st, fe, mux::FrameworkElement::VerticalAlignmentProperty(), winrt::box_value(mux::VerticalAlignment::Center));
    }
    if (height <= 34 && !Engine_TweakOn(L"arcUrlBar"))
        if (auto editor = FindByName(bar, L"AddressRichEditBox"))
            if (auto offset = editor.RenderTransform().try_as<muxm::TranslateTransform>(); offset && std::abs(offset.Y()) > 0.1) {
                muxm::TranslateTransform centered;
                centered.X(offset.X());
                centered.Y(0);
                TitleSet(st, editor, mux::UIElement::RenderTransformProperty(), centered);
            }
    std::function<void(const mux::DependencyObject&)> buttons = [&](const mux::DependencyObject& parent) {
        if (auto button = parent.try_as<muxc::Button>()) {
            size(button, controlHeight);
            TitleSet(st, button, muxc::Control::CornerRadiusProperty(), winrt::box_value(mux::CornerRadius{6, 6, 6, 6}));
            if (auto root = FindVisual(button, [](const mux::DependencyObject& d) { return (bool)d.try_as<muxc::Grid>(); }).try_as<muxc::Grid>())
                TitleSet(st, root, muxc::Grid::CornerRadiusProperty(), winrt::box_value(mux::CornerRadius{6, 6, 6, 6}));
            if (auto background = FindByName(button, L"BackgroundBorder")) {
                size(background, hoverHeight);
                TitleSet(st, background, muxc::Border::CornerRadiusProperty(), winrt::box_value(mux::CornerRadius{6, 6, 6, 6}));
                auto margin = background.Margin();
                TitleSet(st, background, mux::FrameworkElement::MarginProperty(),
                    winrt::box_value(mux::Thickness{margin.Left, 0, margin.Right, 0}));
                TitleSet(st, background, mux::FrameworkElement::VerticalAlignmentProperty(),
                    winrt::box_value(mux::VerticalAlignment::Center));
            }
        }
        int n = muxm::VisualTreeHelper::GetChildrenCount(parent);
        for (int i = 0; i < n; ++i) buttons(muxm::VisualTreeHelper::GetChild(parent, i));
    };
    buttons(bar);
    for (auto& [button, index] : st.chromeButtons) {
        size(button, controlHeight);
        TitleSet(st, button, mux::FrameworkElement::MinWidthProperty(), winrt::box_value(0.0));
        TitleSet(st, button, mux::FrameworkElement::WidthProperty(), winrt::box_value(32.0));
        TitleSet(st, button, mux::FrameworkElement::MaxWidthProperty(), winrt::box_value(32.0));
        TitleSet(st, button, mux::FrameworkElement::MarginProperty(), winrt::box_value(mux::Thickness{0, 0, 0, 0}));
        TitleSet(st, button, muxc::Control::PaddingProperty(), winrt::box_value(mux::Thickness{0, 0, 0, 0}));
        TitleSet(st, button, mux::FrameworkElement::VerticalAlignmentProperty(), winrt::box_value(mux::VerticalAlignment::Center));
        TitleSet(st, button, muxc::Control::CornerRadiusProperty(), winrt::box_value(mux::CornerRadius{6, 6, 6, 6}));
        if (auto root = FindVisual(button, [](const mux::DependencyObject& d) { return (bool)d.try_as<muxc::Grid>(); }).try_as<muxc::Grid>())
            TitleSet(st, root, muxc::Grid::CornerRadiusProperty(), winrt::box_value(mux::CornerRadius{6, 6, 6, 6}));
    }
}

static void ReturnTopTabs(TitleBarState& st) {
    RestoreTitleCompact(st);
    ReturnTopChrome(st);
    auto tabs = st.tabs.get();
    if (tabs) {
        Detach(tabs, st.host);
        PutBack(st.tabsRow);
        if (auto from = st.tabsFrom.get())
            from.Children().InsertAt((std::min)(st.tabsIndex, from.Children().Size()), tabs);
    }
    st.tabs = nullptr;
    st.tabsFrom = nullptr;
    st.tabsRow = {};
    if (st.host && st.host.RowDefinitions().Size() > 1) st.host.RowDefinitions().GetAt(1).MinHeight(0);
    PutBack(st.topBarMargin);
    st.topBarMargin = {};
}

// The strip is in a separate overlay beside the page grid. Moving its paging scroller into row 1 of
// our host makes that grid reserve both rows, while closing the old pane-toolbar row keeps the page at
// the same height. The scroller's controls and data bindings stay intact.
static bool PlaceTopTabs(TitleBarState& st, const mux::XamlRoot& root) {
    mux::FrameworkElement strip{nullptr};
    for (auto h : FindNodes(L"TabStripContentHost")) {
        auto fe = Obj<mux::FrameworkElement>(h);
        if (fe && fe.XamlRoot() == root && ShownOnScreen(fe)) { strip = fe; break; }
    }
    muxc::ScrollViewer tabs{nullptr};
    for (mux::DependencyObject p = strip; p; p = muxm::VisualTreeHelper::GetParent(p))
        if (auto sv = p.try_as<muxc::ScrollViewer>(); sv && sv.Name() == L"SpacePagingScrollViewer") {
            tabs = sv;
            break;
        }
    if (!tabs) { ReturnTopTabs(st); return false; }
    if (st.tabs.get() == tabs) {
        // The original overlay can be hidden when Dia switches to its sidebar layout. The borrowed
        // scroller no longer inherits that visibility, so check the original ancestors as well. Their
        // size is intentionally ignored: removing the scroller can leave that overlay empty.
        auto from = st.tabsFrom.get();
        bool visible = from && from.IsLoaded() && from.XamlRoot() == root;
        for (mux::DependencyObject p = from; visible && p; p = muxm::VisualTreeHelper::GetParent(p))
            if (auto fe = p.try_as<mux::FrameworkElement>())
                visible = fe.Visibility() == mux::Visibility::Visible && fe.Opacity() > 0;
        if (!visible) { ReturnTopTabs(st); return false; }
    }
    if (st.tabs.get() != tabs) {
        ReturnTopTabs(st);
        auto from = muxm::VisualTreeHelper::GetParent(tabs).try_as<muxc::Panel>();
        uint32_t index;
        if (!from || !from.Children().IndexOf(tabs, index)) return false;
        double height = (std::max)(tabs.ActualHeight(), strip.ActualHeight());
        if (height < 1) return false;  // wait for Dia's native row to be measured before borrowing it
        st.tabs = winrt::make_weak(tabs);
        st.tabsFrom = winrt::make_weak(from);
        st.tabsIndex = index;
        st.tabsRow = SaveProp(tabs, muxc::Grid::RowProperty());
        // ScrollViewer reports zero desired height in an Auto row: retain the height its native row gave it.
        st.host.RowDefinitions().GetAt(1).MinHeight(height);
        from.Children().RemoveAt(index);
        muxc::Grid::SetRow(tabs, 1);
        st.host.Children().Append(tabs);
        Log("title bar: native top tabs moved below toolbar");
    }
    PlaceTopChrome(st, strip);
    RemoveTopTabInset(st, strip);
    return true;
}

static void ReserveTitleButtons(TitleBarState& st, const muxc::Grid& main, bool topTabs) {
    auto bar = st.bar.get();
    if (!bar) return;
    if (st.topBarMargin.el.get() != bar) {
        PutBack(st.topBarMargin);
        st.topBarMargin = SaveProp(bar, mux::FrameworkElement::MarginProperty());
        st.topBarBase = bar.Margin();
    }
    double reserve = 0;
    if (!Engine_TweakOn(L"hideWindowButtons"))
        for (auto h : FindNodes(L"MinimizeButton"))
            if (auto button = Obj<mux::FrameworkElement>(h); button && button.XamlRoot() == main.XamlRoot() &&
                button.ActualWidth() > 0) {
                reserve = (std::max)(0.0, main.ActualWidth() - button.TransformToVisual(main).TransformPoint({0, 0}).X);
                break;
            }
    auto want = st.topBarBase;
    if (topTabs && st.chrome) {
        st.chrome.Measure({std::numeric_limits<float>::infinity(), 32});
        double inset = 0;
        for (auto name : {L"SidebarToggleButton", L"BackButton", L"ForwardButton", L"ReloadButton"})
            if (auto first = FindByName(bar, name); first && first.Visibility() == mux::Visibility::Visible && first.ActualWidth() > 0) {
                inset = first.TransformToVisual(bar).TransformPoint({0, 0}).X;
                break;
            }
        want.Left += st.chrome.DesiredSize().Width + (std::max)(0.0, 4.0 - inset);
    }
    if (topTabs) want.Right += reserve;
    else want.Right = (std::max)(want.Right, reserve);
    auto cur = bar.Margin();
    if (std::abs(cur.Left - want.Left) > 0.5 || std::abs(cur.Right - want.Right) > 0.5) bar.Margin(want);
}

// lift: how far the toolbar was pulled up (0: not, or nothing up here). Dia's margin goes back at 0.
static void LiftSidebarHeader(TitleBarState& st, const mux::XamlRoot& root, double lift) {
    auto header = st.header.get();
    if (st.headerLifted && (!header || header.XamlRoot() != root)) {  // gone, or Dia made a new one
        if (header) header.Margin(st.headerDia);
        st.headerLifted = false, st.header = nullptr, header = nullptr;
    }
    if (lift < 0.5) {
        if (st.headerLifted && header) header.Margin(st.headerDia);
        st.headerLifted = false;
        return;
    }
    if (!header) {
        header = root ? FindInRoot(L"WindowDragHeader", root) : nullptr;
        if (!header) return;
        st.header = winrt::make_weak(header);
    }
    auto cur = header.Margin();
    auto same = [](const mux::Thickness& a, const mux::Thickness& b) {
        return std::abs(a.Left - b.Left) < 0.5 && std::abs(a.Top - b.Top) < 0.5 && std::abs(a.Right - b.Right) < 0.5 &&
               std::abs(a.Bottom - b.Bottom) < 0.5;
    };
    if (!st.headerLifted || !same(cur, st.headerOurs)) st.headerDia = cur;  // Dia's (or Dia set a new one)
    mux::Thickness want = st.headerDia;
    want.Top -= lift, want.Bottom += lift;
    st.headerOurs = want, st.headerLifted = true;
    if (!same(cur, want)) header.Margin(want);
}

static void ReturnTitleBar(TitleBarState& st) {
    RestoreTitleCompact(st);
    PutBack(st.topBarMargin);
    st.topBarMargin = {};
    auto bar = st.bar.get();
    auto from = st.from.get();
    if (bar) {
        if (auto cur = muxm::VisualTreeHelper::GetParent(bar).try_as<muxc::Panel>()) {
            uint32_t i;
            if (cur.Children().IndexOf(bar, i)) cur.Children().RemoveAt(i);
        }
        PutBack(st.toolbarGridRow);
        if (from) from.Children().InsertAt((std::min)(st.index, from.Children().Size()), bar);
    }
    st.toolbarGridRow = {};
    if (st.row) st.row.MaxHeight(st.rowMax);
    st.row = nullptr;
    st.bar = nullptr;
    st.from = nullptr;
}

// Dia keeps the window grid a few pixels below the window's top (the page card's margin; Edge-to-edge
// takes it away), and our row with it: the toolbar sat 4 px lower than the window buttons, with that much
// more above the page than Dia's own layout has. The row is pulled up level with the buttons, and the page
// follows (the row is Auto). Measured, not fixed: none with Edge-to-edge. Returns the lift (-1: unknown).
static double AlignTitleBarTop(TitleBarState& st, const muxc::Grid& main) {
    if (!st.host) return 0;
    double lift = 0;
    try {
        for (auto h : FindNodes(L"MinimizeButton")) {
            auto btn = Obj<mux::FrameworkElement>(h);
            if (!btn || btn.XamlRoot() != main.XamlRoot() || btn.ActualHeight() < 1) continue;
            double buttonsTop = btn.TransformToVisual(nullptr).TransformPoint({0, 0}).Y;
            double gridTop = main.TransformToVisual(nullptr).TransformPoint({0, 0}).Y;  // our margin doesn't move it
            lift = (std::max)(0.0, std::round(gridTop - buttonsTop));
            break;
        }
    } catch (...) {
        return -1;
    }
    if (std::abs(st.host.Margin().Top + lift) > 0.5) st.host.Margin({0, -lift, 0, 0});
    return lift;
}

static void RemoveTitleBar(TitleBarState& st) {
    if (auto main = st.main.get()) LiftSidebarHeader(st, main.XamlRoot(), 0);
    ReturnTopTabs(st);
    ReturnTitleBar(st);
    if (auto main = st.main.get(); main && st.host) {
        uint32_t i;
        if (main.Children().IndexOf(st.host, i)) main.Children().RemoveAt(i);
    }
    st.host = nullptr;
}

void UpdateTitleBar() {
    if (!TitleBarMoveOn()) {
        for (auto& st : t_titleBars) RemoveTitleBar(st);
        if (!t_titleBars.empty()) Log("title bar: off");
        t_titleBars.clear();
        return;
    }
    t_titleBars.erase(std::remove_if(t_titleBars.begin(), t_titleBars.end(),
                                     [](TitleBarState& st) { return !st.main.get(); }),
                      t_titleBars.end());
    for (auto h : FindNodes(L"ContentGroup")) try {
        auto group = Obj<mux::FrameworkElement>(h);
        auto main = group ? muxm::VisualTreeHelper::GetParent(group).try_as<muxc::Grid>() : nullptr;
        if (!main || !main.XamlRoot()) continue;
        // ContentGroup sits in row 1 under an Auto row 0 (Dia's empty tab-strip inset): our row goes there.
        auto rows = main.RowDefinitions();
        if (rows.Size() < 2 || rows.GetAt(0).Height().GridUnitType != mux::GridUnitType::Auto ||
            muxc::Grid::GetRow(group) != 1)
            continue;
        auto it = std::find_if(t_titleBars.begin(), t_titleBars.end(), [&](TitleBarState& st) { return st.main.get() == main; });
        if (it == t_titleBars.end()) {
            TitleBarState st;
            st.main = winrt::make_weak(main);
            t_titleBars.push_back(st);
            it = std::prev(t_titleBars.end());
            Log("title bar: on");
        }
        auto& st = *it;
        if (!st.host) {
            st.host = muxc::Grid();
            st.host.Name(L"diatweaksTitleBar");
            st.host.VerticalAlignment(mux::VerticalAlignment::Top);
            muxc::RowDefinition toolbarRow, tabsRow;
            toolbarRow.Height(mux::GridLengthHelper::Auto());
            tabsRow.Height(mux::GridLengthHelper::Auto());
            st.host.RowDefinitions().Append(toolbarRow);
            st.host.RowDefinitions().Append(tabsRow);
            muxc::Grid::SetRow(st.host, 0);
            muxc::Grid::SetColumnSpan(st.host, (std::max)(1, (int)main.ColumnDefinitions().Size()));
            main.Children().Append(st.host);
        }
        // Every pane on screen in this window with a toolbar (its toolbar may be the one up here). A pane
        // counts while it's in the window's tree and shown: on a tab switch Dia drops the old tab's pane,
        // which can stay alive a while, detached, and would otherwise count as a second (split) pane.
        auto root = main.XamlRoot();
        auto paneOf = [](const mux::FrameworkElement& chrome) {
            return muxm::VisualTreeHelper::GetParent(chrome).try_as<mux::FrameworkElement>();
        };
        auto inWindow = [&](const mux::FrameworkElement& pane) {
            return pane && pane.IsLoaded() && pane.XamlRoot() == root && ShownOnScreen(pane);
        };
        std::vector<mux::FrameworkElement> bars;  // toolbars still in their panes
        for (auto bh : FindNodes(L"NavigationBarHost")) {
            auto b = Obj<mux::FrameworkElement>(bh);
            if (!b || b.XamlRoot() != root) continue;
            auto parent = muxm::VisualTreeHelper::GetParent(b).try_as<muxc::Grid>();
            if (!parent || parent.Name() != L"NavigationChromeHost") continue;
            if (IsMainPaneToolbar(b) && inWindow(paneOf(parent))) bars.push_back(b);
        }
        auto ours = st.bar.get();
        mux::FrameworkElement oursPane{nullptr};
        if (auto from = st.from.get(); from && ours) oursPane = paneOf(from);
        bool oursShown = inWindow(oursPane);
        size_t shown = bars.size() + (oursShown ? 1 : 0);
        // None (its tab has left the screen: closed, or a page without a toolbar), or split view (the split
        // state can lag a pass behind): each pane keeps its own toolbar.
        if (shown != 1) {
            ReturnTopTabs(st);
            if (ours) {
                ReturnTitleBar(st);
                if (shown > 1) Log("title bar: split view, toolbar back in its pane");
            }
            LiftSidebarHeader(st, root, 0);
            continue;
        }
        auto active = oursShown ? ours : bars[0];
        if (active != ours) {
            if (!ToolbarReadyForMove(active)) continue;
            // Another tab's toolbar comes up: give back the one we have.
            auto from = muxm::VisualTreeHelper::GetParent(active).try_as<muxc::Grid>();
            uint32_t idx;
            if (!from || !from.Children().IndexOf(active, idx)) continue;
            ReturnTitleBar(st);
            from.Children().RemoveAt(idx);
            st.bar = winrt::make_weak(active);
            st.from = winrt::make_weak(from);
            st.index = idx;
            st.toolbarGridRow = SaveProp(active, muxc::Grid::RowProperty());
            int r = muxc::Grid::GetRow(active);
            muxc::Grid::SetRow(active, 0);
            // The toolbar's height as its pane gives it, kept up here: Centered (Arc for Windows) takes most of
            // its items into its strip, and in our Auto row the emptied toolbar shrank to a sliver (in the pane,
            // the row holds it). Never lowered: a tab's toolbar may come up already emptied.
            double barH = active.ActualHeight();
            // The pane's row holding the toolbar is closed up (its Height is Dia's, so its MaxHeight is capped).
            if (r >= 0 && (uint32_t)r < from.RowDefinitions().Size()) {
                auto row = from.RowDefinitions().GetAt(r);
                if (row.Height().GridUnitType == mux::GridUnitType::Pixel) barH = (std::max)(barH, row.Height().Value);
                st.rowMax = row.MaxHeight();
                st.row = row;
                row.MaxHeight(0);
                Log("title bar: moved; pane row %d capped (max %.0f -> %.0f), toolbar %.0f px", r, st.rowMax,
                    row.MaxHeight(), barH);
            }
            if (barH > st.barHeight) {
                st.barHeight = barH;
                st.host.RowDefinitions().GetAt(0).MinHeight(barH);
            }
            st.host.Children().Append(active);
        }
        bool topTabs = PlaceTopTabs(st, root);
        CompactTitleBar(st);
        ReserveTitleButtons(st, main, topTabs);
        double lift = AlignTitleBarTop(st, main);
        if (lift >= 0) {
            if (topTabs) {
                LiftSidebarHeader(st, root, 0);
                continue;
            }
            // The sidebar's top row (logo, space name...) is centered on the toolbar: Dia's own layout has it
            // 2 px higher than the toolbar's buttons (a 44 px row against a 40 px toolbar 4 px lower), so it's
            // measured rather than lifted by the toolbar's lift.
            double headerLift = lift;
            try {
                auto header = st.header.get();
                if (!header || header.XamlRoot() != root) header = FindInRoot(L"WindowDragHeader", root);
                if (header && active.ActualHeight() > 1 && header.ActualHeight() > 1) {
                    double ours = st.headerLifted ? st.headerDia.Top - header.Margin().Top : 0;  // already applied
                    double headerMid = header.TransformToVisual(nullptr).TransformPoint({0, 0}).Y +
                                       header.ActualHeight() / 2 + ours;
                    double barMid = active.TransformToVisual(nullptr).TransformPoint({0, 0}).Y + active.ActualHeight() / 2;
                    double m = std::round(headerMid - barMid);
                    if (m >= 0 && m <= 12) headerLift = m;
                }
            } catch (...) {
            }
            LiftSidebarHeader(st, root, headerLift);
        }
    } catch (winrt::hresult_error const& e) {
        // One window's trouble stays here: the other windows, and the rest of the tick, carry on.
        static int logged = 0;
        if (logged < 20) logged++, Log("title bar: error 0x%08lx", (unsigned long)e.code());
    }
}

static thread_local bool t_titlePending = false;
static thread_local winrt::event_token t_titleToken{};
// A tab's view (with its own toolbar) just came in: move its toolbar up before the frame is drawn.
void ScheduleTitleBar() {
    if (t_titlePending || !TitleBarMoveOn()) return;
    t_titlePending = true;
    t_titleToken = muxm::CompositionTarget::Rendering([](auto&&, auto&&) {
        muxm::CompositionTarget::Rendering(t_titleToken);
        t_titlePending = false;
        try {
            UpdateTitleBar();
        } catch (...) {
        }
    });
}

// ---------------------------------------------------------------- window buttons (minimize/maximize/close)
// Hidden window buttons must also stop being buttons: Dia registers their areas with Windows
// (InputNonClientPointerSource), so a click on the empty spot would still minimize or close Dia. While
// hidden, those regions are cleared; Dia's latest ones are put back when the buttons return.

thread_local std::map<InstanceHandle, CaptionState> t_caption;
static const mui::NonClientRegionKind kButtonKinds[] = {
    mui::NonClientRegionKind::Close, mui::NonClientRegionKind::Minimize, mui::NonClientRegionKind::Maximize};

void ProbeRegions(std::ostringstream& o) {
    for (auto& [h, c] : t_caption) {
        if (!c.src) continue;
        o << "pageLeft=" << c.pageLeft << " trimmed=" << c.captionTrimmed << "\n";
        const char* names[] = {"Close", "Maximize", "Minimize", "Icon", "Caption", "TopBorder", "LeftBorder",
                               "BottomBorder", "RightBorder", "Passthrough"};  // (NonClientRegionKind's order)
        for (int k = 0; k <= 9; k++) {
            auto rects = c.src.GetRegionRects((mui::NonClientRegionKind)k);
            if (!rects.size()) continue;
            o << "  " << names[k] << ":";
            for (auto r : rects) o << " [" << r.X << "," << r.Y << " " << r.Width << "x" << r.Height << "]";
            o << "\n";
        }
    }
}

void TrimCaption(CaptionState& c) {
    if (!c.src) return;
    auto rects = c.src.GetRegionRects(mui::NonClientRegionKind::Caption);
    std::vector<winrt::Windows::Graphics::RectInt32> keep;
    bool changed = false;
    for (auto r : rects) {
        if (r.X >= c.pageLeft) { changed = true; continue; }            // over the page: drop
        if (r.X + r.Width > c.pageLeft) r.Width = c.pageLeft - r.X, changed = true;  // straddles: clip
        keep.push_back(r);
    }
    if (!changed) return;
    if (!c.captionTrimmed) c.diaCaption.assign(rects.begin(), rects.end());
    c.self = true;
    c.src.SetRegionRects(mui::NonClientRegionKind::Caption, keep);
    c.self = false;
    c.captionTrimmed = true;
}

void UntrimCaption(CaptionState& c) {
    if (!c.src || !c.captionTrimmed) return;
    c.self = true;
    c.src.SetRegionRects(mui::NonClientRegionKind::Caption, c.diaCaption);
    c.self = false;
    c.captionTrimmed = false;
}

static void ClearButtonRegions(CaptionState& c) {
    if (!c.src) return;
    c.self = true;
    for (auto k : kButtonKinds) {
        auto rects = c.src.GetRegionRects(k);
        if (rects.size()) c.saved[(int)k] = std::vector<winrt::Windows::Graphics::RectInt32>(rects.begin(), rects.end());
        c.src.ClearRegionRects(k);
    }
    c.self = false;
}

static void RestoreButtonRegions(CaptionState& c) {
    if (!c.src) return;
    c.self = true;
    for (auto& [k, rects] : c.saved)
        if (!rects.empty()) c.src.SetRegionRects((mui::NonClientRegionKind)k, rects);
    c.self = false;
}

// Find the window-button grid for every browser window and remember it.
static void FindCaptions() {
    for (auto it = t_caption.begin(); it != t_caption.end();) {
        auto grid = it->second.grid.get();
        if (grid && grid.XamlRoot()) {
            ++it;
            continue;
        }
        if (it->second.src) {
            try {
                it->second.src.RegionsChanged(it->second.token);
            } catch (...) {
            }
        }
        it = t_caption.erase(it);
    }
    for (auto h : FindNodes(L"MinimizeButton")) {
        InstanceHandle grid = Engine_Parent(h);
        if (Engine_Name(grid) != L"RootGrid" || t_caption.count(grid)) continue;
        auto fe = Obj<mux::FrameworkElement>(grid);
        if (!fe) continue;
        auto root = fe.XamlRoot();
        if (!root) continue;
        CaptionState c;
        c.grid = winrt::make_weak(fe);
        try {
            auto environment = root.ContentIslandEnvironment();
            if (environment) c.src = mui::InputNonClientPointerSource::GetForWindowId(environment.AppWindowId());
        } catch (...) {
        }
        Log("window buttons: found grid, region source %s", c.src ? "ok" : "missing");
        t_caption[grid] = c;
        if (auto& cs = t_caption[grid]; cs.src) {
            cs.token = cs.src.RegionsChanged([grid](auto&&, mui::NonClientRegionsChangedEventArgs const&) {
                auto it = t_caption.find(grid);
                if (it == t_caption.end() || it->second.self) return;
                if (it->second.captionTrimmed) {
                    it->second.captionTrimmed = false;  // Dia set fresh ones: these are now Dia's
                    TrimCaption(it->second);
                }
                if (it->second.hidden) ClearButtonRegions(it->second);  // keep hidden buttons unclickable
            });
        }
    }
}

// The hidden toolbar's slide: quick coming down, a little slower going away.
static const double kShowMs = 130, kHideMs = 180;
double SlideMs(bool show) { return show ? kShowMs : kHideMs; }

// Show or hide one window's buttons. `animate`: they slide up and back down by `dist` (the toolbar's
// height) with the toolbar, in its time and easing, fading as they go.
static void SetCaptionHidden(CaptionState& c, bool hide, bool animate, double dist) {
    auto fe = c.grid.get();
    if (!fe || c.hidden == hide) return;
    c.hidden = hide;
    try {
        using winrt::Microsoft::UI::Xaml::Hosting::ElementCompositionPreview;
        ElementCompositionPreview::SetIsTranslationEnabled(fe, true);
        auto visual = ElementCompositionPreview::GetElementVisual(fe);
        float y = hide ? -(float)(std::max)(dist, 1.0) : 0.0f;
        if (animate) {
            auto comp = visual.Compositor();
            auto ease = comp.CreateCubicBezierEasingFunction({0.215f, 0.61f}, {0.355f, 1.0f});
            auto ms = std::chrono::milliseconds((int)SlideMs(!hide));
            auto fade = comp.CreateScalarKeyFrameAnimation();
            fade.InsertKeyFrame(1.0f, hide ? 0.0f : 1.0f, ease);
            fade.Duration(ms);
            visual.StartAnimation(L"Opacity", fade);
            auto slide = comp.CreateVector3KeyFrameAnimation();  // from wherever it is now
            slide.InsertKeyFrame(1.0f, {0.0f, y, 0.0f}, ease);
            slide.Duration(ms);
            visual.StartAnimation(L"Translation", slide);
        } else {
            visual.StopAnimation(L"Opacity");
            visual.Opacity(hide ? 0.0f : 1.0f);
            visual.StopAnimation(L"Translation");
            visual.Properties().InsertVector3(L"Translation", {0.0f, 0.0f, 0.0f});  // hidden in place
        }
    } catch (...) {
    }
    fe.IsHitTestVisible(!hide);
    if (hide) ClearButtonRegions(c);
    else RestoreButtonRegions(c);
}

// Dia draws each button's hover background inset (4px from the top, and from the right on Close), so the
// buttons don't reach the window's corner. Stretch that background to fill the whole button. The buttons
// are also 4px taller than the toolbar strip behind them, so they're cut to its height.
// Close has a rounded top-right corner to follow the window's corner; when the window is maximized or full
// screen the window has square corners, so Close does too.
static bool WindowFillsScreen(const mux::FrameworkElement& el) {
    try {
        // An element can outlive its window and lose its XAML root during teardown.
        if (!el) return false;
        auto root = el.XamlRoot();
        if (!root) return false;
        auto environment = root.ContentIslandEnvironment();
        if (!environment) return false;
        auto id = environment.AppWindowId();
        HWND top = GetAncestor((HWND)(uintptr_t)id.Value, GA_ROOT);
        if (!top) return false;
        if (IsZoomed(top)) return true;
        MONITORINFO mi{sizeof(mi)};
        RECT r;
        if (!GetWindowRect(top, &r) || !GetMonitorInfoW(MonitorFromWindow(top, MONITOR_DEFAULTTONEAREST), &mi)) return false;
        return r.left <= mi.rcMonitor.left && r.top <= mi.rcMonitor.top && r.right >= mi.rcMonitor.right &&
               r.bottom >= mi.rcMonitor.bottom;
    } catch (...) {
        return false;
    }
}

static void SetCloseCorner(const mux::DependencyObject& el, bool square) {
    static thread_local mux::CornerRadius diaRadius{0, 3, 0, 0};  // Dia's own, learned when first seen
    auto set = [&](mux::CornerRadius cur, auto apply) {
        bool isSquare = !cur.TopLeft && !cur.TopRight && !cur.BottomRight && !cur.BottomLeft;
        if (!isSquare && !square) diaRadius = cur;
        mux::CornerRadius want = square ? mux::CornerRadius{0, 0, 0, 0} : diaRadius;
        if (cur.TopLeft != want.TopLeft || cur.TopRight != want.TopRight || cur.BottomRight != want.BottomRight ||
            cur.BottomLeft != want.BottomLeft)
            apply(want);
    };
    if (auto c = el.try_as<muxc::Control>()) set(c.CornerRadius(), [&](mux::CornerRadius r) { c.CornerRadius(r); });
    else if (auto b = el.try_as<muxc::Border>()) set(b.CornerRadius(), [&](mux::CornerRadius r) { b.CornerRadius(r); });
}

// stripTop: the toolbar strip's top in window DIPs, where it rests (NaN when unknown).
static void GlueCaptionButtons(const mux::FrameworkElement& grid, double height, double stripTop) {
    bool square = WindowFillsScreen(grid);
    int n = muxm::VisualTreeHelper::GetChildrenCount(grid);
    for (int i = 0; i < n; i++) {
        auto child = muxm::VisualTreeHelper::GetChild(grid, i);
        auto btn = child.try_as<muxc::Button>();
        double inset = 0;  // from the button's top down to the strip's
        if (btn && height > 1) {
            if (!std::isnan(stripTop)) {
                try {
                    // Where the button rests: the grid's own slide (SetCaptionHidden) left out, so the inset
                    // stays the same while the buttons are slid away and back.
                    auto parent = muxm::VisualTreeHelper::GetParent(grid).try_as<mux::UIElement>();
                    if (!parent) throw winrt::hresult_error();
                    double top = parent.TransformToVisual(nullptr).TransformPoint({0, 0}).Y + grid.ActualOffset().y +
                                 btn.ActualOffset().y;
                    inset = std::round(stripTop - top);
                    if (inset < 0 || inset > 8) inset = 0;  // the strip slid away, or not this row
                } catch (...) {
                }
            }
            // As tall as the strip, plus the gap above it: the hover box matches the strip, and the button
            // still takes clicks up to the window's top edge.
            double want = height + inset;
            if (std::isnan(btn.Height()) || std::abs(btn.Height() - want) > 0.1) btn.Height(want);
            if (btn.VerticalAlignment() != mux::VerticalAlignment::Top) btn.VerticalAlignment(mux::VerticalAlignment::Top);
        }
        auto bg = FindVisual(child, [](const mux::DependencyObject& d) {
            auto fe = d.try_as<mux::FrameworkElement>();
            return fe && fe.Name() == L"BackgroundBorder";
        }).try_as<mux::FrameworkElement>();
        if (btn && btn.Name() == L"CloseButton") {
            SetCloseCorner(btn, square);
            if (bg) SetCloseCorner(bg, square);
        }
        if (!bg) continue;
        auto m = bg.Margin();
        if (m.Left || m.Top != inset || m.Right || m.Bottom) bg.Margin({0, inset, 0, 0});
        if (!std::isnan(bg.Width())) bg.Width(std::numeric_limits<double>::quiet_NaN());
        if (!std::isnan(bg.Height())) bg.Height(std::numeric_limits<double>::quiet_NaN());
        if (bg.HorizontalAlignment() != mux::HorizontalAlignment::Stretch) bg.HorizontalAlignment(mux::HorizontalAlignment::Stretch);
        if (bg.VerticalAlignment() != mux::VerticalAlignment::Stretch) bg.VerticalAlignment(mux::VerticalAlignment::Stretch);
        // Dia's template sets the glyph 4 px down for its own inset: with another one (none with the toolbar
        // lifted, the thin Arc title bar) it sat off center. Shifted (a render offset, so layout doesn't
        // change) to the background's middle.
        auto cp = FindVisual(child, [](const mux::DependencyObject& d) {
            auto fe = d.try_as<mux::FrameworkElement>();
            return fe && fe.Name() == L"ContentPresenter";
        }).try_as<mux::FrameworkElement>();
        if (!cp || bg.ActualHeight() < 1 || cp.ActualHeight() < 1) continue;
        try {
            // Layout offsets in their shared parent (no transforms in them), so our own shift isn't measured.
            double bgMid = bg.ActualOffset().y + bg.ActualHeight() / 2;
            double cpMid = cp.ActualOffset().y + cp.ActualHeight() / 2;
            float dy = (float)std::round(bgMid - cpMid);
            auto t = cp.Translation();
            if (std::abs(t.y - dy) > 0.1f) cp.Translation({t.x, dy, t.z});
        } catch (...) {
        }
    }
}

// ---- Top resize border, held back while the toolbar hides. Windows' top resize strip is the window's
// top 3-4 px, answered by a child window WinUI lays along the edge (InputNonClientPointerSource, HTTOP).
// Reaching up for the hidden toolbar, the pointer lands in it and turns into the resize arrow. Until the
// pointer has stayed at the top edge for a moment, that strip lets it through to the page (the toolbar
// comes down as usual); after that it resizes as before. The corners always resize.
static constexpr ULONGLONG kTopResizeDwellMs = 1500;
static thread_local bool t_holdTopResize = false;  // the hidden toolbar is on (set each tick)

static LRESULT CALLBACK TopResizeProc(HWND h, UINT msg, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR) {
    if (msg == WM_NCHITTEST) {
        LRESULT r = DefSubclassProc(h, msg, wp, lp);
        if (r != HTTOP || !t_holdTopResize || IsZoomed(GetAncestor(h, GA_ROOT))) return r;
        ULONGLONG at = Engine_PointerAtTopMs();
        static int logged = 0;
        if (logged < 20) logged++, Log("top resize: hit at %llu ms -> %s", at, at < kTopResizeDwellMs ? "held" : "resize");
        return at < kTopResizeDwellMs ? HTTRANSPARENT : r;
    }
    if (msg == WM_NCDESTROY) RemoveWindowSubclass(h, TopResizeProc, id);
    return DefSubclassProc(h, msg, wp, lp);
}

static void HookTopResize(CaptionState& c, const mux::XamlRoot& root) {
    if (c.resizeSink && IsWindow(c.resizeSink)) return;
    c.resizeSink = nullptr;
    HWND top = TopWindowFor(root);
    if (!top) return;
    HWND sink = FindWindowExW(top, nullptr, L"InputNonClientPointerSource", nullptr);
    if (!sink || GetWindowThreadProcessId(sink, nullptr) != GetCurrentThreadId()) return;  // must be its thread
    if (SetWindowSubclass(sink, TopResizeProc, 2, 0)) {
        c.resizeSink = sink;
        Log("top resize: hooked the border window");
    }
}

// ---- Toolbar in the title bar with the toolbar kept in the page card (Hide toolbar, the Arc URL bar in the
// sidebar). Without Edge-to-edge Dia keeps the page area a few pixels below the window's top, and the
// see-through toolbar strip with it: the title bar had that gap on top, so its contents sat low against the
// window buttons. As when the toolbar moves up into its own row (AlignTitleBarTop), the gap closes, but only
// while the toolbar is out: its slide ends that much higher (BarAnim::lift), so the strip comes down level
// with the window buttons, and goes back to Dia's gap as it hides. The sidebar's top row (logo, back,
// forward) sits up at the strip's middle all the time, so it's level with the toolbar when that comes down
// and nothing in the sidebar jumps.

struct TitleGap {
    double buttonsTop = std::numeric_limits<double>::quiet_NaN();  // the window buttons' top at rest
    winrt::weak_ref<mux::FrameworkElement> header;                  // the sidebar's WindowDragHeader
    double headerLift = 0;  // how far it goes up while the toolbar is out (measured)
    double headerY = 0;     // where it's been sent (0 = Dia's place)
};
static thread_local std::map<void*, TitleGap> t_titleGaps;  // by window (XamlRoot)

static bool TitleGapWanted() {
    return TitleBarOn() && !Ui_State(L"split") && !TitleBarMoveOn() && !Engine_TweakOn(L"edgeToEdge") &&
           (Engine_TweakOn(L"hideToolbar") || ArcSidebarOn());
}

// The gap to close in this window (0: none), from where the page area starts and the window buttons' top.
double TitleGapFor(const mux::FrameworkElement& group, double groupTop) {
    if (!TitleGapWanted()) return 0;
    auto root = group.XamlRoot();
    if (!root || IsPeekRoot(root)) return 0;
    auto it = t_titleGaps.find(winrt::get_abi(root));
    if (it == t_titleGaps.end() || std::isnan(it->second.buttonsTop)) return 0;
    try {
        auto main = muxm::VisualTreeHelper::GetParent(group).try_as<mux::UIElement>();
        if (!main) return 0;
        double top = main.TransformToVisual(nullptr).TransformPoint({0, 0}).Y + groupTop;  // the group's, unmoved
        double gap = std::round(top - it->second.buttonsTop);
        return gap > 0 && gap <= 8 ? gap : 0;
    } catch (...) {
        return 0;
    }
}

// Sends the sidebar's top row up (toolbar out) or back to Dia's place, sliding in `ms` (0: at once).
static void MoveTitleHeader(const mux::XamlRoot& root, bool up, double ms) {
    auto it = root ? t_titleGaps.find(winrt::get_abi(root)) : t_titleGaps.end();
    if (it == t_titleGaps.end()) return;
    auto& g = it->second;
    auto header = g.header.get();
    if (!header) return;
    double y = up ? -g.headerLift : 0;
    if (std::abs(y - g.headerY) < 0.5) return;
    g.headerY = y;
    try {
        using winrt::Microsoft::UI::Xaml::Hosting::ElementCompositionPreview;
        ElementCompositionPreview::SetIsTranslationEnabled(header, true);
        auto v = ElementCompositionPreview::GetElementVisual(header);
        if (ms <= 0) {
            v.StopAnimation(L"Translation");
            v.Properties().InsertVector3(L"Translation", {0.0f, (float)y, 0.0f});
            return;
        }
        auto c = v.Compositor();
        auto anim = c.CreateVector3KeyFrameAnimation();  // from wherever it is now
        anim.InsertKeyFrame(1.0f, {0.0f, (float)y, 0.0f}, c.CreateCubicBezierEasingFunction({0.215f, 0.61f}, {0.355f, 1.0f}));
        anim.Duration(std::chrono::milliseconds((int)ms));
        v.StartAnimation(L"Translation", anim);
    } catch (...) {
    }
}

// buttonsTop: the window buttons' top at rest (window DIPs). stripTop, barH: the toolbar strip where it
// rests when out.
static void UpdateTitleGap(const mux::XamlRoot& root, double buttonsTop, double stripTop, double barH) {
    void* key = winrt::get_abi(root);
    auto it = t_titleGaps.find(key);
    if (!TitleGapWanted() || std::isnan(buttonsTop)) {
        if (it != t_titleGaps.end()) MoveTitleHeader(root, false, 0), t_titleGaps.erase(it);
        return;
    }
    if (it == t_titleGaps.end()) it = t_titleGaps.emplace(key, TitleGap{}).first;
    auto& g = it->second;
    g.buttonsTop = buttonsTop;
    // The sidebar's top row, centered on the strip.
    if (std::isnan(stripTop) || barH < 1) return;
    auto header = g.header.get();
    if (!header || header.XamlRoot() != root) {
        header = FindInRoot(L"WindowDragHeader", root);
        if (!header) return;
        g.header = winrt::make_weak(header);
        g.headerLift = 0, g.headerY = 0;
    }
    auto btn = FindVisual(header, [](const mux::DependencyObject& d) {
        auto b = d.try_as<muxc::Button>();
        return b && b.Visibility() == mux::Visibility::Visible && b.ActualHeight() > 1;
    }).try_as<mux::FrameworkElement>();
    auto parent = muxm::VisualTreeHelper::GetParent(header).try_as<mux::UIElement>();
    if (!btn || !parent) return;
    try {
        // Layout positions only: the row's own lift (MoveTitleHeader) left out.
        // (and the button's own nudge, AlignSidebarHeader, which follows this lift)
        double mid = parent.TransformToVisual(nullptr).TransformPoint({0, 0}).Y + header.ActualOffset().y +
                     btn.TransformToVisual(header).TransformPoint({0, (float)(btn.ActualHeight() / 2)}).Y -
                     btn.Translation().y;
        double lift = std::round(mid - (stripTop + barH / 2));
        g.headerLift = lift > 0 && lift <= 12 ? lift : 0;
    } catch (...) {
    }
    // Always up, toolbar out or not, so nothing in the sidebar moves when it comes down.
    MoveTitleHeader(root, true, 0);
}

// ---- The sidebar's top row level with the toolbar. Dia's header buttons (the logo / app menu, ⋯ or
// Tidy's broom) draw their 32 px box 4 px below the top of the 44 px row, so their icons sit 2 px under
// the toolbar's (and the toolbar's height and place change with Toolbar height, Toolbar in the title bar
// and Hide toolbar). Each is nudged (Translation) so its box's middle is level with the toolbar buttons'.
static thread_local std::vector<winrt::weak_ref<mux::UIElement>> t_headerAligned;

// The middle of a button's hover box (BackgroundBorder; BackgroundRect in the space switcher), in window
// DIPs, with its own Translation.
static double BoxMid(const mux::FrameworkElement& b) {
    auto box = FindByName(b, L"BackgroundBorder").try_as<mux::FrameworkElement>();
    if (!box || box.ActualHeight() < 1) box = FindByName(b, L"BackgroundRect").try_as<mux::FrameworkElement>();
    if (!box || box.ActualHeight() < 1) box = b;
    return box.TransformToVisual(nullptr).TransformPoint({0, (float)(box.ActualHeight() / 2)}).Y;
}

void AlignSidebarHeader() {
    bool on = Engine_TweakOn(L"toolbarHeight") || TitleBarOn() || Engine_TweakOn(L"arcUrlBar") ||
              Engine_TweakOn(L"hideToolbar");
    t_headerAligned.erase(std::remove_if(t_headerAligned.begin(), t_headerAligned.end(), [](auto& w) { return !w.get(); }),
                          t_headerAligned.end());
    if (!on) {
        for (auto& w : t_headerAligned)
            if (auto el = w.get()) el.Translation({0, 0, 0});
        t_headerAligned.clear();
        return;
    }
    for (auto h : FindNodes(L"WindowDragHeader")) {
        auto header = Obj<mux::FrameworkElement>(h);
        if (!header || !header.XamlRoot() || header.ActualHeight() < 1 || !ShownOnScreen(header)) continue;
        auto root = header.XamlRoot();
        if (IsPeekRoot(root)) continue;
        // The row's own lift (MoveTitleHeader, a composition offset that TransformToVisual leaves out).
        double lift = 0;
        if (auto it = t_titleGaps.find(winrt::get_abi(root)); it != t_titleGaps.end()) lift = it->second.headerY;
        double target = std::numeric_limits<double>::quiet_NaN();
        for (auto name : {L"BackButton", L"ReloadButton", L"ForwardButton"}) {
            for (auto th : FindNodes(name)) {
                auto tb = Obj<mux::FrameworkElement>(th);
                if (!tb || tb.XamlRoot() != root || tb.ActualHeight() < 1 || !ShownOnScreen(tb)) continue;
                target = BoxMid(tb) + (InsideOf(tb, header) ? lift : 0);  // (Arc for Mac moves them into the row)
                break;
            }
            if (!std::isnan(target)) break;
        }
        // No toolbar to measure (Hide toolbar has it away, as when Dia starts): the row's own middle, for
        // what hasn't been lined up yet; what has keeps its last nudge until the toolbar is back.
        double rowMid = header.TransformToVisual(nullptr).TransformPoint({0, (float)(header.ActualHeight() / 2)}).Y + lift;
        bool measured = !std::isnan(target) && std::abs(target - rowMid) <= 14;
        int n = muxm::VisualTreeHelper::GetChildrenCount(header);
        for (int i = 0; i < n; i++) {
            // Dia's buttons in the row, the space / profile name (HeaderContentHost), and Centered's
            // borrowed sidebar toggle container (diatweaksArcWinHeaderLeft).
            auto b = muxm::VisualTreeHelper::GetChild(header, i).try_as<mux::FrameworkElement>();
            if (!b) continue;
            auto nm = std::wstring_view(b.Name());
            bool arcHeaderToggle = nm == L"diatweaksArcWinHeaderLeft";
            if (!(b.try_as<muxc::Button>() || nm == L"HeaderContentHost" || nm == L"OverflowButtonHost" ||
                  arcHeaderToggle) ||
                (!arcHeaderToggle && nm.rfind(L"diatweaks", 0) == 0) ||
                b.Visibility() != mux::Visibility::Visible || b.ActualHeight() < 1)
                continue;
            bool known = std::any_of(t_headerAligned.begin(), t_headerAligned.end(), [&](auto& w) { return w.get() == b; });
            if (!measured && known) continue;
            float now = b.Translation().y;
            auto measure = b;
            if (arcHeaderToggle)
                if (auto btn = FindByName(b, L"SidebarToggleButton"); btn && btn.Visibility() == mux::Visibility::Visible && btn.ActualHeight() >= 1)
                    measure = btn;
            double mid = BoxMid(measure) - now + lift;
            double want = std::round(((measured ? target : rowMid) - mid) * 2) / 2;
            if (std::abs(want) > 12) continue;
            if (std::abs(now - want) > 0.25) b.Translation({0, (float)want, 0});
            if (!known) t_headerAligned.push_back(winrt::make_weak<mux::UIElement>(b));
        }
    }
}

// The window buttons are drawn above the toolbar strip: their branch of the window's tree comes after the
// one holding the page and its toolbar. Since Dia 1.7 the page's branch can end up painted above them
// (a higher z-index), and the shown toolbar then covers the buttons: they still work (the clicks go to
// their non-client regions) but can't be seen. Put the buttons' branch back just above the page's.
static void KeepCaptionAbove(const mux::FrameworkElement& grid, const mux::FrameworkElement& bar) {
    if (!grid || !bar) return;
    std::vector<mux::DependencyObject> barChain;
    for (mux::DependencyObject d = bar; d; d = muxm::VisualTreeHelper::GetParent(d)) barChain.push_back(d);
    mux::DependencyObject mine = grid;
    for (auto parent = muxm::VisualTreeHelper::GetParent(mine); parent;
         mine = parent, parent = muxm::VisualTreeHelper::GetParent(parent)) {
        auto it = std::find(barChain.begin(), barChain.end(), parent);
        if (it == barChain.end()) continue;
        if (it == barChain.begin()) return;  // (the buttons inside the toolbar: nothing to do)
        auto panel = parent.try_as<muxc::Panel>();
        auto myLayer = mine.try_as<mux::UIElement>();
        auto barLayer = (*std::prev(it)).try_as<mux::UIElement>();
        if (!panel || !myLayer || !barLayer) return;
        uint32_t myIndex = 0, barIndex = 0;
        panel.Children().IndexOf(myLayer, myIndex);
        panel.Children().IndexOf(barLayer, barIndex);
        int myZ = muxc::Canvas::GetZIndex(myLayer), barZ = muxc::Canvas::GetZIndex(barLayer);
        bool covered = barZ > myZ || (barZ == myZ && barIndex > myIndex);
        if (!covered) return;
        static thread_local bool logged = false;
        if (!logged) {
            logged = true;
            Log("window buttons: under the page (z %d at %u, page z %d at %u): raised", myZ, myIndex, barZ, barIndex);
        }
        muxc::Canvas::SetZIndex(myLayer, barZ + 1);
        return;
    }
}

// For the "Hide window buttons" tweak (no animation) and for windows with no hidden toolbar.
// barShift: how far the window's hidden toolbar is moved from where it rests (0 if it isn't managed, NaN
// mid-slide).
void UpdateCaptionButtons(const std::function<bool(const mux::FrameworkElement&)>& toolbarHidden,
                                 const std::function<double(const mux::FrameworkElement&)>& barShift) {
    FindCaptions();
    bool always = Engine_TweakOn(L"hideWindowButtons");
    t_holdTopResize = Engine_TweakOn(L"hideToolbar") || ArcSidebarOn();
    for (auto& [h, c] : t_caption) {
        auto fe = c.grid.get();
        if (!fe) continue;
        auto root = fe.XamlRoot();
        if (!root) continue;
        if (t_holdTopResize) HookTopResize(c, root);
        double barH = 0;  // this window's toolbar strip
        double barTop = std::numeric_limits<double>::quiet_NaN();
        for (auto bh : FindNodes(L"NavigationBarHost"))
            if (auto bar = Obj<mux::FrameworkElement>(bh); bar && bar.XamlRoot() == root && bar.ActualHeight() > 1) {
                barH = bar.ActualHeight();
                try {
                    KeepCaptionAbove(fe, bar);
                    // Where the strip rests: the hidden toolbar's slide moves it, and the buttons must not
                    // follow it there (they'd lose the inset mid-slide and jump when it settles).
                    double shift = barShift(fe);
                    barTop = std::isnan(shift) ? c.restBarTop : bar.TransformToVisual(nullptr).TransformPoint({0, 0}).Y - shift;
                    if (!std::isnan(shift)) c.restBarTop = barTop;
                } catch (...) {
                }
                break;
            }
        GlueCaptionButtons(fe, barH, barTop);
        try {
            // The buttons' top at rest (their own slide, SetCaptionHidden, left out).
            double buttonsTop = std::numeric_limits<double>::quiet_NaN();
            auto parent = muxm::VisualTreeHelper::GetParent(fe).try_as<mux::UIElement>();
            for (int i = 0, n = muxm::VisualTreeHelper::GetChildrenCount(fe); parent && i < n; i++)
                if (auto btn = muxm::VisualTreeHelper::GetChild(fe, i).try_as<muxc::Button>(); btn && btn.ActualHeight() > 1) {
                    buttonsTop = parent.TransformToVisual(nullptr).TransformPoint({0, 0}).Y + fe.ActualOffset().y +
                                 btn.ActualOffset().y;
                    break;
                }
            if (IsPeekRoot(root)) buttonsTop = std::numeric_limits<double>::quiet_NaN();  // left as Dia has it
            UpdateTitleGap(root, buttonsTop, barTop, barH);
        } catch (...) {
        }
        bool hide = always || toolbarHidden(fe);
        if (hide != c.hidden) SetCaptionHidden(c, hide, !always, barH);
    }
}

// ---------------------------------------------------------------- menus closed by a page that's loading
// Dia makes a page's window on its own, still empty (0x0) and on top level, and only then puts it in the main
// window. In between it's activated for some 20 ms, and whatever was open (a menu, the floating bar) closes: seen
// mostly after a start, as tabs load. While something is open, such a window isn't activated.
static bool SomethingOpen(HWND page) {
    if (CommandBarShowing()) return true;
    for (auto h : FindNodes(L"ContentGroup"))
        if (auto fe = Obj<mux::FrameworkElement>(h); fe && fe.XamlRoot())
            if (muxm::VisualTreeHelper::GetOpenPopupsForXamlRoot(fe.XamlRoot()).Size()) return true;
    GUITHREADINFO info{sizeof info};
    if (GetGUIThreadInfo(GetCurrentThreadId(), &info) && (info.flags & (GUI_INMENUMODE | GUI_POPUPMENUMODE))) return true;
    // A page's context menu: a window of Chromium's that belongs to another.
    struct Find { HWND page; bool found; } find{page, false};
    EnumThreadWindows(GetCurrentThreadId(), [](HWND w, LPARAM p) -> BOOL {
        auto& f = *reinterpret_cast<Find*>(p);
        wchar_t cls[32];
        RECT r;
        if (w == f.page || !IsWindowVisible(w) || !GetWindow(w, GW_OWNER) || !GetWindowRect(w, &r) || r.right <= r.left) return TRUE;
        if (GetClassNameW(w, cls, ARRAYSIZE(cls)) && !wcsncmp(cls, L"Chrome_WidgetWin_", 17)) f.found = true;
        return !f.found;
    }, reinterpret_cast<LPARAM>(&find));
    return find.found;
}

static LRESULT CALLBACK ActivateProc(int code, WPARAM wp, LPARAM lp) {
    if (code == HCBT_ACTIVATE && !Engine_Disabled()) {
        HWND w = reinterpret_cast<HWND>(wp);
        wchar_t cls[32];
        RECT r{};
        if (GetClassNameW(w, cls, ARRAYSIZE(cls)) && !wcscmp(cls, L"Chrome_WidgetWin_1") && !GetWindow(w, GW_OWNER) &&
            GetAncestor(w, GA_PARENT) == GetDesktopWindow() && GetWindowRect(w, &r) && r.right == r.left && r.bottom == r.top) {
            bool open = false;
            try { open = SomethingOpen(w); } catch (...) {}
            if (open) return Log("page window: not activated, something is open"), 1;
        }
    }
    return CallNextHookEx(nullptr, code, wp, lp);
}

void KeepMenusOpen() {
    static thread_local HHOOK hook = SetWindowsHookExW(WH_CBT, ActivateProc, nullptr, GetCurrentThreadId());
    (void)hook;
}
