// ui_arc.cpp - the Arc URL bar and the Arc (Windows) URL bar.

#include "ui_common.h"

// ---------------------------------------------------------------- Arc URL bar
// Arc-style sidebar: Dia's own sidebar toggle, back/forward/reload buttons and its real address
// field (with its suggestions, bookmark and site-menu buttons) are moved out of the top toolbar into two
// rows under the sidebar header; the top toolbar is then hidden. Like Arc's single-toolbar mode, the
// real elements are moved (not copied), so everything keeps working. Turning the patch off puts each
// element back exactly where it was.

SavedProp SaveProp(const mux::FrameworkElement& fe, const mux::DependencyProperty& dp) {
    SavedProp s{winrt::make_weak(fe), dp};
    if (auto be = fe.GetBindingExpression(dp)) s.binding = be.ParentBinding();
    else s.local = fe.ReadLocalValue(dp);
    return s;
}

void PutBack(const SavedProp& s) {
    auto fe = s.el.get();
    if (!fe || !s.dp) return;
    try {
        if (s.binding) fe.SetBinding(s.dp, s.binding);
        else if (s.local && s.local != mux::DependencyProperty::UnsetValue()) fe.SetValue(s.dp, s.local);
        else fe.ClearValue(s.dp);
    } catch (...) {
        try {
            fe.ClearValue(s.dp);
        } catch (...) {
        }
    }
}

static void RestoreAddress(HiddenAddress& display) {
    auto el = display.el;
    if (!el) return;
    el.UnregisterPropertyChangedCallback(mux::UIElement::OpacityProperty(), display.opacityToken);
    el.UnregisterPropertyChangedCallback(mux::UIElement::ClipProperty(), display.clipToken);
    if (display.textWatched)
        if (auto box = el.try_as<muxc::RichEditBox>()) box.TextChanged(display.textToken);
    for (auto* p : {&display.opacity, &display.clip, &display.hit, &display.tab}) PutBack(*p);
    display = {};
}

static void HideAddress(HiddenAddress& display, const mux::FrameworkElement& el, bool displayOnly) {
    if (display.el == el) return;
    RestoreAddress(display);
    if (!el) return;
    display.el = el;
    display.opacity = SaveProp(el, mux::UIElement::OpacityProperty());
    display.clip = SaveProp(el, mux::UIElement::ClipProperty());
    muxm::RectangleGeometry none;
    none.Rect({0, 0, 0, 0});
    // Dia animates the text and may replace its clip on hover. Guard both properties before paint.
    display.opacityToken = el.RegisterPropertyChangedCallback(mux::UIElement::OpacityProperty(),
        [](mux::DependencyObject const& o, auto&&) {
            auto u = o.as<mux::UIElement>();
            if (u.Opacity() != 0) u.Opacity(0);
        });
    display.clipToken = el.RegisterPropertyChangedCallback(mux::UIElement::ClipProperty(),
        [none](mux::DependencyObject const& o, auto&&) {
            auto u = o.as<mux::UIElement>();
            if (u.Clip() != none) u.Clip(none);
        });
    el.Opacity(0);
    el.Clip(none);
    if (displayOnly) {
        display.hit = SaveProp(el, mux::UIElement::IsHitTestVisibleProperty());
        el.IsHitTestVisible(false);
        if (auto c = el.try_as<muxc::Control>()) {
            display.tab = SaveProp(el, mux::UIElement::IsTabStopProperty());
            c.IsTabStop(false);
        }
    }
}

// Takes el out of its panel. Once that panel has left the window (in a tab Dia dropped), VisualTreeHelper
// finds no parent, so the panel we put it in (`known`) is tried too.
void Detach(const mux::UIElement& el, const muxc::Panel& known) {
    uint32_t i;
    for (auto p : {muxm::VisualTreeHelper::GetParent(el).try_as<muxc::Panel>(), known})
        if (p && p.Children().IndexOf(el, i)) {
            p.Children().RemoveAt(i);
            return;
        }
}

thread_local std::map<InstanceHandle, ArcState> t_arc;

mux::FrameworkElement FindInRoot(const wchar_t* name, const mux::XamlRoot& root) {
    for (auto h : FindNodes(name))
        if (auto fe = Obj<mux::FrameworkElement>(h); fe && fe.XamlRoot() == root) return fe;
    return nullptr;
}

mux::FrameworkElement FindByName(const mux::DependencyObject& under, const wchar_t* name) {
    return FindVisual(under, [name](const mux::DependencyObject& d) {
        auto fe = d.try_as<mux::FrameworkElement>();
        return fe && fe.Name() == name;
    }).try_as<mux::FrameworkElement>();
}

mux::FrameworkElement FindByNameCached(const mux::DependencyObject& under, const wchar_t* name) {
    if (!under) return nullptr;
    struct Found {
        winrt::weak_ref<mux::DependencyObject> under;
        winrt::weak_ref<mux::FrameworkElement> el;
        bool any = false;
    };
    static thread_local std::map<std::pair<void*, std::wstring>, Found> cache;
    static thread_local unsigned long long revision = ~0ull;
    static thread_local ULONGLONG since = 0;
    // (Also dropped every 2 s, for changes in parts that aren't in the window, which aren't reported.)
    auto rev = Engine_TreeRevision();
    auto now = GetTickCount64();
    if (rev != revision || now - since >= 2000) cache.clear(), revision = rev, since = now;
    auto key = std::make_pair(winrt::get_abi(under), std::wstring(name));
    if (auto it = cache.find(key); it != cache.end() && it->second.under.get() == under) {
        if (!it->second.any) return nullptr;
        if (auto el = it->second.el.get()) return el;
    }
    auto el = FindByName(under, name);
    Found f{winrt::make_weak(under)};
    if (el) f.el = winrt::make_weak(el), f.any = true;
    cache.insert_or_assign(std::move(key), std::move(f));
    return el;
}

static bool MoveInto(ArcState& st, const mux::FrameworkElement& el, const muxc::Panel& to, mux::Thickness margin,
                     mux::HorizontalAlignment halign) {
    auto from = muxm::VisualTreeHelper::GetParent(el).try_as<muxc::Panel>();
    if (!from) return false;
    uint32_t idx;
    if (!from.Children().IndexOf(el, idx)) return false;
    Moved m;
    m.el = winrt::make_weak(el.as<mux::UIElement>());
    m.from = winrt::make_weak(from);
    m.into = winrt::make_weak(to);
    m.index = idx;
    m.margin = SaveProp(el, mux::FrameworkElement::MarginProperty());
    m.halign = SaveProp(el, mux::FrameworkElement::HorizontalAlignmentProperty());
    m.context = SaveProp(el, mux::FrameworkElement::DataContextProperty());
    auto context = el.DataContext();
    el.DataContext(context);  // command bindings must keep the tab's context while the control is borrowed
    from.Children().RemoveAt(idx);
    el.Margin(margin);
    el.HorizontalAlignment(halign);
    to.Children().Append(el);
    st.moved.push_back(m);
    return true;
}

// Put the items we borrowed back into their tab's toolbar, last moved first so indexes line up.
static void ReturnMoved(ArcState& st) {
    for (auto& [w, brush] : st.tint)
        if (auto c = w.get()) c.Foreground(brush);
    st.tint.clear();
    for (auto& [w, dp, v] : st.iconTint)
        if (auto o = w.get()) o.SetValue(dp, v);
    st.iconTint.clear();
    if (auto f = st.flushed.get()) f.RenderTransform(st.flushedTransform);
    st.flushed = nullptr;
    st.flushedTransform = nullptr;
    st.trailingShown = true;
    RestoreAddress(st.display);
    if (auto hit = st.addressHit.get()) hit.IsHitTestVisible(true);
    st.addressHit = nullptr;
    for (auto& w : st.noFocusRing)
        if (auto u = w.get()) u.ClearValue(mux::UIElement::UseSystemFocusVisualsProperty());
    st.noFocusRing.clear();
    if (auto address = st.address.get()) {
        for (auto& k : st.addressKeys)
            if (address.Resources().HasKey(winrt::box_value(k))) address.Resources().Remove(winrt::box_value(k));
        address.RenderTransform(st.addressTransform);
        address.MaxWidth(st.addressMaxWidth);
        address.ClearValue(mux::FrameworkElement::RequestedThemeProperty());
        if (auto tr = FindByName(address, L"UrlBarTrailingStack")) {  // undo the hover fade
            tr.IsHitTestVisible(true);
            try {
                auto v = winrt::Microsoft::UI::Xaml::Hosting::ElementCompositionPreview::GetElementVisual(tr);
                v.StopAnimation(L"Opacity");
                v.Opacity(1.0f);
            } catch (...) {
            }
        }
    }
    st.address = nullptr;
    st.addressKeys.clear();
    for (auto& [w, z] : st.zSaved)
        if (auto el = w.get()) muxc::Canvas::SetZIndex(el, z);
    st.zSaved.clear();
    for (auto it = st.moved.rbegin(); it != st.moved.rend(); ++it) {
        auto el = it->keep ? it->keep : it->el.get();
        auto from = it->from.get();
        if (!el) continue;
        Detach(el, it->keepIn ? it->keepIn : it->into.get());
        if (it->pinned) {
            el.UnregisterPropertyChangedCallback(mux::UIElement::VisibilityProperty(), it->visToken);
            if (it->visBinding) el.as<mux::FrameworkElement>().SetBinding(mux::UIElement::VisibilityProperty(), it->visBinding);
            else if (it->visLocal && it->visLocal != mux::DependencyProperty::UnsetValue())
                el.SetValue(mux::UIElement::VisibilityProperty(), it->visLocal);
            else el.ClearValue(mux::UIElement::VisibilityProperty());
        } else if (auto fe = el.try_as<mux::FrameworkElement>(); fe && fe.Name() == L"SidebarToggleButton" && !Engine_TweakOn(L"hideSidebarButton")) {
            el.ClearValue(mux::UIElement::VisibilityProperty());
        }
        if (auto fe = el.try_as<mux::FrameworkElement>()) {
            PutBack(it->margin);
            PutBack(it->halign);
            if (fe.Name() == L"AssistantBarHost") {
                if (auto tr = FindByName(fe, L"UrlBarTrailingStack")) {  // undo the hover fade
                    tr.IsHitTestVisible(true);
                    try {
                        auto v = winrt::Microsoft::UI::Xaml::Hosting::ElementCompositionPreview::GetElementVisual(tr);
                        v.StopAnimation(L"Opacity");
                        v.Opacity(1.0f);
                    } catch (...) {
                    }
                }
            }
        }
        if (from) try {
                from.Children().InsertAt((std::min)(it->index, from.Children().Size()), el);
                PutBack(it->context);
            } catch (winrt::hresult_error const& e) {
                auto fe = el.try_as<mux::FrameworkElement>();
                auto p = muxm::VisualTreeHelper::GetParent(el).try_as<mux::FrameworkElement>();
                Log("arc: couldn't put %s back (0x%08lx), parent now %s %s", fe ? N(std::wstring(fe.Name())).c_str() : "?",
                    (unsigned long)e.code(), p ? N(std::wstring(p.Name())).c_str() : "-",
                    p ? N(std::wstring(winrt::get_class_name(p))).c_str() : "");
            }
    }
    for (auto& s : st.spaceSaved) PutBack(s);
    PutBack(st.trailingHit);
    PutBack(st.trailingOpacity);
    st.trailing = nullptr;
    st.trailingHit = {}, st.trailingOpacity = {};
    st.spaceSaved.clear();
    st.spaceUp = false;
    st.moved.clear();
    st.source = nullptr;
}

static void ArcOff(ArcState& st) {
    ReturnMoved(st);
    for (auto it = st.headerStyle.rbegin(); it != st.headerStyle.rend(); ++it) {
        auto& [w, dp, v] = *it;
        if (auto o = w.get()) {
            if (v && v != mux::DependencyProperty::UnsetValue()) o.SetValue(dp, v);
            else o.ClearValue(dp);
        }
    }
    st.headerStyle.clear();
    if (auto header = st.header.get())
        for (auto w : {st.left.get(), st.right.get()}) {
            uint32_t i;
            if (w && header.Children().IndexOf(w, i)) header.Children().RemoveAt(i);
        }
    auto paging = st.paging.get();
    if (auto bar = st.bar.get(); bar && paging) {
        uint32_t i;
        if (paging.Children().IndexOf(bar, i)) paging.Children().RemoveAt(i);
    }
    for (auto& [w, row] : st.shifted)
        if (auto fe = w.get()) muxc::Grid::SetRow(fe, row);
    st.shifted.clear();
    if (paging && paging.RowDefinitions().Size() > 3) paging.RowDefinitions().RemoveAt(1);
}

// Keeps the pill's label in step with Dia's address text and clear of the ☆ / ⋯ buttons.
// Has the mouse pointer left this element's window for another app (or the desktop)? Inside Dia's own
// windows XAML's pointer events track hover exactly (see TrackArcPointer); this only catches a leave
// they missed. It never decides from screen coordinates: converting those to XAML's got it wrong while
// the pointer was on the pill, which hid the ☆ / ⋯ buttons (and cancelled a click mid-press).
static bool PointerLeftWindow(const mux::FrameworkElement& el) {
    POINT pt;
    if (!el || !el.XamlRoot() || !GetCursorPos(&pt)) return false;
    HWND under = WindowFromPoint(pt);
    HWND root = under ? GetAncestor(under, GA_ROOT) : nullptr;
    DWORD pid = 0;
    if (root) GetWindowThreadProcessId(root, &pid);
    return pid != GetCurrentProcessId();  // our popups (menus, tooltips) count as still inside
}

