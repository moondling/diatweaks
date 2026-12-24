#pragma once
// Shared by the ui*.cpp files: includes, small helpers, and what one of them uses from another.
// Everything here runs on Dia's UI threads only, unless noted.

#include <unknwn.h>
// windows.h maps GetCurrentTime to GetTickCount (a Win16 leftover), which clashes with WinUI's
// Storyboard::GetCurrentTime.
#undef GetCurrentTime
#include <algorithm>
#include "address_text.h"
#include "newtab_url.h"
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.UI.h>
#include <winrt/Microsoft.UI.h>
#include <winrt/Microsoft.UI.Text.h>
#include <winrt/Microsoft.UI.Composition.h>
#include <winrt/Microsoft.UI.Composition.SystemBackdrops.h>
#include <winrt/Windows.Foundation.Numerics.h>
#include <winrt/Microsoft.UI.Xaml.h>
#include <winrt/Microsoft.UI.Xaml.Controls.h>
#include <winrt/Microsoft.UI.Xaml.Controls.Primitives.h>
#include <winrt/Microsoft.UI.Xaml.Hosting.h>
#include <winrt/Microsoft.UI.Xaml.Input.h>
#include <winrt/Microsoft.UI.Input.h>
#include <winrt/Microsoft.UI.Content.h>
#include <winrt/Microsoft.UI.Windowing.h>
#include <winrt/Windows.Graphics.h>
#include <cmath>
#include <climits>
#include <limits>
#include <winrt/Microsoft.UI.Xaml.Automation.h>
#include <winrt/Microsoft.UI.Xaml.Automation.Peers.h>
#include <winrt/Microsoft.UI.Xaml.Automation.Provider.h>
#include <winrt/Microsoft.UI.Xaml.Data.h>
#include <winrt/Microsoft.UI.Xaml.Media.h>
#include <winrt/Microsoft.UI.Xaml.Media.Animation.h>
#include <winrt/Windows.System.h>
#include <winrt/Microsoft.UI.Dispatching.h>
#include <winrt/Microsoft.UI.Xaml.Shapes.h>
#include <winrt/Microsoft.UI.Xaml.Documents.h>
#include <winrt/Windows.Data.Json.h>
#include <appmodel.h>
#include <shlobj.h>
#include <shellapi.h>
#include <winrt/Windows.Storage.Streams.h>
#include <winrt/Microsoft.UI.Xaml.Media.Imaging.h>
#include <optional>

#include <atomic>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>

#include <mmdeviceapi.h>
#include <commctrl.h>
#include <audiopolicy.h>
#include <audioclient.h>

#include "engine.h"
#include <commctrl.h>
#include "llhook.h"

namespace wf = winrt::Windows::Foundation;
namespace mux = winrt::Microsoft::UI::Xaml;
namespace muxc = winrt::Microsoft::UI::Xaml::Controls;
namespace muxm = winrt::Microsoft::UI::Xaml::Media;
namespace muxsh = winrt::Microsoft::UI::Xaml::Shapes;
using winrt::box_value;
using winrt::unbox_value_or;

#define Log Engine_Log

namespace mui = winrt::Microsoft::UI::Input;

// ---------------------------------------------------------------- helpers

inline mux::FrameworkElement FirstIn(const mux::DependencyObject& root,
                                     const std::function<bool(const mux::FrameworkElement&)>& pred) {
    if (!root) return nullptr;
    if (auto fe = root.try_as<mux::FrameworkElement>(); fe && pred(fe)) return fe;
    int n = muxm::VisualTreeHelper::GetChildrenCount(root);
    for (int i = 0; i < n; i++)
        if (auto r = FirstIn(muxm::VisualTreeHelper::GetChild(root, i), pred)) return r;
    return nullptr;
}

inline bool InsideOf(const mux::DependencyObject& d, const mux::DependencyObject& ancestor) {
    for (auto p = d; p; p = muxm::VisualTreeHelper::GetParent(p))
        if (p == ancestor) return true;
    return false;
}