// Pointer moves anywhere in the window (handled ones too): hover follows them, so a leave (or an
// enter) the pill's own events missed, e.g. while Dia moved its controls in, is caught on the next move.
static void TrackArcPointer(const mux::FrameworkElement& el);
static bool InBounds(const mux::FrameworkElement& el, mux::Input::PointerRoutedEventArgs const& e);

// Dia's address field for the pill: left in its toolbar in the sidebar (see ArcState::address).
static mux::FrameworkElement ArcHost(const ArcState& st) {
    if (auto address = st.address.get()) return address;
    auto url = st.url.get();
    return url ? FindByName(url, L"AssistantBarHost") : nullptr;
}

// ☆ / ⋯ fade in while the pointer is over the pill and out when it leaves (Arc's clean pill).
static void UpdateArcTrailing(ArcState& st, bool animate) {
    auto url = st.url.get();
    if (!url) return;
    auto host = ArcHost(st);
    auto trailing = host ? FindByName(host, L"UrlBarTrailingStack") : nullptr;
    if (!trailing) return;
    bool newTrailing = st.trailing != trailing;
    if (newTrailing) {
        PutBack(st.trailingHit);
        PutBack(st.trailingOpacity);
        st.trailing = trailing;
        st.trailingHit = SaveProp(trailing, mux::UIElement::IsHitTestVisibleProperty());
        st.trailingOpacity = SaveProp(trailing, mux::UIElement::OpacityProperty());
    }
    if (trailing.Opacity() != 1) trailing.Opacity(1);  // Dia's own hover binding; ours drives the fade
    bool show = st.hover;
    trailing.IsHitTestVisible(show);
    if (show == st.trailingShown && animate && !newTrailing) return;
    st.trailingShown = show;
    try {
        auto v = winrt::Microsoft::UI::Xaml::Hosting::ElementCompositionPreview::GetElementVisual(trailing);
        if (!animate || newTrailing) {
            v.StopAnimation(L"Opacity");
            v.Opacity(show ? 1.0f : 0.0f);
            return;
        }
        auto c = v.Compositor();
        auto fade = c.CreateScalarKeyFrameAnimation();
        fade.InsertKeyFrame(1.0f, show ? 1.0f : 0.0f);
        fade.Duration(std::chrono::milliseconds(show ? 120 : 180));
        v.StartAnimation(L"Opacity", fade);
    } catch (...) {
    }
}

// ☆ / ⋯ flush with the pill: Dia lays them out for its toolbar, which leaves ⋯ off-center in the pill
// (touching the bottom, a gap above and a wider one on the right). Move the pair so ⋯ keeps the same
// small inset from the top, bottom and right edges, with corners that follow the pill's.
void FlushArcTrailing(ArcState& st) {
    auto url = st.url.get().try_as<mux::FrameworkElement>();
    auto host = url ? ArcHost(st) : nullptr;
    auto trailing = host ? FindByName(host, L"UrlBarTrailingStack").try_as<muxc::Panel>() : nullptr;
    if (!trailing || url.ActualHeight() <= 0) return;
    if (host == st.address.get()) {
        // Still in the toolbar's tree: take the sidebar's theme, not the page's, and draw the toolbar's
        // branch above the sidebar (at the panel they share) so the buttons show and take clicks there.
        if (host.RequestedTheme() != url.ActualTheme()) host.RequestedTheme(url.ActualTheme());
        // Drawn over the pill at the pill's size (the buttons can't be moved out of Dia's field alone: its
        // rounded border clips them). Dia's text area lets clicks through to the pill, which opens the
        // command bar itself (BuildArcRows); only the buttons take the pointer.
        if (std::abs(host.MaxWidth() - url.ActualWidth()) > 0.25) host.MaxWidth(url.ActualWidth());
        auto move = host.RenderTransform().try_as<muxm::TranslateTransform>();
        if (!move || move == st.addressTransform) move = muxm::TranslateTransform{}, host.RenderTransform(move);
        try {
            auto at = host.TransformToVisual(url).TransformPoint({0, 0});
            if (std::abs(at.X) > 0.25) move.X(move.X() - at.X);
            if (std::abs(at.Y) > 0.25) move.Y(move.Y() - at.Y);
        } catch (...) {
        }
        // A menu closed with Esc gives its button keyboard focus, whose ring would stay after the buttons fade.
        for (auto const& c : trailing.Children())
            if (auto u = c.try_as<mux::UIElement>(); u && u.UseSystemFocusVisuals()) {
                u.UseSystemFocusVisuals(false);
                st.noFocusRing.push_back(winrt::make_weak(u));
            }
        if (auto hit = FindByName(host, L"UrlBarHitTarget")) {
            if (st.addressHit.get() != hit) st.addressHit = winrt::make_weak(hit.as<mux::UIElement>());
            if (hit.IsHitTestVisible()) hit.IsHitTestVisible(false);
        }
        std::vector<mux::DependencyObject> chain;
        for (mux::DependencyObject d = url; d; d = muxm::VisualTreeHelper::GetParent(d)) chain.push_back(d);
        for (mux::DependencyObject d = host; d;) {
            auto parent = muxm::VisualTreeHelper::GetParent(d);
            if (!parent) {
                // No panel in common: the sidebar is floating, in a popup of its own. Dia 1.8 moves the
                // sidebar's branch there as it is, so the z -1 we gave it would draw it under the popup's
                // own background (an empty floating sidebar). Dia's z back until it's docked again.
                for (auto& [w, z] : st.zSaved)
                    if (auto el = w.get()) muxc::Canvas::SetZIndex(el, z);
                st.zSaved.clear();
                break;
            }
            if (std::find(chain.begin(), chain.end(), parent) == chain.end()) {
                d = parent;
                continue;
            }
            auto layer = d.try_as<mux::UIElement>();
            auto panel = parent.try_as<muxc::Panel>();
            if (layer && panel) {
                // Paint order at that panel (all z 0, by index): page (with this toolbar), ..., sidebar, then
                // Dia's overlay layers (command bar, ...). Keep that order but put the page above the sidebar,
                // by sending the sidebar to the bottom (z -1) rather than raising the page: layers Dia adds
                // later (z 0, last) still paint on top, as Dia means them to. Its fullscreen layer (#77) is one:
                // under a raised page it was hidden behind it, showing only through the sidebar.
                for (auto const& c : panel.Children()) {
                    if (c == layer || std::find(chain.begin(), chain.end(), c) == chain.end()) continue;
                    bool known = false;
                    for (auto& [w, orig] : st.zSaved) known |= w.get() == c;
                    if (!known) st.zSaved.push_back({winrt::make_weak(c), muxc::Canvas::GetZIndex(c)});
                    if (muxc::Canvas::GetZIndex(c) > -1) muxc::Canvas::SetZIndex(c, -1);
                    break;
                }
            }
            break;
        }
    }
    muxc::Button last{nullptr};
    std::vector<muxc::Button> buttons;
    for (auto const& c : trailing.Children())
        if (auto b = c.try_as<muxc::Button>(); b && b.Visibility() == mux::Visibility::Visible && b.ActualWidth() > 0)
            buttons.push_back(b), last = b;
    if (!last) return;
    if (st.flushed.get() != trailing) {
        if (auto old = st.flushed.get()) old.RenderTransform(st.flushedTransform);
        st.flushed = winrt::make_weak(trailing.as<mux::UIElement>());
        st.flushedTransform = trailing.RenderTransform();
    }
    auto shift = trailing.RenderTransform().try_as<muxm::TranslateTransform>();
    if (!shift || shift == st.flushedTransform) shift = muxm::TranslateTransform{}, trailing.RenderTransform(shift);
    try {
        auto bg = FindByName(last, L"BackgroundBorder");
        mux::FrameworkElement box = bg && bg.ActualHeight() > 0 ? bg : last.as<mux::FrameworkElement>();
        auto r = box.TransformToVisual(url).TransformBounds({0, 0, (float)box.ActualWidth(), (float)box.ActualHeight()});
        double inset = (std::max)(0.0, (url.ActualHeight() - r.Height) / 2);
        double dx = (url.ActualWidth() - inset) - (r.X + r.Width), dy = inset - r.Y;
        if (std::abs(dx) > 0.25) shift.X(shift.X() + dx);
        if (std::abs(dy) > 0.25) shift.Y(shift.Y() + dy);
        // Concentric corners: the pill's radius less the gap.
        double radius = (std::max)(4.0, url.as<muxc::Grid>().CornerRadius().TopRight - inset);
        for (auto& b : buttons)
            if (std::abs(b.CornerRadius().TopRight - radius) > 0.1) {
                bool known = false;
                for (auto& [w, dp, v] : st.iconTint)
                    if (dp == muxc::Control::CornerRadiusProperty() && w.get() == b) known = true;
                if (!known) st.iconTint.push_back({winrt::make_weak(b.as<mux::DependencyObject>()), muxc::Control::CornerRadiusProperty(),
                                                   b.ReadLocalValue(muxc::Control::CornerRadiusProperty())});
                b.CornerRadius({radius, radius, radius, radius});
            }
    } catch (...) {
    }
}

static void AttachDisplay(ArcState& st, const mux::FrameworkElement& address);
static void UpdateArcLabel(ArcState& st) {
    auto label = st.label.get();
    // The weak reference can stop resolving while the label is still in the pill; find it again, or the
    // pill would keep showing whatever site it showed last.
    if (!label)
        if (auto bar = st.bar.get())
            if ((label = FindByName(bar, L"diatweaksArcLabel").try_as<muxc::TextBlock>())) {
                st.label = winrt::make_weak(label);
                if (!st.url.get())
                    if (auto pill = muxm::VisualTreeHelper::GetParent(label).try_as<muxc::Panel>()) st.url = winrt::make_weak(pill);
            }
    if (!label) return;
    auto host = st.url.get() ? ArcHost(st) : nullptr;
    AttachDisplay(st, host);
    auto reb = st.display.el.try_as<muxc::RichEditBox>();
    if (!reb || !host || host.Visibility() != mux::Visibility::Visible) {
        label.Text(L"Search or Enter URL…");
        label.Margin({12, 0, 12, 0});
        if (auto header = st.header.get())
            if (auto ref = FindByName(header, L"OverflowButton").try_as<muxc::Control>())
                label.Foreground(ref.Foreground());
        return;
    }
    winrt::hstring raw;
    reb.Document().GetText(winrt::Microsoft::UI::Text::TextGetOptions::None, raw);
    std::wstring t = SiteOf(std::wstring(raw));
    if (label.Text() != t) label.Text(t);
    if (reb.Opacity() != 0) reb.Opacity(0);
    if (auto header = st.header.get())
        if (auto ref = FindByName(header, L"OverflowButton").try_as<muxc::Control>())
            for (auto& [w, brush] : st.tint)
                if (auto c = w.get(); c && c.Foreground() != ref.Foreground()) c.Foreground(ref.Foreground());
    // Same left edge and color as Dia's text; stop before the trailing buttons.
    auto url = muxm::VisualTreeHelper::GetParent(label).try_as<mux::UIElement>();
    if (!url) return;
    url.UpdateLayout();  // after a tab switch the new tab's chip/buttons must be measured before we place the label
    double left = 12, right = 12;
    try {
        // Never closer to the pill's edge than on the right. (Dia's text is in the pill only outside the
        // sidebar; there it stays in the toolbar.)
        if (!st.address.get())
            left = (std::max)(12.0, reb.TransformToVisual(url).TransformPoint({0, 0}).X + reb.Padding().Left + 1);
        auto host = ArcHost(st);
        auto trailing = host ? FindByName(host, L"UrlBarTrailingStack") : nullptr;
        if (!st.hover)
            right = 12;  // buttons hidden: the site can use the whole pill
        else if (trailing && trailing.ActualWidth() > 0)
            right = url.as<mux::FrameworkElement>().ActualWidth() - trailing.TransformToVisual(url).TransformPoint({0, 0}).X + 4;
        else
            right = label.Margin().Right > 0 ? label.Margin().Right : right;  // not measured yet: keep it put
    } catch (...) {
    }
    mux::Thickness m{left, 0, right, 0};
    auto cur = label.Margin();
    if (std::abs(cur.Left - m.Left) > 0.5 || std::abs(cur.Right - m.Right) > 0.5) label.Margin(m);
    auto color = reb.Foreground();
    if (st.address.get())
        if (auto header = st.header.get())
            if (auto ref = FindByName(header, L"OverflowButton").try_as<muxc::Control>()) color = ref.Foreground();
    if (label.Foreground() != color) label.Foreground(color);
    if (label.FontFamily() != reb.FontFamily()) label.FontFamily(reb.FontFamily());
}

// Opens Dia's command bar exactly like its own Ctrl+L shortcut does.
void OpenCommandBar() {
    INPUT in[4] = {};
    for (auto& i : in) i.type = INPUT_KEYBOARD;
    in[0].ki.wVk = VK_CONTROL;
    in[1].ki.wVk = 'L';
    in[2].ki.wVk = 'L';
    in[2].ki.dwFlags = KEYEVENTF_KEYUP;
    in[3].ki.wVk = VK_CONTROL;
    in[3].ki.dwFlags = KEYEVENTF_KEYUP;
    SendInput(4, in, sizeof(INPUT));
}

// Set a Dia property for the Arc header, remembering Dia's own value the first time.
static void HeaderSet(ArcState& st, const mux::DependencyObject& o, const mux::DependencyProperty& dp, const wf::IInspectable& v) {
    bool known = false;
    for (auto& [w, p, old] : st.headerStyle)
        if (p == dp && w.get() == o) known = true;
    if (!known) st.headerStyle.push_back({winrt::make_weak(o), dp, o.ReadLocalValue(dp)});
    o.SetValue(dp, v);
}

// Arc's header row: every icon the same size, color and height, in one tight row. The logo, then the
// sidebar button right next to it; back / forward / reload at the right end, against Dia's ⌄ button
// (or against the edge, at the logo's distance, when that button is hidden).
static void ArcStyleHeader(ArcState& st) {
    auto header = st.header.get();
    auto left = st.left.get().try_as<mux::FrameworkElement>(), right = st.right.get().try_as<mux::FrameworkElement>();
    if (!header || !left || !right) return;
    auto logo = FindByName(header, L"AppMenuButton");
    auto overflow = FindByName(header, L"OverflowButton");
    if (!logo || logo.ActualWidth() <= 0 || header.ActualWidth() <= 0) return;
    if (overflow && st.overflowWatched.get() != overflow) {
        st.overflowWatched = winrt::make_weak(overflow);
        overflow.RegisterPropertyChangedCallback(mux::UIElement::VisibilityProperty(), [](mux::DependencyObject const&, auto&&) {
            for (auto& [h, s] : t_arc) ArcStyleHeader(s);
        });
    }
    double logoX = 0, top = 8;
    try {
        logoX = logo.TransformToVisual(header).TransformPoint({0, 0}).X;
        if (auto bg = FindByName(logo, L"BackgroundBorder"))  // Dia's buttons draw a 32 px square inside a 44 px row
            top = bg.TransformToVisual(header).TransformPoint({0, 0}).Y;
    } catch (...) {
        return;
    }
    double edge = logoX;  // same margin at both ends
    if (overflow && overflow.Visibility() == mux::Visibility::Visible && overflow.ActualWidth() > 0)
        try {
            edge = header.ActualWidth() - overflow.TransformToVisual(header).TransformPoint({0, 0}).X;
        } catch (...) {
        }
    int cols = (int)header.ColumnDefinitions().Size();
    for (auto [el, m, ha] : {std::tuple{left, mux::Thickness{logoX + logo.ActualWidth(), top, 0, 0}, mux::HorizontalAlignment::Left},
                             std::tuple{right, mux::Thickness{0, top, edge, 0}, mux::HorizontalAlignment::Right}}) {
        if (muxc::Grid::GetColumn(el) != 0) muxc::Grid::SetColumn(el, 0);
        if (cols > 1 && muxc::Grid::GetColumnSpan(el) != cols) muxc::Grid::SetColumnSpan(el, cols);
        if (el.HorizontalAlignment() != ha) el.HorizontalAlignment(ha);
        if (el.VerticalAlignment() != mux::VerticalAlignment::Top) el.VerticalAlignment(mux::VerticalAlignment::Top);
        auto c = el.Margin();
        if (std::abs(c.Left - m.Left) > 0.1 || std::abs(c.Top - m.Top) > 0.1 || std::abs(c.Right - m.Right) > 0.1) el.Margin(m);
    }
    double leftEnd = logoX + logo.ActualWidth() + (left.Visibility() == mux::Visibility::Visible ? left.ActualWidth() : 0);
    double contentStart = leftEnd;  // where Dia's profile / space name may begin
    // Profile emoji patch: right after the sidebar button, on the same line (it would sit under it).
    for (auto const& c : header.Children())
        if (auto em = c.try_as<muxc::TextBlock>(); em && em.Name() == L"diatweaksProfileEmoji") {
            double x = leftEnd + 6;
            if (em.Visibility() == mux::Visibility::Visible) contentStart = x + em.ActualWidth() + 2;
            // Same visual size as the icons; color emoji glyphs sit low in their line box, so lift it.
            if (em.FontSize() != 14) HeaderSet(st, em, muxc::TextBlock::FontSizeProperty(), winrt::box_value(14.0));
            double y = top + (std::max)(0.0, (32 - em.ActualHeight()) / 2) - 1.5;
            if (muxc::Grid::GetColumn(em) != 0) HeaderSet(st, em, muxc::Grid::ColumnProperty(), winrt::box_value(0));
            if (cols > 1 && muxc::Grid::GetColumnSpan(em) != cols) HeaderSet(st, em, muxc::Grid::ColumnSpanProperty(), winrt::box_value(cols));
            if (em.VerticalAlignment() != mux::VerticalAlignment::Top)
                HeaderSet(st, em, mux::FrameworkElement::VerticalAlignmentProperty(), winrt::box_value(mux::VerticalAlignment::Top));
            auto m = em.Margin();
            if (std::abs(m.Left - x) > 0.1 || std::abs(m.Top - y) > 0.1)
                HeaderSet(st, em, mux::FrameworkElement::MarginProperty(), winrt::box_value(mux::Thickness{x, y, 0, 0}));
        }
    // With more than one profile Dia shows its name (the space switcher) in the middle column, which
    // starts where the sidebar button now sits: move it past that button, and keep it off ← → ↻.
    if (auto host = FindByName(header, L"HeaderContentHost"); host && cols >= 3) {
        auto defs = header.ColumnDefinitions();
        double colStart = defs.GetAt(0).ActualWidth();
        double colEnd = header.ActualWidth() - defs.GetAt(cols - 1).ActualWidth();
        double rightStart = right.Visibility() == mux::Visibility::Visible ? header.ActualWidth() - edge - right.ActualWidth() : colEnd;
        // Dia centers the name a little above the icons' line: shift it (top and bottom alike, so its
        // height stays the same) until its middle meets the icons' middle.
        auto c = host.Margin();
        double dy = c.Top;
        if (auto title = FindByName(host, L"TitleTextPresenter"); title && title.ActualHeight() > 0)
            try {
                double y = title.TransformToVisual(header).TransformPoint({0, 0}).Y - c.Top;
                dy = top + 16 - (y + title.ActualHeight() / 2) - 0.6;  // capitals sit a bit below their line's middle
            } catch (...) {
            }
        // The name's position is measured after layout rounding (whole pixels), so the result moves by up
        // to a pixel with the shift we gave it last time: keep that shift unless it's a pixel or more off,
        // or the name hops up and down a pixel on every pass.
        if (std::abs(dy - c.Top) < 1.0) dy = c.Top;
        mux::Thickness m{(std::max)(0.0, contentStart - colStart), dy, (std::max)(0.0, colEnd - rightStart + 4), -dy};
        if (std::abs(c.Left - m.Left) > 0.1 || std::abs(c.Right - m.Right) > 0.1 || std::abs(c.Top - m.Top) > 0.1)
            HeaderSet(st, host, mux::FrameworkElement::MarginProperty(), winrt::box_value(m));
    }
    // (The Dia logo keeps Dia's own look: repainted in the icons' color it was a solid white blob.)
}

// Two rows under the sidebar header: [toggle .... back forward reload] and the address pill.
static void BuildArcRows(ArcState& st, const muxc::Grid& paging) {
    muxc::RowDefinition row;
    row.Height(mux::GridLengthHelper::Auto());
    paging.RowDefinitions().InsertAt(1, row);
    for (auto const& c : paging.Children()) {
        auto fe = c.try_as<mux::FrameworkElement>();
        if (!fe) continue;
        int r = muxc::Grid::GetRow(fe);
        if (r >= 1) st.shifted.push_back({winrt::make_weak(fe), r}), muxc::Grid::SetRow(fe, r + 1);
    }
    muxc::Grid bar;
    bar.Name(L"diatweaksArcBar");
    bar.Padding({4, 0, 4, 8});
    muxc::Grid::SetRow(bar, 1);
    // Header row (Dia's own, with the Dia logo on the left): sidebar toggle right after the logo,
    // back / forward / reload on the right.
    muxc::StackPanel left, right;
    left.Orientation(muxc::Orientation::Horizontal);
    left.HorizontalAlignment(mux::HorizontalAlignment::Left);
    left.VerticalAlignment(mux::VerticalAlignment::Center);
    right.Orientation(muxc::Orientation::Horizontal);
    right.HorizontalAlignment(mux::HorizontalAlignment::Right);
    right.VerticalAlignment(mux::VerticalAlignment::Center);
    right.Spacing(0);
    left.Name(L"diatweaksArcLeft");
    right.Name(L"diatweaksArcRight");
    muxc::Grid::SetColumn(left, 1);
    muxc::Grid::SetColumn(right, 1);
    auto header = FindByName(paging, L"WindowDragHeader").try_as<muxc::Grid>();
    if (header) {
        header.Children().Append(left);
        header.Children().Append(right);
        st.header = winrt::make_weak(header);
    }
    // Row under the header: the address field, as a full-width pill. Clicking it opens Dia's command
    // bar (what Ctrl+L does), which Arc mode anchors over the pill; the ☆ and ⋯ buttons work as usual.
    muxc::Grid url;
    url.Margin({4, 0, 4, 0});
    url.MinHeight(32);
    url.CornerRadius({8, 8, 8, 8});
    bar.Children().Append(url);
    // Arc shows just the site in the pill: Dia's own text ("site / page title") stays in place but
    // invisible, and this label shows the site, trimmed with … before the ☆ / ⋯ buttons.
    muxc::TextBlock label;
    label.Name(L"diatweaksArcLabel");
    label.IsHitTestVisible(false);
    label.VerticalAlignment(mux::VerticalAlignment::Center);
    label.TextTrimming(mux::TextTrimming::CharacterEllipsis);
    label.TextWrapping(mux::TextWrapping::NoWrap);
    label.FontSize(14);
    url.Children().Append(label);
    st.label = winrt::make_weak(label);
    url.PointerEntered([](wf::IInspectable const& sender, auto&&) {
        for (auto& [h, st] : t_arc)
            if (st.url.get() == sender.try_as<muxc::Panel>()) st.hover = true, UpdateArcTrailing(st, true), UpdateArcLabel(st);
    });
    url.PointerExited([](wf::IInspectable const& sender, mux::Input::PointerRoutedEventArgs const& e) {
        // The ☆ / ⋯ buttons drawn over the pill aren't in its tree, and opening their menu takes the
        // pointer too: only a pointer actually outside the pill hides them.
        if (InBounds(sender.try_as<mux::FrameworkElement>(), e)) return;
        for (auto& [h, st] : t_arc)
            if (st.url.get() == sender.try_as<muxc::Panel>()) st.hover = false, UpdateArcTrailing(st, true), UpdateArcLabel(st);
    });
    url.Background(BrushRes(L"ControlFillColorDefaultBrush", Rgba(0xff, 0xff, 0xff, 0x0f)));  // the pill itself
    url.AddHandler(mux::UIElement::TappedEvent(),
                   winrt::box_value(mux::Input::TappedEventHandler([](wf::IInspectable const&,
                                                                        mux::Input::TappedRoutedEventArgs const& e) {
                       for (auto d = e.OriginalSource().try_as<mux::DependencyObject>(); d;
                            d = muxm::VisualTreeHelper::GetParent(d)) {
                           if (d.try_as<muxc::Primitives::ButtonBase>()) return;  // ☆ / ⋯ / site buttons
                           if (auto fe = d.try_as<mux::FrameworkElement>(); fe && fe.Name() == L"diatweaksArcBar") break;
                       }
                       OpenCommandBar();
                   })),
                   true);
    paging.Children().Append(bar);
    st.paging = winrt::make_weak(paging);
    st.bar = winrt::make_weak(bar);
    st.left = winrt::make_weak(left.as<muxc::Panel>());
    st.right = winrt::make_weak(right.as<muxc::Panel>());
    st.url = winrt::make_weak(url.as<muxc::Panel>());
    Log("Arc URL bar: on");
}

// The pill's text is only a display. In the toolbar Dia turns a click on it into its command bar;
// here we do that ourselves (see BuildArcRows), so the text itself must not take clicks or focus, and
// our domain-only label is shown instead. Dia may build the field's insides a moment after the tab
// appears, so this runs on every pass until it finds the field.
static void AttachDisplay(ArcState& st, const mux::FrameworkElement& address) {
    if (!address) return;
    HideAddress(st.display, FindByName(address, L"AddressRichEditBox"), true);
}