template <class T>
inline T Obj(InstanceHandle h) {
    IInspectable* p = Engine_Object(h);
    if (!p) return nullptr;
    wf::IInspectable i;
    winrt::attach_abi(i, p);
    return i.try_as<T>();
}

inline std::string N(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, 0);
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

inline std::vector<InstanceHandle> FindNodes(const std::wstring& name) { return Engine_FindNodes(name); }

inline InstanceHandle FindNode(const std::wstring& name, const std::wstring& typeSuffix = L"") {
    for (auto h : FindNodes(name))
        if (typeSuffix.empty() || Engine_Type(h).ends_with(typeSuffix)) return h;
    return 0;
}

// True the first time el is seen: for hooking an element once. Kept as weak references, not addresses, since
// a new element can get a destroyed one's address (or handle) and would then pass for hooked.
template <class T>
inline bool FirstSeen(std::vector<winrt::weak_ref<T>>& seen, const T& el) {
    for (auto& w : seen)
        if (w.get() == el) return false;
    seen.erase(std::remove_if(seen.begin(), seen.end(), [](auto& w) { return !w.get(); }), seen.end());
    seen.push_back(winrt::make_weak(el));
    return true;
}

inline wf::IInspectable Resource(const wchar_t* key) {
    try {
        auto res = mux::Application::Current().Resources();
        auto k = box_value(key);
        if (auto v = res.TryLookup(k)) return v;
    } catch (...) {
    }
    return nullptr;
}

inline muxm::Brush BrushRes(const wchar_t* key, winrt::Windows::UI::Color fallback) {
    if (auto b = Resource(key).try_as<muxm::Brush>()) return b;
    return muxm::SolidColorBrush(fallback);
}

inline winrt::Windows::UI::Color Rgba(uint8_t r, uint8_t g, uint8_t b, uint8_t a = 255) { return {a, r, g, b}; }

// Depth-first search of the live visual tree under an element.
template <class F>
inline mux::DependencyObject FindVisual(mux::DependencyObject root, F pred, int depth = 0) {
    if (!root || depth > 60) return nullptr;
    if (pred(root)) return root;
    int n = muxm::VisualTreeHelper::GetChildrenCount(root);
    for (int i = 0; i < n; i++)
        if (auto r = FindVisual(muxm::VisualTreeHelper::GetChild(root, i), pred, depth + 1)) return r;
    return nullptr;
}

// ---------------------------------------------------------------- shared types and constants

// The address field: on hover Dia fills it with a site-colored brush of its own; use the sidebar's hover fill.
struct FieldHover {
    winrt::weak_ref<muxc::Border> bar;
    muxm::Brush dia{nullptr};
    int64_t token = 0;
    winrt::event_token entered{}, exited{};
    bool over = false;
};

static constexpr float kPageClipTop = 7;

// A property of one of Dia's elements that we change, as Dia had it: its binding, its local value, or
// nothing (then a style or default gives the value). Put back as that: the value it happened to show would
// freeze it (after Centered -> Arc -> Toolbar (Dia) the bar stayed centered, ☆ / ⋯ stuck).
struct SavedProp {
    winrt::weak_ref<mux::FrameworkElement> el;
    mux::DependencyProperty dp{nullptr};
    mux::Data::BindingBase binding{nullptr};
    wf::IInspectable local{nullptr};
};

// Keep the text alive until its overrides have been restored. Dia can replace the address editor
// during navigation; a weak reference alone can expire before we remove its empty clip.
struct HiddenAddress {
    mux::FrameworkElement el{nullptr};
    SavedProp opacity, clip, hit, tab;
    int64_t opacityToken = 0, clipToken = 0;
    winrt::event_token textToken{};
    bool textWatched = false;
};