// Dia keeps a separate toolbar for every tab. Find the one belonging to the tab on screen; if its
// items are still in it (you just switched tabs), give the previous tab its items back and borrow these.
bool ToolbarReadyForMove(const mux::FrameworkElement& bar) {
    struct Pending { winrt::weak_ref<mux::FrameworkElement> bar; double since = 0; };
    static thread_local std::vector<Pending> pending;
    std::erase_if(pending, [](auto& p) { return !p.bar.get(); });
    if (!bar || !bar.IsLoaded()) return false;
    auto address = FindByName(bar, L"AssistantBarHost");
    // New chat has a collapsed address host and no bookmark/site-menu controls to wait for. Its
    // command bar is already on the page, so move the toolbar without the two-second fallback delay.
    if (address && address.IsLoaded() && address.Visibility() == mux::Visibility::Collapsed) {
        auto command = FindInRoot(L"CommandBarContainerRoot", bar.XamlRoot());
        if (command && ShownOnScreen(command)) {
            std::erase_if(pending, [&](auto& p) { return p.bar.get() == bar; });
            return true;
        }
    }
    auto menu = address ? FindByName(address, L"SiteMenuButton") : nullptr;
    auto bookmark = address ? FindByName(address, L"BookmarkButton") : nullptr;
    if (address && address.IsLoaded() && menu && menu.IsLoaded() && bookmark && bookmark.IsLoaded()) {
        std::erase_if(pending, [&](auto& p) { return p.bar.get() == bar; });
        return true;
    }
    auto it = std::find_if(pending.begin(), pending.end(), [&](auto& p) { return p.bar.get() == bar; });
    if (it == pending.end()) {
        pending.push_back({winrt::make_weak(bar), NowMs()});
        return false;
    }
    // Some pages have no address controls; don't hold the toolbar back indefinitely.
    return NowMs() - it->since >= 2000;
}

// Keep the borrowed SidebarToggleButton pinned Visible in split view, unless Hide sidebar button is on.
// Re-synced every pass so toggling Hide sidebar button on or off takes effect without switching tabs.
static void SyncMovedToggle(ArcState& st) {
    bool hide = Engine_TweakOn(L"hideSidebarButton");
    for (auto& m : st.moved) {
        auto el = m.keep ? m.keep : m.el.get();
        auto toggle = el ? el.try_as<mux::FrameworkElement>() : nullptr;
        if (!toggle || toggle.Name() != L"SidebarToggleButton") continue;
        if (hide) {
            if (m.pinned) {
                toggle.UnregisterPropertyChangedCallback(mux::UIElement::VisibilityProperty(), m.visToken);
                if (m.visBinding) toggle.SetBinding(mux::UIElement::VisibilityProperty(), m.visBinding);
                else if (m.visLocal && m.visLocal != mux::DependencyProperty::UnsetValue())
                    toggle.SetValue(mux::UIElement::VisibilityProperty(), m.visLocal);
                else toggle.ClearValue(mux::UIElement::VisibilityProperty());
                m.pinned = false;
                m.visToken = 0;
                m.visBinding = nullptr;
                m.visLocal = nullptr;
            }
            if (toggle.Visibility() != mux::Visibility::Collapsed) toggle.Visibility(mux::Visibility::Collapsed);
        } else if (!m.pinned) {
            m.pinned = true;
            if (auto be = toggle.GetBindingExpression(mux::UIElement::VisibilityProperty())) m.visBinding = be.ParentBinding();
            m.visLocal = toggle.ReadLocalValue(mux::UIElement::VisibilityProperty());
            toggle.Visibility(mux::Visibility::Visible);
            m.visToken = toggle.RegisterPropertyChangedCallback(mux::UIElement::VisibilityProperty(), [](mux::DependencyObject const& o, auto&&) {
                if (Engine_TweakOn(L"hideSidebarButton")) return;
                if (auto u = o.try_as<mux::UIElement>(); u && u.Visibility() != mux::Visibility::Visible) u.Visibility(mux::Visibility::Visible);
            });
        }
    }
}

static void AdoptActiveTab(ArcState& st, bool sidebar = true) {
    auto paging = st.paging.get();
    auto left = st.left.get(), right = st.right.get(), url = st.url.get();
    if (!paging || !left || !right || !url) return;
    auto root = paging.XamlRoot();
    // Every toolbar on screen: one per tab normally, one per pane in split view.
    std::vector<mux::FrameworkElement> bars;
    for (auto h : FindNodes(L"NavigationBarContent")) {
        auto fe = Obj<mux::FrameworkElement>(h);
        if (fe && fe.IsLoaded() && fe.XamlRoot() == root && ShownOnScreen(fe) && IsMainPaneToolbar(fe)) bars.push_back(fe);
    }
    mux::FrameworkElement active{nullptr};
    if (bars.size() == 1) {
        active = bars[0];
    } else if (bars.size() > 1) {
        // Split view: the selected pane is the one holding keyboard focus (clicking a pane focuses its
        // page). Pick the toolbar sitting closest to the focused element. If focus is elsewhere (sidebar,
        // command bar), keep the pane we have, so Ctrl+L / the pill keep editing the selected pane.
        std::vector<mux::DependencyObject> focusChain;
        try {
            for (auto f = mux::Input::FocusManager::GetFocusedElement(root).try_as<mux::DependencyObject>(); f;
                 f = muxm::VisualTreeHelper::GetParent(f))
                focusChain.push_back(f);
        } catch (...) {
        }
        // For each toolbar, the first of its ancestors that also contains the focus. If that meeting
        // point contains no other toolbar, the focus is inside this toolbar's pane: that's the selected one.
        for (auto& b : bars) {
            mux::DependencyObject meet{nullptr};
            for (mux::DependencyObject d = b; d; d = muxm::VisualTreeHelper::GetParent(d))
                if (std::find(focusChain.begin(), focusChain.end(), d) != focusChain.end()) {
                    meet = d;
                    break;
                }
            if (!meet) continue;
            bool own = true;
            for (auto& other : bars) {
                if (other == b) continue;
                for (mux::DependencyObject d = other; d; d = muxm::VisualTreeHelper::GetParent(d))
                    if (d == meet) {
                        own = false;
                        break;
                    }
                if (!own) break;
            }
            if (own) {
                active = b;
                break;
            }
        }
    }
    // The space name goes up into the toolbar while that comes down as a title bar (Hide toolbar; without
    // it the Arc URL bar keeps the toolbar hidden for good, so the name stays in the sidebar).
    bool spaceWanted = sidebar && Engine_TweakOn(L"hideToolbar") && !Ui_State(L"split");
    bool spaceSettled = st.spaceUp == spaceWanted || (spaceWanted && st.spaceFailed);
    if (active && active == st.source.get() && spaceSettled) return;  // already showing this pane's controls
    if (active && active == st.source.get()) {
        ReturnMoved(st);  // Hide toolbar switched: take everything back and lay it out again below
        if (!FindByName(active, L"BackButton")) return;
    }
    if (active && !FindByName(active, L"BackButton")) active = nullptr;  // its controls are elsewhere
    // Switching from Centered: its strip, which lives in the toolbar, still holds them. Taken from there,
    // they'd be "put back" into the strip once it's gone, so they wait until Centered has given them back.
    if (active && sidebar)
        for (mux::DependencyObject d = FindByName(active, L"BackButton"); d && d != active; d = muxm::VisualTreeHelper::GetParent(d))
            if (auto fe = d.try_as<mux::FrameworkElement>(); fe && fe.Name() == L"diatweaksArcWinStrip") {
                active = nullptr;
                break;
            }
    if (!active) return;
    auto toggle = FindByName(active, L"SidebarToggleButton");
    auto back = FindByName(active, L"BackButton");
    auto fwd = FindByName(active, L"ForwardButton");
    auto reload = FindByName(active, L"ReloadButton");
    auto address = FindByName(active, L"AssistantBarHost");
    if (!back || !fwd || !reload || !address) return;
    if (!ToolbarReadyForMove(active)) return;
    Log("arc: swap to new tab controls (%.0f)", NowMs());
    ReturnMoved(st);
    auto navStack = muxm::VisualTreeHelper::GetParent(back).try_as<muxc::Panel>();  // the toolbar's left part
    mux::Thickness none{0, 0, 0, 0};
    bool moveToggle = toggle && MoveInto(st, toggle, left, none, mux::HorizontalAlignment::Left);
    if (moveToggle) SyncMovedToggle(st);
    MoveInto(st, back, right, none, mux::HorizontalAlignment::Left);
    MoveInto(st, fwd, right, none, mux::HorizontalAlignment::Left);
    MoveInto(st, reload, right, none, mux::HorizontalAlignment::Left);
    // Dia's address field stays in its native tree in both modes: moved out, its ☆ / ⋯ (and their
    // embedded menus) stop working even though hit tests and DataContext look right. In the sidebar it's
    // drawn over the pill instead (FlushArcTrailing); Centered lays its strip over the toolbar.
    if (sidebar) {
        st.address = winrt::make_weak(address);
        st.addressTransform = address.RenderTransform();
        st.addressMaxWidth = address.MaxWidth();
        // Dia keeps the site's palette (hover and pressed fills, ...) in the toolbar's resources, which the
        // field still inherits there: give it the app's own brushes for those keys, as the sidebar has.
        for (mux::DependencyObject d = muxm::VisualTreeHelper::GetParent(address); d; d = muxm::VisualTreeHelper::GetParent(d)) {
            auto fe = d.try_as<mux::FrameworkElement>();
            if (!fe) continue;
            for (auto const& kv : fe.Resources()) {
                auto key = kv.Key().try_as<wf::IReference<winrt::hstring>>();
                if (!key || !kv.Value().try_as<muxm::SolidColorBrush>() || key.Value() == L"NavigationBarBackgroundBrush") continue;
                auto app = Resource(key.Value().c_str()).try_as<muxm::SolidColorBrush>();
                if (!app || address.Resources().HasKey(kv.Key())) continue;
                address.Resources().Insert(kv.Key(), app);
                st.addressKeys.push_back(key.Value());
            }
            if (fe.Name() == L"NavigationBarHost") break;
        }
        // Theme resources only re-resolve on a theme change: flip it once so the brushes take.
        address.RequestedTheme(mux::ElementTheme::Light);
        address.RequestedTheme(mux::ElementTheme::Dark);
        // Drawn over the pill, Dia's field takes the pill's clicks: open the command bar from it the same
        // way (its ☆ / ⋯ buttons keep their own clicks). Only while it's the pill's field.
        static thread_local std::vector<winrt::weak_ref<mux::FrameworkElement>> tapHooked;
        if (FirstSeen(tapHooked, address))
            address.AddHandler(mux::UIElement::TappedEvent(),
                               winrt::box_value(mux::Input::TappedEventHandler([](wf::IInspectable const& sender,
                                                                                    mux::Input::TappedRoutedEventArgs const& e) {
                                   bool pill = false;
                                   for (auto& [h, st] : t_arc)
                                       if (st.address.get() == sender.try_as<mux::FrameworkElement>()) pill = true;
                                   if (!pill || !ArcSidebarOn()) return;
                                   for (auto d = e.OriginalSource().try_as<mux::DependencyObject>(); d;
                                        d = muxm::VisualTreeHelper::GetParent(d)) {
                                       if (d.try_as<muxc::Primitives::ButtonBase>()) return;  // ☆ / ⋯
                                       if (d == sender) break;
                                   }
                                   OpenCommandBar();
                               })),
                               true);
    }
    // The space name (Dia's space switcher) goes up into the toolbar, which comes down as a title bar with
    // the pointer at the top edge. Given up for this window if XAML won't let it go: it stays in the header.
    if (auto header = st.header.get(); spaceWanted && header && navStack && !st.spaceFailed)
        if (auto space = FindByName(header, L"HeaderContentHost")) {
            if (!MoveInto(st, space, navStack, {8, 0, 0, 0}, mux::HorizontalAlignment::Left)) {
                st.spaceFailed = true;
                Log("arc: space name stays in the sidebar");
            } else {
                st.moved.back().keep = space;
                st.moved.back().keepIn = navStack;
                st.spaceUp = true;
                // Dia sizes it for the header (44 high), which would make the toolbar taller.
                st.spaceSaved.push_back(SaveProp(space, mux::FrameworkElement::HeightProperty()));
                st.spaceSaved.push_back(SaveProp(space, mux::FrameworkElement::VerticalAlignmentProperty()));
                space.Height(32);
                space.VerticalAlignment(mux::VerticalAlignment::Center);
                // Its hover box like the toolbar buttons': the full 32 high (Dia pads it for the header).
                if (auto btn = FindByName(space, L"SpaceSwitcherButton").try_as<muxc::Button>()) {
                    for (auto dp : {mux::FrameworkElement::MinHeightProperty(), mux::FrameworkElement::HeightProperty(),
                                    mux::FrameworkElement::MaxHeightProperty(), muxc::Control::PaddingProperty()})
                        st.spaceSaved.push_back(SaveProp(btn, dp));
                    btn.MinHeight(0);
                    btn.Height(32);
                    btn.MaxHeight(32);
                    auto p = btn.Padding();
                    btn.Padding({p.Left, 0, p.Right, 0});
                }
            }
        }
    st.source = winrt::make_weak(active);
    st.swapped = true;
    // Dia tints toolbar icons with the site's color; in the sidebar they use the sidebar's own color
    // (taken from Dia's ⌄ button in the same header).
    if (auto header = sidebar ? st.header.get() : nullptr)
        if (auto ref = FindByName(header, L"OverflowButton").try_as<muxc::Control>())
            for (auto el : {toggle, back, fwd, reload})
                if (auto c = el.try_as<muxc::Control>()) {
                    st.tint.push_back({winrt::make_weak(c), c.Foreground()});
                    c.Foreground(ref.Foreground());
                    // Icons with their own color: let them take the button's (sidebar) color.
                    std::function<void(mux::DependencyObject, int)> walk = [&](mux::DependencyObject d, int depth) {
                        if (!d || depth > 6) return;
                        mux::DependencyProperty dp{nullptr};
                        if (d.try_as<muxc::IconElement>()) dp = muxc::IconElement::ForegroundProperty();
                        else if (d.try_as<muxc::TextBlock>()) dp = muxc::TextBlock::ForegroundProperty();
                        else if (d.try_as<muxc::ContentPresenter>()) dp = muxc::ContentPresenter::ForegroundProperty();
                        if (dp) {
                            auto local = d.ReadLocalValue(dp);
                            if (local && local != mux::DependencyProperty::UnsetValue()) {
                                st.iconTint.push_back({winrt::make_weak(d), dp, local});
                                d.ClearValue(dp);
                            }
                        }
                        int n = muxm::VisualTreeHelper::GetChildrenCount(d);
                        for (int i = 0; i < n; i++) walk(muxm::VisualTreeHelper::GetChild(d, i), depth + 1);
                    };
                    walk(c, 0);
                }
    if (sidebar) AttachDisplay(st, address);
}

void UpdateArcBar() {
    bool on = ArcSidebarOn();
    if (!on) {
        for (auto& [h, st] : t_arc) ArcOff(st);
        if (!t_arc.empty()) Log("Arc URL bar: off"), ResetCommandBars();
        t_arc.clear();
        return;
    }
    HookCommandBarPopovers();
    CheckLiftedBar();
    for (auto h : FindNodes(L"SpacePagingRoot")) {
        auto paging = Obj<muxc::Grid>(h);
        if (!paging) continue;
        auto& st = t_arc[h];
        if (!st.bar.get()) {
            // Dia can show a sidebar that doesn't have its usual rows (yet); adding ours there would throw
            // on every pass and stop every other tweak from updating.
            if (paging.RowDefinitions().Size() < 3) continue;
            BuildArcRows(st, paging);
        }
        AdoptActiveTab(st);
        SyncMovedToggle(st);
        if (auto u = st.url.get().try_as<mux::FrameworkElement>()) {
            TrackArcPointer(u);
            if (st.hover && PointerLeftWindow(u)) st.hover = false;  // events can miss a leave
        }
        UpdateArcTrailing(st, !st.swapped);
        FlushArcTrailing(st);
        UpdateArcLabel(st);
        ArcStyleHeader(st);
        if (st.swapped) st.swapped = false, UpdateAddressField();
        else if (auto u = st.url.get())
            if (auto bar = FindByName(u, L"AssistantBar").try_as<muxc::Border>())
                if (auto b = bar.Background().try_as<muxm::SolidColorBrush>(); b && b.Color().A != 0)
                    UpdateAddressField();  // Dia just built this tab's field: make it transparent now
    }
    for (auto it = t_arc.begin(); it != t_arc.end();)
        if (it->second.paging.get()) ++it;
        else { ArcOff(it->second); it = t_arc.erase(it); }
}

// ---------------------------------------------------------------- Arc (Windows) URL bar
// Like Arc for Windows (measured from Arc's own UI tree). Arc has one title bar for the whole window,
// which stays put when tabs change; Dia has a toolbar per tab, rebuilt with every new tab. So, like the
// Arc (sidebar) mode, Dia's real controls are moved into one strip of ours that lives in the window
// (ContentGroup), laid over the selected tab's toolbar (left empty): back / forward / reload on the
// left, the page's buttons on the right, and the address field as a small centered group: [☆] [site]
// [⋯], like Arc's [link] [site] [site controls]. The site is 12 px text in the toolbar's icon color, on
// a 28 px pill (radius 6) when hovered. Dia's own field stays under it (its text invisible, still
// clickable), so a click opens Dia's command bar as usual; PlaceCommandBar centers that bar over the
// window. Dia's loading bar is hidden (tweaks.conf). With the sidebar open, its toggle sits in the
// sidebar header right after Dia's logo (UpdateArcWinHeaders).

thread_local std::map<InstanceHandle, ArcWinBar> t_arcWin;

thread_local BookmarkPress t_bookmarkPress;
bool BookmarkPressing(const mux::FrameworkElement& fe) {
    auto s = t_bookmarkPress.star.get();
    return fe && s && s == fe;
}

static void RestoreArcWinSpacing(ArcWinBar& b) {
    uint32_t index;
    if (b.spaced && b.siteGap && b.spaced.Children().IndexOf(b.siteGap, index)) b.spaced.Children().RemoveAt(index);
    // Dia's own order back (Copy link after ☆)
    if (auto moved = b.reordered.get(); moved && b.spaced && b.spaced.Children().IndexOf(moved, index) &&
                                        index != b.reorderedFrom && b.reorderedFrom < b.spaced.Children().Size())
        b.spaced.Children().Move(index, b.reorderedFrom);
    b.reordered = nullptr;
    PutBack(b.nativeSpacing);
    PutBack(b.stackColumn);
    PutBack(b.stackSpan);
    PutBack(b.stackAlignment);
    PutBack(b.stackMargin);
    b.nativeSpacing = {};
    b.stackColumn = {}, b.stackSpan = {}, b.stackAlignment = {}, b.stackMargin = {};
    b.spaced = nullptr;
    b.siteGap = nullptr;
    // (stackInset stays measured: it's Dia's grid padding, the same every time. Dia hides the buttons on
    // every page load; measuring again put them 3 px off for a frame each time, then snapped them back.)
    b.lastStackLeft = -1;
}

static void PutBackArcWinButtons(ArcWinBar& b) {
    for (auto& [w, tr] : b.moved)
        if (auto el = w.get()) el.RenderTransform(tr);
    b.moved.clear();
    RestoreArcWinSpacing(b);
}

static void RestoreArcWinTrailing(ArcWinBar& b) {
    if (!b.trailingHit) return;
    b.trailingHit.UnregisterPropertyChangedCallback(mux::UIElement::IsHitTestVisibleProperty(), b.trailingHitToken);
    b.trailingHit.UnregisterPropertyChangedCallback(mux::UIElement::OpacityProperty(), b.trailingOpacityToken);
    PutBack(b.trailingHitSaved);
    PutBack(b.trailingOpacity);
    b.trailingHit = nullptr;
    b.trailingHitSaved = {}, b.trailingOpacity = {};
}

static void UnwatchArcWinButtons(ArcWinBar& b) {
    if (auto bm = b.watchedBookmark.get(); bm && b.bookmarkVisToken)
        bm.UnregisterPropertyChangedCallback(mux::UIElement::VisibilityProperty(), b.bookmarkVisToken);
    b.watchedBookmark = nullptr, b.bookmarkVisToken = 0;
    if (auto cl = b.watchedCopyLink.get(); cl && b.copyLinkVisToken)
        cl.UnregisterPropertyChangedCallback(mux::UIElement::VisibilityProperty(), b.copyLinkVisToken);
    b.watchedCopyLink = nullptr, b.copyLinkVisToken = 0;
    if (auto sm = b.watchedSiteMenu.get(); sm && b.siteMenuVisToken)
        sm.UnregisterPropertyChangedCallback(mux::UIElement::VisibilityProperty(), b.siteMenuVisToken);
    b.watchedSiteMenu = nullptr, b.siteMenuVisToken = 0;
}

static void PutBackArcWin(ArcWinBar& b) {
    UnwatchArcWinButtons(b);
    PutBack(b.hiddenBookmark);
    b.hiddenBookmark = {};
    PutBack(b.hiddenCopyLink);
    b.hiddenCopyLink = {};
    RestoreAddress(b.display);
    PutBackArcWinButtons(b);
    PutBack(b.fieldClip);
    b.clipped = nullptr;
    RestoreArcWinTrailing(b);
    if (auto bar = b.toolbar.get())
        for (auto w : {b.label.try_as<mux::UIElement>(), b.pill.get().try_as<mux::UIElement>()}) {
            uint32_t i;
            if (w && bar.Children().IndexOf(w, i)) bar.Children().RemoveAt(i);
        }
}

static std::wstring SiteOnly(const muxc::RichEditBox& reb) {
    winrt::hstring raw;
    reb.Document().GetText(winrt::Microsoft::UI::Text::TextGetOptions::None, raw);
    return SiteOf(std::wstring(raw));
}

// What Ctrl+T's bar is opening in a new tab right now (empty when nothing is): typed address -> its site
// ("github.com/x" -> "github.com"); a search stays as typed.
static std::wstring RelayText() { return {}; }
static std::wstring RelaySite() {
    std::wstring t = RelayText();
    if (t.empty() || t.find(L' ') != std::wstring::npos || t.find(L'.') == std::wstring::npos) return t;
    if (t.find(L"://") == std::wstring::npos) t = L"https://" + t;
    return SiteOf(t);
}

static void LayoutArcWin(ArcWinBar& b);

void LayoutArcWinSafe(const std::function<bool(const ArcWinBar&)>& which) {
    for (auto& [h, b] : t_arcWin)
        if (which(b)) {
            try {
                LayoutArcWin(b);
            } catch (...) {
            }
        }
}

// Hide Dia's text (Dia rebuilds it when a tab navigates) and keep ours in step with it.
static void AttachArcWinDisplay(ArcWinBar& b, const mux::FrameworkElement& host) {
    auto d = FindByNameCached(host, L"AddressRichEditBox");
    if (b.display.el == d) return;
    HideAddress(b.display, d, false);
    if (auto reb = d.try_as<muxc::RichEditBox>()) {
        b.display.textToken = reb.TextChanged([](wf::IInspectable const& sender, auto&&) {
            auto fe = sender.try_as<mux::FrameworkElement>();
            LayoutArcWinSafe([fe](const ArcWinBar& b) { return b.display.el == fe; });
        });
        b.display.textWatched = true;
    }
}

// x of an element in the toolbar, without the slide we gave it.
static double NaturalX(const mux::FrameworkElement& el, const mux::UIElement& bar) {
    double x = el.TransformToVisual(bar).TransformPoint({0, 0}).X;
    if (auto t = el.RenderTransform().try_as<muxm::TranslateTransform>()) x -= t.X();
    return x;
}

static void SlideTo(ArcWinBar& b, const mux::FrameworkElement& el, const mux::UIElement& bar, double x) {
    bool known = false;
    for (auto& [w, tr] : b.moved)
        if (w.get() == el) known = true;
    if (!known) {
        b.moved.push_back({winrt::make_weak(el), el.RenderTransform()});
        el.RenderTransform(muxm::TranslateTransform());
    }
    auto t = el.RenderTransform().try_as<muxm::TranslateTransform>();
    if (!t) return;
    double dx = x - NaturalX(el, bar);
    if (std::abs(t.X() - dx) > 0.5) t.X(dx);
}

// The group [☆] [site] [⋯] in the middle of the toolbar.
// Dia's New Tab page: its own box is in the page, not in a popover.
static bool OnStartPage(const mux::XamlRoot& root) {
    for (auto h : FindNodes(L"CommandBarContainerRoot")) {
        auto box = Obj<mux::FrameworkElement>(h);
        if (box && box.XamlRoot() == root && !InPopover(box) && box.ActualWidth() >= 1 && ShownOnScreen(box)) return true;
    }
    return false;
}