struct Moved {
    winrt::weak_ref<mux::UIElement> el;
    winrt::weak_ref<muxc::Panel> from;  // original parent
    winrt::weak_ref<muxc::Panel> into;  // ours it went into
    uint32_t index = 0;
    SavedProp margin, halign, context;
    // Kept visible while in the sidebar (Dia hides the sidebar button in every split pane but the
    // leftmost): Dia's own value to put back, and our watch on it.
    bool pinned = false;
    mux::Data::BindingBase visBinding{nullptr};
    winrt::Windows::Foundation::IInspectable visLocal{nullptr};
    int64_t visToken = 0;
    // Held, for an item that isn't the tab's own (the space name, from the sidebar header): Dia drops a tab's
    // toolbar when another tab shows, and with it whatever is in it, so the item would be gone for good. And
    // the panel it went into: once Dia drops that toolbar, the item reports no parent, yet XAML still counts
    // it as that panel's child and won't let it go anywhere else until it's taken out there.
    mux::UIElement keep{nullptr};
    muxc::Panel keepIn{nullptr};
};

// Dia owns the native address host's visibility. Each Arc mode supplies its own empty-tab pill.
struct ArcState {
    winrt::weak_ref<muxc::Grid> paging;     // Dia's SpacePagingRoot (sidebar grid)
    winrt::weak_ref<muxc::Grid> bar;        // our two rows
    winrt::weak_ref<muxc::Panel> left, right, url;
    winrt::weak_ref<muxc::Grid> header;     // Dia's WindowDragHeader (logo row); left/right live in it
    HiddenAddress display;  // the pill's address text (AddressRichEditBox)
    mux::FrameworkElement trailing{nullptr};
    SavedProp trailingHit, trailingOpacity;
    winrt::weak_ref<muxc::TextBlock> label;  // our domain-only text drawn over the pill
    bool swapped = false;                     // just took over a new tab's controls
    std::vector<std::pair<winrt::weak_ref<muxc::Control>, muxm::Brush>> tint;  // Dia's site-tinted icon colors
    // Icons inside the buttons that Dia colored directly: (icon, property, Dia's value)
    std::vector<std::tuple<winrt::weak_ref<mux::DependencyObject>, mux::DependencyProperty, wf::IInspectable>> iconTint;
    bool hover = false, trailingShown = true; // pointer over the pill; ☆ / ⋯ currently visible
    std::vector<std::pair<winrt::weak_ref<mux::FrameworkElement>, int>> shifted;  // Dia rows we moved down
    std::vector<Moved> moved;               // the active tab's toolbar items, currently in our rows
    winrt::weak_ref<mux::FrameworkElement> source;  // the active tab's (now emptied) toolbar
    // Dia header values we changed to line the row up (logo icon, panel placement): put back on off.
    std::vector<std::tuple<winrt::weak_ref<mux::DependencyObject>, mux::DependencyProperty, wf::IInspectable>> headerStyle;
    winrt::weak_ref<mux::FrameworkElement> overflowWatched;
    // The space name up in the toolbar (the title bar that comes down with Hide toolbar): its sizes in the
    // sidebar header (Dia's), put back when it goes home; whether it's up there; given up if XAML refused.
    std::vector<SavedProp> spaceSaved;
    bool spaceUp = false, spaceFailed = false;
    // ☆ / ⋯ moved so ⋯ sits flush in the pill's corner: the stack, and Dia's own RenderTransform for it.
    winrt::weak_ref<mux::UIElement> flushed;
    muxm::Transform flushedTransform{nullptr};
    // Dia's address field stays in its toolbar: moving its ☆ / ⋯ buttons out of their tree leaves them
    // dead (Click still fires but no menu opens). Only the buttons are drawn over the pill (FlushArcTrailing).
    winrt::weak_ref<mux::FrameworkElement> address;
    muxm::Transform addressTransform{nullptr};  // Dia's own values, put back when it's returned
    double addressMaxWidth = 0;
    winrt::weak_ref<mux::UIElement> addressHit;  // Dia's text/title hit area, made click-through
    std::vector<winrt::hstring> addressKeys;      // sidebar brushes we added to the field's resources
    std::vector<winrt::weak_ref<mux::UIElement>> noFocusRing;  // ☆ / ⋯ without a focus ring in the pill
    std::vector<std::pair<winrt::weak_ref<mux::UIElement>, int>> zSaved;  // paint order we changed (Dia's z)
};