static void LayoutArcWin(ArcWinBar& b) {
    auto bar = b.toolbar.get();
    auto label = b.label;
    auto pill = b.pill.get();
    if (!bar || !label || !pill) return;
    auto source = b.st.source.get();
    auto host = source ? FindByNameCached(source, L"AssistantBarHost") : nullptr;
    auto bookmark = host ? FindByNameCached(host, L"BookmarkButton") : nullptr;
    auto siteMenu = host ? FindByNameCached(host, L"SiteMenuButton") : nullptr;
    auto copyLink = host ? FindByNameCached(host, L"CopyLinkButton") : nullptr;
    // Dia hides the site menu on chat pages, but leaves ☆ and Copy link visible. Centered exposes
    // UrlBarTrailingStack permanently, so both follow the site menu (and restore Dia's binding when a site
    // returns). Bookmark in ⋯ menu hides ☆ too (here, not in UpdateBookmarkInMenu: one owner for Visibility).
    bool siteMenuHidden = siteMenu && siteMenu.Visibility() != mux::Visibility::Visible;
    bool shown = host && host.Visibility() == mux::Visibility::Visible && host.ActualWidth() > 0;
    if (shown) AttachArcWinDisplay(b, host);
    auto reb = b.display.el.try_as<muxc::RichEditBox>();
    // (On Dia's New Tab page the field is hidden or says "New Tab": that's the empty state too. Told by this field
    // alone: a page opened from the New Tab page's box can leave that box behind for a while, and another
    // window may show a New Tab page of its own.)
    std::wstring text = shown && reb ? SiteOnly(reb) : L"";
    if (text == L"New Tab") text.clear();
    // Dia shows the site menu for a page only. Its field can still be empty then: the tab's title instead.
    bool page = shown && siteMenu && !siteMenuHidden;
    if (page && text.empty()) {
        text = ActiveTabTitle(bar.XamlRoot());
        if (text == L"New Tab") text.clear();  // (the title isn't up yet)
    }
    // Ctrl+T's bar is opening an address in a new tab: the strip keeps the current tab's buttons (see
    // UpdateArcWindows) but shows the new address straight away, as Arc does.
    auto relay = RelaySite();
    if (!relay.empty() && host) text = relay, shown = true;
    bool empty = text.empty();

    bool hideBookmark = bookmark && (siteMenuHidden || !shown || empty ||
                                     (BookmarkInMenuOn() && !BookmarkPressing(bookmark)));
    if (b.hiddenBookmark.dp && (b.hiddenBookmark.el.get() != bookmark || !hideBookmark)) {
        PutBack(b.hiddenBookmark);
        b.hiddenBookmark = {};
    }
    if (hideBookmark && (b.hiddenBookmark.dp || bookmark.Visibility() == mux::Visibility::Visible)) {
        if (!b.hiddenBookmark.dp) b.hiddenBookmark = SaveProp(bookmark, mux::UIElement::VisibilityProperty());
        if (bookmark.Visibility() != mux::Visibility::Collapsed) bookmark.Visibility(mux::Visibility::Collapsed);
    }
    bool hideCopyLink = copyLink && (siteMenuHidden || !shown || empty);
    if (b.hiddenCopyLink.dp && (b.hiddenCopyLink.el.get() != copyLink || !hideCopyLink)) {
        PutBack(b.hiddenCopyLink);
        b.hiddenCopyLink = {};
    }
    if (hideCopyLink && (b.hiddenCopyLink.dp || copyLink.Visibility() == mux::Visibility::Visible)) {
        if (!b.hiddenCopyLink.dp) b.hiddenCopyLink = SaveProp(copyLink, mux::UIElement::VisibilityProperty());
        if (copyLink.Visibility() != mux::Visibility::Collapsed) copyLink.Visibility(mux::Visibility::Collapsed);
    }
    // Watch Dia's button visibility so toggles (e.g. ☆ flashing back on hover/navigation, or ⋯ hiding on
    // chat pages) are handled in the same frame instead of waiting for the next 100 ms tick.
    auto relayoutButtons = [](mux::DependencyObject const&, auto&&) {
        if (ArcWindowsOn()) LayoutArcWinSafe([](const ArcWinBar&) { return true; });
    };
    if (b.watchedBookmark.get() != bookmark) {
        if (auto old = b.watchedBookmark.get(); old && b.bookmarkVisToken)
            old.UnregisterPropertyChangedCallback(mux::UIElement::VisibilityProperty(), b.bookmarkVisToken);
        b.watchedBookmark = bookmark ? winrt::make_weak(bookmark) : nullptr;
        b.bookmarkVisToken = bookmark ? bookmark.RegisterPropertyChangedCallback(mux::UIElement::VisibilityProperty(), relayoutButtons) : 0;
    }
    if (b.watchedCopyLink.get() != copyLink) {
        if (auto old = b.watchedCopyLink.get(); old && b.copyLinkVisToken)
            old.UnregisterPropertyChangedCallback(mux::UIElement::VisibilityProperty(), b.copyLinkVisToken);
        b.watchedCopyLink = copyLink ? winrt::make_weak(copyLink) : nullptr;
        b.copyLinkVisToken = copyLink ? copyLink.RegisterPropertyChangedCallback(mux::UIElement::VisibilityProperty(), relayoutButtons) : 0;
    }
    if (b.watchedSiteMenu.get() != siteMenu) {
        if (auto old = b.watchedSiteMenu.get(); old && b.siteMenuVisToken)
            old.UnregisterPropertyChangedCallback(mux::UIElement::VisibilityProperty(), b.siteMenuVisToken);
        b.watchedSiteMenu = siteMenu ? winrt::make_weak(siteMenu) : nullptr;
        b.siteMenuVisToken = siteMenu ? siteMenu.RegisterPropertyChangedCallback(mux::UIElement::VisibilityProperty(), relayoutButtons) : 0;
    }

    // A new chat has no visible native address field. Keep the strip empty there; the New Tab page's
    // card canvas still gets its address prompt, and the floating new-tab relay can supply its text.
    auto pageGroup = b.group.get();
    auto cards = pageGroup ? FindByNameCached(pageGroup, L"CardCanvas") : nullptr;
    if (!shown && relay.empty() && !(cards && ShownOnScreen(cards))) {
        if (label.Visibility() != mux::Visibility::Collapsed) label.Visibility(mux::Visibility::Collapsed);
        if (pill.Visibility() != mux::Visibility::Collapsed) pill.Visibility(mux::Visibility::Collapsed);
        PutBackArcWinButtons(b);
        PutBack(b.fieldClip);
        b.fieldClip = {};
        b.clipped = nullptr;
        RestoreArcWinTrailing(b);
        return;
    }
    // No site (Dia's start page, an empty tab): Arc's "Search or Enter URL…" pill, which opens the
    // command bar (Dia's own field is hidden there, so the pill takes the click itself).
    // A chat leaves the field empty too, but has a tab title: that's shown instead.
    std::wstring title;
    if (empty && !page && !(cards && ShownOnScreen(cards)) && !OnStartPage(bar.XamlRoot())) {
        if (reb) title = SiteOnly(reb);
        if (title.empty()) title = ActiveTabTitle(bar.XamlRoot());
        if (title == L"New Tab") title.clear();  // (its page isn't up yet)
    }
    bool prompt = empty && title.empty() && !page;  // (a page whose name isn't known yet: nothing)
    if (empty) text = prompt ? L"Search or Enter URL…" : title;
    // (A long path keeps the shortened text it was given, so it isn't measured again on every pass.)
    bool path = !empty && text.find(L'\\') != std::wstring::npos;
    if (!path) b.pathFull.clear();
    std::wstring shownText = path && text == b.pathFull ? b.pathShown : text;
    if (label.Text() != shownText) label.Text(shownText);
    if (label.Visibility() != mux::Visibility::Visible) label.Visibility(mux::Visibility::Visible);
    if (pill.Visibility() != mux::Visibility::Visible) pill.Visibility(mux::Visibility::Visible);
    // The pill is the site's button, as in Arc: a click opens the command bar (Ctrl+L), whatever Dia's
    // field under it does.
    if (!pill.IsHitTestVisible()) pill.IsHitTestVisible(true);
    // Arc draws the site in its icon color.
    auto ref = FindByNameCached(bar, L"ReloadButton").try_as<muxc::Control>();
    // In the title bar, use the sidebar color directly: Dia can briefly recolor
    // the reload button on hover before the toolbar look restores its foreground.
    auto fg = ToolbarSidebar() ? SidebarTextBrush() : ref ? ref.Foreground() : reb ? reb.Foreground() : label.Foreground();
    if (label.Foreground() != fg) label.Foreground(fg);

    // Dia's page buttons that are showing: the first goes before the site, the rest after it.
    std::vector<mux::FrameworkElement> buttons;
    auto trailing = host ? FindByNameCached(host, L"UrlBarTrailingStack").try_as<muxc::Panel>() : nullptr;
    if (!empty && trailing && trailing.Visibility() == mux::Visibility::Visible)
        for (auto const& c : trailing.Children())
            if (auto fe = c.try_as<mux::FrameworkElement>(); fe && fe != b.siteGap &&
                fe.Visibility() == mux::Visibility::Visible && fe.ActualWidth() > 0)
                buttons.push_back(fe);
    // Buttons Dia hid since the last pass: give them their own transform back.
    for (auto it = b.moved.begin(); it != b.moved.end();) {
        auto el = it->first.get();
        if (el && el == trailing) ++it;
        else {
            if (el) el.RenderTransform(it->second);
            it = b.moved.erase(it);
        }
    }

    const double pad = 8, gap = 2;  // Arc: the site button's padding, the group's spacing
    double barW = bar.ActualWidth();
    double fieldL = 0, fieldR = barW, leftW = 0, rightW = 0;
    if (shown) {
        fieldL = host.TransformToVisual(bar).TransformPoint({0, 0}).X;
        fieldR = fieldL + host.ActualWidth();
    } else if (auto reload = FindByNameCached(bar, L"ReloadButton")) {  // the field's spot: after reload
        fieldL = reload.TransformToVisual(bar).TransformPoint({0, 0}).X + reload.ActualWidth() + 8;
        fieldR = barW - 8;
    }
    if (auto left = FindByNameCached(bar, L"diatweaksArcWinLeft"); left && left.ActualWidth() > 0)
        fieldL = (std::max)(fieldL, (double)left.TransformToVisual(bar).TransformPoint({0, 0}).X + left.ActualWidth());
    if (auto right = FindByNameCached(bar, L"diatweaksArcWinRight"); right && right.ActualWidth() > 0)
        fieldR = (std::min)(fieldR, (double)right.TransformToVisual(bar).TransformPoint({0, 0}).X);
    // Copy link goes before the site, the rest (☆, ⋯) after it: [⧉] site [☆] [⋯].
    bool hasLeft = copyLink && std::find(buttons.begin(), buttons.end(), copyLink) != buttons.end();
    for (auto& button : buttons)
        (hasLeft && button == copyLink ? leftW : rightW) += button.ActualWidth() + gap;

    label.Measure({std::numeric_limits<float>::infinity(), std::numeric_limits<float>::infinity()});
    auto lm = label.Margin();  // (DesiredSize includes it)
    double textW = (double)label.DesiredSize().Width - lm.Left - lm.Right;
    // The whole group centered over the page, while it fits between back / forward / reload and the
    // buttons on the right; else centered in the address field; the site shortened with … if need be.
    // (The page, not the toolbar the strip is in: that leaves room for the window buttons on the right, so
    // its own middle is off to the left.)
    double maxGroup = fieldR - fieldL - 8;
    double room = (std::max)(0.0, maxGroup - leftW - rightW - 2 * pad);
    // A local file's path too long for the room: folders dropped from the front (…\Desktop\report.html), so
    // the file name stays in view. (The end ellipsis would cut the file name first.)
    if (path && (text != b.pathFull || std::abs(room - b.pathRoom) > 0.5)) {
        auto fit = [&](const std::wstring& t) {
            if (label.Text() != t) label.Text(t);
            label.Measure({std::numeric_limits<float>::infinity(), std::numeric_limits<float>::infinity()});
            textW = (double)label.DesiredSize().Width - lm.Left - lm.Right;
            return textW <= room;
        };
        std::wstring shown = text;
        if (!fit(text)) {
            size_t from = text.find(L'\\', text.rfind(L"\\\\", 0) == 0 ? 2 : 0);
            while (from != std::wstring::npos) {
                size_t next = text.find(L'\\', from + 1);
                if (next == std::wstring::npos) break;  // only the file name is left: the ellipsis cuts it
                shown = L"…" + text.substr(next);
                if (fit(shown)) break;
                from = next;
            }
        }
        b.pathFull = text, b.pathShown = shown, b.pathRoom = room;
    }
    // Whole pixels: a fractional site width (57.06 px) let the pill and the room the buttons leave for it
    // round to different pixels, 1 px off on one side.
    double w = textW <= room ? std::ceil(textW) : std::floor(room);
    // The measured width is rounded together with the margin, which is where the text sits: moved by a pixel, the
    // same text can measure a pixel wider or narrower, which moves it back, on every pass (it twitched). The wider
    // one is kept for as long as the text is the same.
    if (label.Text() == b.widthText && w < b.width && b.width - w < 2 && b.width <= room) w = b.width;
    b.widthText = label.Text(), b.width = w;
    double group = leftW + w + 2 * pad + rightW;
    double mid = barW / 2;
    if (TitleBarMoveOn()) {
        // In the title bar, stay centered over the full ContentGroup (webpage + chat panel).
        if (auto page = b.group.get(); page && page.ActualWidth() > 0)
            mid = page.TransformToVisual(bar).TransformPoint({0, 0}).X + page.ActualWidth() / 2;
    } else if (auto src = b.st.source.get()) {
        // In the webpage pane, center over the pane's NavigationBarHost so opening Chat recenters it.
        mux::FrameworkElement pane = src;
        for (mux::DependencyObject d = src; d; d = muxm::VisualTreeHelper::GetParent(d))
            if (auto fe = d.try_as<mux::FrameworkElement>(); fe && fe.Name() == L"NavigationBarHost") {
                pane = fe;
                break;
            }
        if (pane.ActualWidth() > 0)
            mid = pane.TransformToVisual(bar).TransformPoint({0, 0}).X + pane.ActualWidth() / 2;
    }
    // Centered with the buttons' widths once they hold still: Dia hides ☆ / ⋯ / Copy link while a page loads
    // and brings them back one at a time, and recentering on every step twitched the bar. Meanwhile the site
    // stays put and the buttons come and go beside it. (Left hidden for a second: the page has none, e.g.
    // a chat. No site: no buttons to wait for.)
    {
        uint64_t now = GetTickCount64();
        auto same = [](double a, double c) { return std::abs(a - c) < 0.5; };
        if (b.centerL < 0 || empty || (same(leftW, b.centerL) && same(rightW, b.centerR))) {
            b.centerL = leftW, b.centerR = rightW, b.settleSince = 0;
        } else {
            if (!b.settleSince || !same(leftW, b.settleL) || !same(rightW, b.settleR))
                b.settleL = leftW, b.settleR = rightW, b.settleSince = now;
            if (now - b.settleSince >= (siteMenuHidden ? 1000u : 200u))
                b.centerL = leftW, b.centerR = rightW, b.settleSince = 0;
        }
    }
    double siteAt = mid - (b.centerL + w + 2 * pad + b.centerR) / 2 + b.centerL;
    double x = siteAt - leftW;
    if (x < fieldL + 4 || x + group > fieldR - 4) x = fieldL + (fieldR - fieldL - group) / 2;
    x = std::round(x);
    if (std::abs(label.MaxWidth() - room) > 0.5) label.MaxWidth(room);

    double siteX = x + leftW;
    double textX = siteX + pad;
    if (std::abs(label.Margin().Left - textX) > 0.5) label.Margin({textX, 0, 0, 0});
    // Centered as a box, a site name (lowercase, rarely a descender) sits ~2 px below the icons' middle:
    // lifted to line up with them by eye.
    if (label.Translation().y != -1.5f) label.Translation({0, -1.5f, 0});
    if (std::abs(pill.Margin().Left - siteX) > 0.5) pill.Margin({siteX, 0, 0, 0});
    if (std::abs(pill.Width() - (w + 2 * pad)) > 0.5 || std::isnan(pill.Width())) pill.Width(w + 2 * pad);
    // As tall as the buttons beside it (28 px in a 32 px row looked lower than them).
    {
        double h = 0;
        if (!buttons.empty()) h = buttons[0].ActualHeight();
        else if (auto reload = FindByNameCached(bar, L"ReloadButton")) h = reload.ActualHeight();
        if (h >= 20 && h <= 40 && std::abs(pill.Height() - h) > 0.5) pill.Height(h);
    }
    // Keep native buttons laid out together, with room for the site label.
    // Individual transforms passed XAML hit testing but clicks still failed.
    if (!buttons.empty()) {
        auto stack = trailing.try_as<muxc::StackPanel>();
        if (stack && b.spaced != stack) {
            RestoreArcWinSpacing(b);
            b.spaced = stack;
            b.nativeSpacing = SaveProp(stack, muxc::StackPanel::SpacingProperty());
            b.stackColumn = SaveProp(stack, muxc::Grid::ColumnProperty());
            b.stackSpan = SaveProp(stack, muxc::Grid::ColumnSpanProperty());
            b.stackAlignment = SaveProp(stack, mux::FrameworkElement::HorizontalAlignmentProperty());
            b.stackMargin = SaveProp(stack, mux::FrameworkElement::MarginProperty());
            b.siteGap = muxc::Border();
            b.siteGap.Name(L"diatweaksArcWinSiteGap");
            b.siteGap.IsHitTestVisible(false);
        }
        if (b.spaced) {
            auto kids = b.spaced.Children();
            uint32_t first, current;
            // Dia's order is ☆, (Personalize), Copy link, ⋯: Copy link is moved to the front for real (a
            // transform would look right, but Dia's own button actions use the layout positions).
            if (hasLeft) {
                uint32_t copyAt = 0;
                if (kids.IndexOf(copyLink, copyAt) && copyAt > 0) {
                    if (kids.IndexOf(b.siteGap, current)) kids.RemoveAt(current);
                    kids.IndexOf(copyLink, copyAt);
                    if (!b.reordered.get()) b.reordered = winrt::make_weak<mux::UIElement>(copyLink), b.reorderedFrom = copyAt;
                    kids.Move(copyAt, 0);
                }
            }
            // The site's gap: right after Copy link, or (without it) before the first button.
            auto anchor = hasLeft ? copyLink : buttons[0];
            bool present = kids.IndexOf(b.siteGap, current);
            if (kids.IndexOf(anchor, first) &&
                (!present || (hasLeft ? current != first + 1 : current + 1 != first))) {
                if (present) kids.RemoveAt(current);
                if (kids.IndexOf(anchor, first)) kids.InsertAt(first + (hasLeft ? 1 : 0), b.siteGap);
            }
            if (b.spaced.Spacing() != gap) b.spaced.Spacing(gap);
            if (b.siteGap.Width() != w + 2 * pad) b.siteGap.Width(w + 2 * pad);
            if (auto parent = muxm::VisualTreeHelper::GetParent(b.spaced).try_as<muxc::Grid>()) {
                // Keep Dia's buttons at their actual layout positions. A render transform looks right
                // and passes XAML hit testing, but Dia's native button actions use the old positions.
                if (muxc::Grid::GetColumn(b.spaced) != 0) muxc::Grid::SetColumn(b.spaced, 0);
                int span = (std::max)(1, (int)parent.ColumnDefinitions().Size());
                if (muxc::Grid::GetColumnSpan(b.spaced) != span) muxc::Grid::SetColumnSpan(b.spaced, span);
                if (b.spaced.HorizontalAlignment() != mux::HorizontalAlignment::Left)
                    b.spaced.HorizontalAlignment(mux::HorizontalAlignment::Left);
                double parentX = parent.TransformToVisual(bar).TransformPoint({0, 0}).X;
                auto margin = b.spaced.Margin();
                // The stack lands a little right of its margin (~2 px: Dia's grid pads it), which put the
                // buttons 2 px off the site pill. Measure it once after a settled layout (never from a
                // mid-flight margin change, which would feed back as an overshoot/snap twitch).
                if (!b.stackInsetMeasured && b.lastStackLeft >= 0 && std::abs(margin.Left - b.lastStackLeft) <= 0.5) {
                    double measured = b.spaced.TransformToVisual(bar).TransformPoint({0, 0}).X - parentX - margin.Left;
                    if (measured >= 0 && measured <= 8) b.stackInset = std::round(measured), b.stackInsetMeasured = true;
                }
                double inner = b.stackInsetMeasured ? b.stackInset : std::round(parent.Padding().Left);
                double left = std::round((std::max)(0.0, x - parentX - inner));
                if (std::abs(margin.Left - left) > 0.5 || margin.Right != 0)
                    b.spaced.Margin({left, margin.Top, 0, margin.Bottom});
                b.lastStackLeft = left;
                bool tracked = false;
                for (auto& [element, transform] : b.moved) tracked |= element.get() == b.spaced;
                if (!tracked) b.moved.push_back({winrt::make_weak(b.spaced.as<mux::FrameworkElement>()), b.spaced.RenderTransform()});
            }
        }
    } else {
        PutBackArcWinButtons(b);
    }
    // Arc's group is only as wide as its buttons and site: the rest of Dia's (full-width) field is cut
    // away, so hovering or clicking beside the group does nothing.
    if (host && shown) {
        if (b.clipped != host) {
            PutBack(b.fieldClip);
            b.clipped = host;
            b.fieldClip = SaveProp(host, mux::UIElement::ClipProperty());
            host.Clip(muxm::RectangleGeometry());
        }
        if (auto clip = host.Clip()) {
            double hx = host.TransformToVisual(bar).TransformPoint({0, 0}).X;
            double left = x - hx - 2, right = left + group + 4;
            double top = 0, bottom = host.ActualHeight();
            // (With no site, Dia's buttons are at their own place, under the ones on the right: cut away too.)
            if (!empty && trailing && trailing.ActualHeight() > 0) {
                auto at = trailing.TransformToVisual(host).TransformPoint({0, 0});
                left = (std::min)(left, (double)at.X);
                right = (std::max)(right, (double)at.X + trailing.ActualWidth());
                top = (std::min)(top, (double)at.Y);
                bottom = (std::max)(bottom, (double)at.Y + trailing.ActualHeight());
            }
            winrt::Windows::Foundation::Rect r{(float)left, (float)top, (float)(right - left), (float)(bottom - top)};
            auto cur = clip.Rect();
            if (std::abs(cur.X - r.X) > 0.5 || std::abs(cur.Y - r.Y) > 0.5 ||
                std::abs(cur.Width - r.Width) > 0.5 || std::abs(cur.Height - r.Height) > 0.5)
                clip.Rect(r);
        }
    }
    if (trailing) {
        if (b.trailingHit != trailing) {
            RestoreArcWinTrailing(b);
            b.trailingHit = trailing;
            b.trailingHitSaved = SaveProp(trailing, mux::UIElement::IsHitTestVisibleProperty());
            b.trailingOpacity = SaveProp(trailing, mux::UIElement::OpacityProperty());
            // Dia's hover state can disable this stack again between layout and the click.
            b.trailingHitToken = trailing.RegisterPropertyChangedCallback(mux::UIElement::IsHitTestVisibleProperty(),
                [](mux::DependencyObject const& o, auto&&) {
                    auto u = o.as<mux::UIElement>();
                    if (!u.IsHitTestVisible()) u.IsHitTestVisible(true);
                });
            b.trailingOpacityToken = trailing.RegisterPropertyChangedCallback(mux::UIElement::OpacityProperty(),
                [](mux::DependencyObject const& o, auto&&) {
                    auto u = o.as<mux::UIElement>();
                    if (u.Opacity() != 1) u.Opacity(1);
                });
        }
        if (trailing.Opacity() != 1) trailing.Opacity(1);
        if (!trailing.IsHitTestVisible()) trailing.IsHitTestVisible(true);
    }
    static thread_local muxm::Brush clear = muxm::SolidColorBrush(Rgba(0, 0, 0, 0));
    auto fill = b.hover && prompt ? BrushRes(L"SubtleFillColorTertiaryBrush", Rgba(0xff, 0xff, 0xff, 0x0a))
                : b.hover || prompt ? BrushRes(L"SubtleFillColorSecondaryBrush", Rgba(0xff, 0xff, 0xff, 0x0f))
                                   : clear;
    if (pill.Background() != fill) pill.Background(fill);
}