struct ArcWinBar {
    winrt::weak_ref<muxc::Grid> toolbar;             // our strip (diatweaksArcWinStrip)
    // Held: it lives in a tab's toolbar (PlaceArcWinStrip), which Dia may drop with its tab before the
    // strip has moved on to the next one.
    muxc::Grid hold{nullptr};
    winrt::weak_ref<muxc::Panel> in;                 // the tab toolbar it's in
    winrt::weak_ref<muxc::Grid> group;               // Dia's ContentGroup, which holds it
    ArcState st;                                     // Dia's controls, moved into the strip
    winrt::weak_ref<muxc::Border> pill;              // our hover background behind the site
    // Our site-only text. Held: a weak reference to a TextBlock can stop resolving while it is still in the
    // strip (see UpdateArcLabel), and the strip would then stop laying out.
    muxc::TextBlock label{nullptr};
    HiddenAddress display;  // Dia's address text (AddressRichEditBox)
    // Dia's page buttons (☆, ⋯, ...), each slid to its spot in the group: (button, Dia's own transform)
    std::vector<std::pair<winrt::weak_ref<mux::FrameworkElement>, muxm::Transform>> moved;
    muxc::StackPanel spaced{nullptr};
    muxc::Border siteGap{nullptr};
    // Copy link moved ahead of ☆ in `spaced`, so it sits before the site: (the button, its index in Dia's order)
    winrt::weak_ref<mux::UIElement> reordered;
    uint32_t reorderedFrom = 0;
    SavedProp nativeSpacing, stackColumn, stackSpan, stackAlignment, stackMargin;
    bool hover = false;
    // Dia's field (AssistantBarHost) clipped to the centered group, so only the group takes the pointer
    // (hover, click): (field, Dia's own clip)
    mux::FrameworkElement clipped{nullptr};
    SavedProp fieldClip;
    // Dia lets ☆ / ⋯ take clicks only while it sees the pointer over its field; in the group they always
    // do. (the row, Dia's binding / value for it)
    mux::FrameworkElement trailingHit{nullptr};
    SavedProp trailingHitSaved, trailingOpacity;
    int64_t trailingHitToken = 0, trailingOpacityToken = 0;
    SavedProp hiddenBookmark, hiddenCopyLink;
    winrt::weak_ref<mux::FrameworkElement> watchedBookmark, watchedCopyLink, watchedSiteMenu;
    int64_t bookmarkVisToken = 0, copyLinkVisToken = 0, siteMenuVisToken = 0;
    double stackInset = 0, lastStackLeft = -1;
    bool stackInsetMeasured = false;
    // The buttons' widths the group is centered with (see LayoutArcWin): Dia hides and re-shows them one
    // by one on every page load, and recentering on each step made the bar twitch. A new set is taken
    // once it has held still (settleL/R since settleSince).
    double centerL = -1, centerR = -1, settleL = -1, settleR = -1;
    uint64_t settleSince = 0;
    // A local file's path and what fits of it (see LayoutArcWin), for the room it was fitted to.
    std::wstring pathFull, pathShown;
    double pathRoom = -1;
    // The width the site's text was last given (see LayoutArcWin).
    std::wstring widthText;
    double width = 0;
};

// Bookmark in ⋯ menu: while Dia's bookmark editor is open, the hidden ☆ it's anchored to stays shown (no
// width, see-through): the editor closes as soon as its anchor is collapsed. (EndBookmarkPress puts it back.)
struct BookmarkPress {
    winrt::weak_ref<mux::FrameworkElement> star;
    SavedProp minW, maxW, op, hit, margin;
    ULONGLONG since = 0;
};

struct TopTabCanvasOffset {
    muxc::Canvas el{nullptr};
    SavedProp margin;
    int64_t token = 0;
    bool changing = false;
};

struct TitleBarState {
    winrt::weak_ref<muxc::Grid> main;       // the window grid holding ContentGroup
    muxc::Grid host{nullptr};               // our row
    winrt::weak_ref<mux::FrameworkElement> bar;   // the toolbar we moved
    winrt::weak_ref<muxc::Grid> from;       // its pane's NavigationChromeHost
    uint32_t index = 0;
    double rowMax = 0;                      // that pane's toolbar row's MaxHeight, as Dia had it (its Height
    // is held by Dia, so the row is capped at 0 instead). Held strongly: a weak reference to a
    // RowDefinition doesn't resolve, which left the row at 0 (no toolbar) after the tweak went off.
    muxc::RowDefinition row{nullptr};
    double barHeight = 0;                   // the toolbar's height in its pane: our row's MinHeight
    // The sidebar's top row (menu, space name, tab search), lifted as far as the toolbar so they stay level.
    winrt::weak_ref<mux::FrameworkElement> header;
    mux::Thickness headerDia{}, headerOurs{};  // its margin as Dia had it, and as we set it
    bool headerLifted = false;
    // Top tabs: borrow the whole native paging scroller (tabs, spaces and Tidy), not individual tabs.
    winrt::weak_ref<muxc::ScrollViewer> tabs;
    winrt::weak_ref<muxc::Panel> tabsFrom;
    uint32_t tabsIndex = 0;
    SavedProp tabsRow, toolbarGridRow, topBarMargin;
    mux::Thickness topBarBase{};
    muxc::StackPanel chrome{nullptr};
    winrt::weak_ref<muxc::Canvas> chromeFrom;
    std::vector<std::pair<muxc::Button, uint32_t>> chromeButtons;
    std::vector<TopTabCanvasOffset> tabCanvases;
    double tabCanvasInset = 0;
    std::vector<SavedProp> compact;
};

struct CaptionState {
    winrt::weak_ref<mux::FrameworkElement> grid;  // the grid holding Dia's three buttons
    mui::InputNonClientPointerSource src{nullptr};
    std::map<int, std::vector<winrt::Windows::Graphics::RectInt32>> saved;  // Dia's regions
    winrt::event_token token{};
    bool hidden = false, self = false;
    // Window-drag (caption) areas Dia registers for the toolbar's empty space. With the toolbar hidden
    // the page sits there, so they're trimmed back to the sidebar (pageLeft, in window pixels).
    std::vector<winrt::Windows::Graphics::RectInt32> diaCaption;
    bool captionTrimmed = false;
    int pageLeft = 0;
    double restBarTop = std::numeric_limits<double>::quiet_NaN();  // the toolbar strip's top at rest (DIPs)
    // Arc (Windows): the strip's empty space is a window-drag (caption) area, as in Arc's title bar.
    // Dia's own caption areas (kept, put back when off) and the full set we applied.
    std::vector<winrt::Windows::Graphics::RectInt32> arcDia, arcApplied;
    bool arcOn = false;
    // Arc URL bar in the sidebar: the header's buttons added to the title bar's passthrough (clickable) areas.
    // Dia's own areas (kept, put back when off) and the set we applied.
    std::vector<winrt::Windows::Graphics::RectInt32> passDia, passApplied;
    bool passOn = false;
    // The top resize border's hit-test window, hooked to hold resizing back while the toolbar hides (HookTopResize).
    HWND resizeSink = nullptr;
};

// ---- provided by ui.cpp
bool ShownOnScreen(mux::FrameworkElement fe);
bool CommandBarShowing();   // (ui_newtab.cpp)
void KeepMenusOpen();       // (ui_window.cpp)
bool TitleBarMoveWanted(bool split);
bool IsMainPaneToolbar(const mux::DependencyObject& d);

// ---- provided by ui_settings.cpp
void SyncUpdates();
void SyncToggles();
void ScanForSettings();