static void BuildArcWin(ArcWinBar& b, const muxc::Grid& group) {
    // The strip: [toggle back forward reload] [address field] [page buttons], over the selected tab's toolbar
    // (put in it by PlaceArcWinStrip, once there is one).
    muxc::Grid bar;
    bar.Name(L"diatweaksArcWinStrip");
    for (auto w : {mux::GridLengthHelper::Auto(), mux::GridLengthHelper::FromValueAndType(1, mux::GridUnitType::Star),
                   mux::GridLengthHelper::Auto()}) {
        muxc::ColumnDefinition cd;
        cd.Width(w);
        bar.ColumnDefinitions().Append(cd);
    }
    muxc::StackPanel left, right;
    muxc::Grid center;
    for (auto p : {left, right}) {
        p.Orientation(muxc::Orientation::Horizontal);
        p.VerticalAlignment(mux::VerticalAlignment::Center);
    }
    left.Name(L"diatweaksArcWinLeft");
    right.Name(L"diatweaksArcWinRight");
    center.Name(L"diatweaksArcWinCenter");
    center.VerticalAlignment(mux::VerticalAlignment::Center);  // Dia's field at its own height, centered
    muxc::Grid::SetColumn(center, 1);
    muxc::Grid::SetColumn(right, 2);
    bar.Children().Append(left);
    bar.Children().Append(center);
    bar.Children().Append(right);
    muxc::Canvas::SetZIndex(bar, 100);
    b.group = winrt::make_weak(group);
    b.toolbar = winrt::make_weak(bar);
    b.hold = bar;
    b.st.paging = winrt::make_weak(group);
    b.st.bar = winrt::make_weak(bar);
    b.st.left = winrt::make_weak(left.as<muxc::Panel>());
    b.st.right = winrt::make_weak(left.as<muxc::Panel>());  // back / forward / reload follow the toggle
    b.st.url = winrt::make_weak(center.as<muxc::Panel>());
    int cols = 3, rows = 1;
    muxc::Border pill;
    pill.Name(L"diatweaksArcWinPill");
    pill.IsHitTestVisible(false);
    pill.Height(28);
    pill.CornerRadius({6, 6, 6, 6});
    pill.HorizontalAlignment(mux::HorizontalAlignment::Left);
    pill.VerticalAlignment(mux::VerticalAlignment::Center);
    muxc::TextBlock label;
    label.Name(L"diatweaksArcWinLabel");
    label.IsHitTestVisible(false);
    label.FontSize(12);
    label.FontFamily(muxm::FontFamily(L"Segoe UI Variable Text, Segoe UI"));
    label.TextTrimming(mux::TextTrimming::CharacterEllipsis);
    label.TextWrapping(mux::TextWrapping::NoWrap);
    label.HorizontalAlignment(mux::HorizontalAlignment::Left);
    label.VerticalAlignment(mux::VerticalAlignment::Center);
    muxc::Canvas::SetZIndex(pill, 2);  // over Dia's field: the site's own button
    muxc::Canvas::SetZIndex(label, 3);
    for (mux::FrameworkElement el : {pill.as<mux::FrameworkElement>(), label.as<mux::FrameworkElement>()}) {
        muxc::Grid::SetColumnSpan(el, cols);
        muxc::Grid::SetRowSpan(el, rows);
        bar.Children().Append(el);
    }
    b.pill = winrt::make_weak(pill);
    b.label = label;
    // The empty-tab pill: hover and click (opens the command bar, as Ctrl+L does).
    auto onPill = [](wf::IInspectable const& sender, bool on) {
        auto p = sender.try_as<muxc::Border>();
        for (auto& [h, x] : t_arcWin)
            if (x.pill.get() == p) x.hover = on;
        LayoutArcWinSafe([p](const ArcWinBar& x) { return x.pill.get() == p; });
    };
    pill.PointerEntered([onPill](wf::IInspectable const& s, auto&&) { onPill(s, true); });
    pill.PointerExited([onPill](wf::IInspectable const& s, auto&&) { onPill(s, false); });
    pill.Tapped([](auto&&, auto&&) { OpenCommandBar(); });
    bar.SizeChanged([](wf::IInspectable const& sender, auto&&) {
        auto g = sender.try_as<muxc::Grid>();
        LayoutArcWinSafe([g](const ArcWinBar& x) { return x.toolbar.get() == g; });
    });
}