// ---- provided by ui_look.cpp
bool TitleBarOn();
bool TitleBarMoveOn();
bool ToolbarSidebar();
muxm::Brush SidebarTextBrush();
extern thread_local std::map<void*, FieldHover> t_fieldHover;
void RestoreAllDefaultTrailing();
void UpdateAddressWheelHook();
void UpdateToolbarLook();
void ScheduleToolbarLook();
bool ArcSidebarOn();
bool ArcWindowsOn();
bool BookmarkInMenuOn();
void RestoreAddressFieldButtons();
void UpdateAddressField();
void HookAddressClicks();
void UpdateBookmarkInMenu();
void UpdateDownloadsFolderButton();
void UpdateChatButtonHover();
void UpdateLoadingClip();
void UpdateAddressButtonHover();
void UpdateTabChatIndicators();

// ---- provided by ui_arc.cpp
SavedProp SaveProp(const mux::FrameworkElement& fe, const mux::DependencyProperty& dp);
void PutBack(const SavedProp& s);
void Detach(const mux::UIElement& el, const muxc::Panel& known);
extern thread_local std::map<InstanceHandle, ArcState> t_arc;
mux::FrameworkElement FindInRoot(const wchar_t* name, const mux::XamlRoot& root);
mux::FrameworkElement FindByName(const mux::DependencyObject& under, const wchar_t* name);
// The same, remembered (also when there's none) until elements enter or leave the tree: for what runs often.
mux::FrameworkElement FindByNameCached(const mux::DependencyObject& under, const wchar_t* name);
void FlushArcTrailing(ArcState& st);
void OpenCommandBar();
bool ToolbarReadyForMove(const mux::FrameworkElement& bar);
void UpdateArcBar();
extern thread_local std::map<InstanceHandle, ArcWinBar> t_arcWin;
extern thread_local BookmarkPress t_bookmarkPress;
bool BookmarkPressing(const mux::FrameworkElement& fe);
void LayoutArcWinSafe(const std::function<bool(const ArcWinBar&)>& which);
void UpdateArcWindows();
void UpdateAddressBars();

// ---- provided by ui_newtab.cpp
void CheckLiftedBar();
void UnthemePopovers();
void HookCommandBarPopovers(bool place = true);
void ResetCommandBars();
void StyleStartPages();
bool InPopover(mux::DependencyObject d);
void UpdateNewTabEffect();
void ScheduleNewTabEffect();
bool FloatingNewTabOn();
bool InNewTabMode();
void UpdateFloatingNewTabHook();
void AfterFrames(int frames, std::function<void()> fn);
void HookSidebarNewTabButtons();
void HookStartPageBoxes();
muxc::UserControl CurrentTabRow(const std::vector<muxc::UserControl>& rows, const mux::XamlRoot& root);
void NoteTabView();
void ScheduleLastTabCheck();
void CheckLastTabClosed();
std::wstring ActiveTabTitle(const mux::XamlRoot& root);

// ---- provided by ui_window.cpp
extern thread_local std::vector<TitleBarState> t_titleBars;
void UpdateTitleBar();
void ScheduleTitleBar();
extern thread_local std::map<InstanceHandle, CaptionState> t_caption;
void ProbeRegions(std::ostringstream& o);
void TrimCaption(CaptionState& c);
void UntrimCaption(CaptionState& c);
double SlideMs(bool show);
double TitleGapFor(const mux::FrameworkElement& group, double groupTop);
void AlignSidebarHeader();
void UpdateCaptionButtons(const std::function<bool(const mux::FrameworkElement&)>& toolbarHidden,
                          const std::function<double(const mux::FrameworkElement&)>& barShift);

// ---- provided by ui_toolbar.cpp
double NowMs();
void UpdateThinToolbar();
bool IsPeekRoot(const mux::XamlRoot& root);
void UpdateHiddenToolbar();
HWND TopWindowFor(const mux::XamlRoot& root);
void UpdateCaptionTrim();
void UpdateCaptionsForToolbar();