// --- The sidebar toggle: Dia's own (only Dia's own buttons take clicks inside Dia's window-drag areas,
// so it's moved, not copied). With the sidebar open it sits in the sidebar header right after Dia's
// logo, as in Arc; with the sidebar closed, at the left of the strip, before back / forward / reload.
struct ArcWinHeader {
    winrt::weak_ref<muxc::Grid> header;        // Dia's WindowDragHeader
    winrt::weak_ref<muxc::StackPanel> panel;   // ours, after the logo: holds the toggle
    // Dia's profile name (HeaderContentHost, with more than one profile), moved past the toggle: Dia's margin.
    winrt::weak_ref<mux::FrameworkElement> name;
    mux::Thickness nameMargin{};
};
static thread_local std::vector<ArcWinHeader> t_arcWinHeaders;

static void PutBackArcWinHeaders() {
    for (auto& s : t_arcWinHeaders) {
        auto header = s.header.get();
        auto panel = s.panel.get();
        if (auto name = s.name.get()) name.Margin(s.nameMargin);
        s.name = nullptr;
        if (!header || !panel) continue;
        uint32_t i;
        if (header.Children().IndexOf(panel, i)) header.Children().RemoveAt(i);
    }
    t_arcWinHeaders.clear();
}

// Kept as a no-op so Centered mode leaves SidebarToggleButton in its normal toolbar spot.
static void UpdateArcWinHeaders() {}

// The strip lives in the selected tab's own toolbar (NavigationBarContent), over the whole of it, and moves
// to the next tab's with the controls. In there the controls keep the toolbar's site palette and theme (Dia
// keeps them in the toolbar's resources), so the strip follows the site like Dia's toolbar, or takes the
// sidebar's colors with Toolbar in the title bar; and it goes wherever the toolbar goes (up in the title bar).
static void PlaceArcWinStrip(ArcWinBar& b) {
    auto bar = b.toolbar.get();
    auto holder = b.st.source.get().try_as<muxc::Grid>();
    if (!bar || !holder) return;
    uint32_t i;
    if (b.in.get() != holder || !holder.Children().IndexOf(bar, i)) {
        Detach(bar, b.in.get());
        muxc::Grid::SetRow(bar, 0);
        muxc::Grid::SetColumn(bar, 0);
        muxc::Grid::SetRowSpan(bar, (std::max)(1, (int)holder.RowDefinitions().Size()));
        muxc::Grid::SetColumnSpan(bar, (std::max)(1, (int)holder.ColumnDefinitions().Size()));
        holder.Children().Append(bar);
        b.in = winrt::make_weak(holder.as<muxc::Panel>());
    }
}

static void ArcWinOff(ArcWinBar& b) {
    PutBackArcWin(b);
    ReturnMoved(b.st);
    if (auto bar = b.toolbar.get()) Detach(bar, b.in.get());  // (in a tab's toolbar: PlaceArcWinStrip)
    b.in = nullptr;
    b.hold = nullptr;
}

// The pill lights up only while the pointer is over the site itself, not over ☆ / ⋯ beside it (Dia's
// field, which gets the pointer events, spans all three).
static bool OverPill(const muxc::Border& pill, mux::Input::PointerRoutedEventArgs const& e) {
    if (!pill || pill.Visibility() != mux::Visibility::Visible) return false;
    auto p = e.GetCurrentPoint(pill).Position();
    return p.X >= 0 && p.Y >= 0 && p.X < pill.ActualWidth() && p.Y < pill.ActualHeight();
}

static void HookArcWinHover(const mux::FrameworkElement& host) {
    static thread_local std::vector<winrt::weak_ref<mux::FrameworkElement>> hooked;
    if (!host) return;
    for (auto& w : hooked) if (w.get() == host) return;
    hooked.erase(std::remove_if(hooked.begin(), hooked.end(), [](auto& w) { return !w.get(); }), hooked.end());
    hooked.push_back(winrt::make_weak(host));
    auto update = [](wf::IInspectable const& sender, mux::Input::PointerRoutedEventArgs const& e, bool left) {
        auto host = sender.try_as<mux::FrameworkElement>();
        for (auto& [h, x] : t_arcWin) {
            auto source = x.st.source.get();
            if (!source || FindByNameCached(source, L"AssistantBarHost") != host) continue;
            bool on = !left && OverPill(x.pill.get(), e);
            if (on != x.hover) {
                x.hover = on;
                auto strip = x.toolbar.get();
                LayoutArcWinSafe([strip](const ArcWinBar& b) { return b.toolbar.get() == strip; });
            }
            return;
        }
    };
    host.PointerEntered([update](wf::IInspectable const& s, mux::Input::PointerRoutedEventArgs const& e) { update(s, e, false); });
    host.PointerMoved([update](wf::IInspectable const& s, mux::Input::PointerRoutedEventArgs const& e) { update(s, e, false); });
    host.PointerExited([update](wf::IInspectable const& s, mux::Input::PointerRoutedEventArgs const& e) { update(s, e, true); });
}

static bool InBounds(const mux::FrameworkElement& el, mux::Input::PointerRoutedEventArgs const& e) {
    if (!el || el.Visibility() != mux::Visibility::Visible) return false;
    auto p = e.GetCurrentPoint(el).Position();
    return p.X >= 0 && p.Y >= 0 && p.X < el.ActualWidth() && p.Y < el.ActualHeight();
}

static void TrackArcPointer(const mux::FrameworkElement& el) {
    static thread_local std::vector<winrt::weak_ref<mux::UIElement>> hooked;
    auto xr = el ? el.XamlRoot() : nullptr;
    auto content = xr ? xr.Content() : nullptr;
    if (!content || !FirstSeen(hooked, content)) return;
    content.AddHandler(
        mux::UIElement::PointerMovedEvent(),
        winrt::box_value(mux::Input::PointerEventHandler([](wf::IInspectable const& sender, mux::Input::PointerRoutedEventArgs const& e) {
            auto root = sender.try_as<mux::UIElement>();
            auto xr = root ? root.XamlRoot() : nullptr;
            if (!xr) return;
            try {
                for (auto& [h, st] : t_arc) {
                    auto u = st.url.get().try_as<mux::FrameworkElement>();
                    if (!u || u.XamlRoot() != xr) continue;
                    bool in = InBounds(u, e);
                    if (in != st.hover) st.hover = in, UpdateArcTrailing(st, true), UpdateArcLabel(st);
                }
                for (auto& [h, x] : t_arcWin) {
                    auto pill = x.pill.get();
                    if (!pill || pill.XamlRoot() != xr) continue;
                    bool in = InBounds(pill, e);
                    if (in != x.hover) {
                        x.hover = in;
                        LayoutArcWinSafe([pill](const ArcWinBar& b) { return b.pill.get() == pill; });
                    }
                }
            } catch (...) {
            }
        })),
        true);
}

static bool NewTabRelayActive() { return false; }

// Tabs' own toolbars other than the one under the strip: Dia shows a new tab's toolbar the moment it
// makes the tab; it stays invisible, so the strip is all you see. (Not in split view: the other panes
// keep theirs.) (toolbar, Dia's opacity)
static thread_local std::vector<std::pair<winrt::weak_ref<mux::UIElement>, double>> t_arcWinHiddenBars;

static void ShowArcWinBar(const mux::UIElement& el) {
    for (auto it = t_arcWinHiddenBars.begin(); it != t_arcWinHiddenBars.end(); ++it)
        if (it->first.get() == el) {
            el.Opacity(it->second);
            t_arcWinHiddenBars.erase(it);
            return;
        }
}

static void HideOtherArcWinBars() {
    bool split = Ui_State(L"split");
    for (auto h : FindNodes(L"NavigationBarContent")) {
        auto nb = Obj<mux::FrameworkElement>(h);
        if (!nb || !IsMainPaneToolbar(nb)) continue;
        bool under = false;
        for (auto& [gh, b] : t_arcWin)
            if (b.st.source.get() == nb) under = true;
        bool hide = ArcWindowsOn() && !split && !under && ShownOnScreen(nb);
        bool hidden = false;
        for (auto& [w, o] : t_arcWinHiddenBars)
            if (w.get() == nb) hidden = true;
        if (hide && !hidden) t_arcWinHiddenBars.push_back({winrt::make_weak(nb.as<mux::UIElement>()), nb.Opacity()}), nb.Opacity(0);
        else if (!hide && hidden) ShowArcWinBar(nb);
    }
    t_arcWinHiddenBars.erase(std::remove_if(t_arcWinHiddenBars.begin(), t_arcWinHiddenBars.end(),
                                            [](auto& x) { return !x.first.get(); }),
                             t_arcWinHiddenBars.end());
}

void UpdateArcWindows() {
    if (!ArcWindowsOn()) {
        if (t_arcWin.empty() && t_arcWinHeaders.empty() && t_arcWinHiddenBars.empty()) return;
        for (auto& [w, o] : t_arcWinHiddenBars)
            if (auto el = w.get()) el.Opacity(o);
        t_arcWinHiddenBars.clear();
        for (auto& [h, b] : t_arcWin) ArcWinOff(b);
        t_arcWin.clear();
        PutBackArcWinHeaders();
        Log("Arc (Windows) URL bar: off");
        return;
    }
    for (auto h : FindNodes(L"ContentGroup")) {
      // One window at a time: a window being closed (a Peek, say) throws RO_E_CLOSED from its elements,
      // and that must not stop the others' bars. Its bar is dropped.
      try {
        auto group = Obj<muxc::Grid>(h);
        if (!group) continue;
        auto it = t_arcWin.find(h);
        if (it == t_arcWin.end() || !it->second.toolbar.get()) {
            if (t_arcWin.empty()) Log("Arc (Windows) URL bar: on");
            BuildArcWin(t_arcWin[h], group);
            it = t_arcWin.find(h);
        }
        auto& b = it->second;
        auto bar = b.toolbar.get();
        if (!bar) continue;
        // A tab (or split pane) was selected: the last one gets its controls back and this one's move
        // in, before the frame is drawn, so the strip itself never changes. While Ctrl+T's bar is opening
        // a URL in a new tab (Floating new tab bar), the strip keeps the current tab's controls until the
        // new tab has left its New Tab page: as in Arc, only the address then changes.
        if (!NewTabRelayActive()) AdoptActiveTab(b.st, false);
        SyncMovedToggle(b.st);
        if (b.st.swapped) {
            b.st.swapped = false;
            auto right = FindByName(bar, L"diatweaksArcWinRight").try_as<muxc::Panel>();
            auto src = b.st.source.get();
            if (auto ext = src ? FindByName(src, L"PinnedExtensionsHost") : nullptr; ext && right)
                if (auto stack = muxm::VisualTreeHelper::GetParent(ext).try_as<mux::FrameworkElement>())
                    MoveInto(b.st, stack, right, stack.Margin(), mux::HorizontalAlignment::Right);
            HookArcWinHover(src ? FindByName(src, L"AssistantBarHost") : nullptr);
            PlaceArcWinStrip(b);
            bar.UpdateLayout();
        }
        PlaceArcWinStrip(b);
        if (auto pill = b.pill.get()) {
            TrackArcPointer(pill);
            if (b.hover && PointerLeftWindow(pill)) b.hover = false;  // events can miss a leave
        } else
            b.hover = false;
        LayoutArcWin(b);
      } catch (winrt::hresult_error const& e) {
        Log("arc: window bar failed 0x%08lx, dropped", (unsigned long)e.code());
        if (auto it = t_arcWin.find(h); it != t_arcWin.end()) {
            try { ArcWinOff(it->second); } catch (...) {}
            t_arcWin.erase(it);
        }
      }
    }
    for (auto it = t_arcWin.begin(); it != t_arcWin.end();) {
        bool keep = false;
        try { keep = (bool)it->second.group.get(); } catch (...) {}
        if (keep) { ++it; continue; }
        try { ArcWinOff(it->second); } catch (...) {}
        it = t_arcWin.erase(it);
    }
    try { HideOtherArcWinBars(); } catch (winrt::hresult_error const& e) { Log("arc: other bars 0x%08lx", (unsigned long)e.code()); }
    try { UpdateArcWinHeaders(); } catch (winrt::hresult_error const& e) { Log("arc: headers 0x%08lx", (unsigned long)e.code()); }
}

// Return the old mode's controls and bindings before the new mode borrows them.
// Otherwise Sidebar can save Centered's empty text clip as Dia's original value.
void UpdateAddressBars() {
    if (Engine_TweakOn(L"arcUrlBar") || !ToolbarSidebar()) {
        RestoreAllDefaultTrailing();
        for (auto& [id, state] : t_fieldHover) state.over = false;
    }
    if (Engine_TweakOn(L"arcUrlBar")) RestoreAddressFieldButtons();
    if (!ArcWindowsOn()) UpdateArcWindows();
    UpdateArcBar();
    if (ArcWindowsOn()) UpdateArcWindows();
    UpdateCaptionTrim();  // moved buttons must take clicks at their new positions before the first frame
}
