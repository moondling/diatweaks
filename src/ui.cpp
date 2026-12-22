// ui.cpp - everything in DiaTweaks that needs real WinUI code instead of property rules:
//   * the "Patches" page added to Dia's own Settings window
//   * window states that rules can depend on (sidebarOpen, newTab)
//   * code-driven tweaks (window material, profile emoji, downloads, tab switcher, ...)
// Runs on Dia's UI threads only (called from the engine's timer and from WinUI events).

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

static mux::FrameworkElement FindByName(const mux::DependencyObject& under, const wchar_t* name);
static thread_local bool t_sliding = false;
static void UpdateThinToolbar();

static mux::FrameworkElement FirstIn(const mux::DependencyObject& root,
                                     const std::function<bool(const mux::FrameworkElement&)>& pred) {
    if (!root) return nullptr;
    if (auto fe = root.try_as<mux::FrameworkElement>(); fe && pred(fe)) return fe;
    int n = muxm::VisualTreeHelper::GetChildrenCount(root);
    for (int i = 0; i < n; i++)
        if (auto r = FirstIn(muxm::VisualTreeHelper::GetChild(root, i), pred)) return r;
    return nullptr;
}

static bool InsideOf(const mux::DependencyObject& d, const mux::DependencyObject& ancestor) {
    for (auto p = d; p; p = muxm::VisualTreeHelper::GetParent(p))
        if (p == ancestor) return true;
    return false;
}

// ---------------------------------------------------------------- helpers

template <class T>
static T Obj(InstanceHandle h) {
    IInspectable* p = Engine_Object(h);
    if (!p) return nullptr;
    wf::IInspectable i;
    winrt::attach_abi(i, p);
    return i.try_as<T>();
}

static std::string N(const std::wstring& w) {
    if (w.empty()) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), nullptr, 0, nullptr, nullptr);
    std::string s(n, 0);
    WideCharToMultiByte(CP_UTF8, 0, w.data(), (int)w.size(), s.data(), n, nullptr, nullptr);
    return s;
}

static InstanceHandle FindNode(const std::wstring& name, const std::wstring& typeSuffix = L"") {
    InstanceHandle found = 0;
    Engine_ForEachNode([&](const NodeRef& r) {
        if (found || r.name != name) return;
        if (!typeSuffix.empty() && (r.type.size() < typeSuffix.size() ||
                                    r.type.compare(r.type.size() - typeSuffix.size(), typeSuffix.size(), typeSuffix)))
            return;
        found = r.handle;
    });
    return found;
}

static std::vector<InstanceHandle> FindNodes(const std::wstring& name) {
    std::vector<InstanceHandle> out;
    Engine_ForEachNode([&](const NodeRef& r) {
        if (r.name == name) out.push_back(r.handle);
    });
    return out;
}

static wf::IInspectable Resource(const wchar_t* key) {
    try {
        auto res = mux::Application::Current().Resources();
        auto k = box_value(key);
        if (auto v = res.TryLookup(k)) return v;
    } catch (...) {
    }
    return nullptr;
}

static muxm::Brush BrushRes(const wchar_t* key, winrt::Windows::UI::Color fallback) {
    if (auto b = Resource(key).try_as<muxm::Brush>()) return b;
    return muxm::SolidColorBrush(fallback);
}

static winrt::Windows::UI::Color Rgba(uint8_t r, uint8_t g, uint8_t b, uint8_t a = 255) { return {a, r, g, b}; }

// Depth-first search of the live visual tree under an element.
template <class F>
static mux::DependencyObject FindVisual(mux::DependencyObject root, F pred, int depth = 0) {
    if (!root || depth > 60) return nullptr;
    if (pred(root)) return root;
    int n = muxm::VisualTreeHelper::GetChildrenCount(root);
    for (int i = 0; i < n; i++)
        if (auto r = FindVisual(muxm::VisualTreeHelper::GetChild(root, i), pred, depth + 1)) return r;
    return nullptr;
}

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

static void SyncUpdates() {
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
static void SyncToggles() {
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

static void ScanForSettings() {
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

// ---------------------------------------------------------------- states for rules

static thread_local std::map<std::wstring, bool> t_states;

bool Ui_State(const std::wstring& name) {
    auto it = t_states.find(name);
    return it != t_states.end() && it->second;
}

// Visible on screen: the element and every element above it are Visible.
static bool ShownOnScreen(mux::FrameworkElement fe) {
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

static bool InPopover(mux::DependencyObject d);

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
static bool TitleBarMoveWanted(bool split) {
    return Engine_TweakOn(L"titleBar") && !split && !Engine_TweakOn(L"hideToolbar") &&
           !(Engine_TweakOn(L"arcUrlBar") && Engine_TweakValue(L"arcUrlBar") != L"windows");
}

// True for a main window pane's toolbar (inside ContentGroup or our titleBar host);
// false for Dia's built-in Peek overlay card so opening Peek never triggers split view or steals the toolbar.
static bool IsMainPaneToolbar(const mux::DependencyObject& d) {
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
static bool TitleBarOn() { return Engine_TweakOn(L"titleBar"); }
// The move itself (see TitleBarMoveWanted).
static bool TitleBarMoveOn() { return TitleBarMoveWanted(Ui_State(L"split")); }
// The sidebar's colors come with Toolbar in the title bar only: Centered (Arc for Windows) keeps Dia's
// toolbar colors, following the site, unless that's on too.
static bool ToolbarSidebar() { return TitleBarOn(); }

static muxm::Brush LookClear() {
    static thread_local muxm::Brush b = muxm::SolidColorBrush(Rgba(0, 0, 0, 0));
    return b;
}

// The sidebar's text color, taken from Dia's ⌄ button in the sidebar header (as the Arc URL bar does).
static muxm::Brush SidebarTextBrush() {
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

// The address field: on hover Dia fills it with a site-colored brush of its own; use the sidebar's hover fill.
struct FieldHover {
    winrt::weak_ref<muxc::Border> bar;
    muxm::Brush dia{nullptr};
    int64_t token = 0;
    winrt::event_token entered{}, exited{};
    bool over = false;
};
static thread_local std::map<void*, FieldHover> t_fieldHover;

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

static void RestoreAllDefaultTrailing() {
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
static thread_local std::set<void*> t_addressHooked;
static void ScheduleToolbarLook();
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
    if (t_addressHooked.insert(id).second) {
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

static void UpdateAddressWheelHook() {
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
static constexpr float kPageClipTop = 7;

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

static void UnthemePopovers();
static void HookCommandBarPopovers(bool place = true);

static void UpdateToolbarLook() {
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
static void ScheduleToolbarLook() {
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
static bool ArcSidebarOn() { return false; }
static bool ArcWindowsOn() { return Engine_TweakOn(L"arcUrlBar") && Engine_TweakValue(L"arcUrlBar") == L"windows"; }
// Bookmark in ⋯ menu: the ☆ button is hidden and the site menu (⋯) gets a Bookmark item (UpdateBookmarkInMenu).
static bool BookmarkInMenuOn() { return Engine_TweakOn(L"bookmarkInMenu"); }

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

static void RestoreAddressFieldButtons() {
    for (auto& b : t_buttons)
        if (auto st = b.stack.get()) {
            if (b.binding) st.SetBinding(mux::UIElement::OpacityProperty(), b.binding);
            else st.Opacity(b.opacity);
        }
    t_buttons.clear();
}

static void UpdateAddressField() {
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

// ---------------------------------------------------------------- Arc URL bar
static double NowMs();
// Arc-style sidebar: Dia's own sidebar toggle, back/forward/reload buttons and its real address
// field (with its suggestions, bookmark and site-menu buttons) are moved out of the top toolbar into two
// rows under the sidebar header; the top toolbar is then hidden. Like Arc's single-toolbar mode, the
// real elements are moved (not copied), so everything keeps working. Turning the patch off puts each
// element back exactly where it was.

// A property of one of Dia's elements that we change, as Dia had it: its binding, its local value, or
// nothing (then a style or default gives the value). Put back as that: the value it happened to show would
// freeze it (after Centered -> Arc -> Toolbar (Dia) the bar stayed centered, ☆ / ⋯ stuck).
struct SavedProp {
    winrt::weak_ref<mux::FrameworkElement> el;
    mux::DependencyProperty dp{nullptr};
    mux::Data::BindingBase binding{nullptr};
    wf::IInspectable local{nullptr};
};

static SavedProp SaveProp(const mux::FrameworkElement& fe, const mux::DependencyProperty& dp) {
    SavedProp s{winrt::make_weak(fe), dp};
    if (auto be = fe.GetBindingExpression(dp)) s.binding = be.ParentBinding();
    else s.local = fe.ReadLocalValue(dp);
    return s;
}

static void PutBack(const SavedProp& s) {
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

// Keep the text alive until its overrides have been restored. Dia can replace the address editor
// during navigation; a weak reference alone can expire before we remove its empty clip.
struct HiddenAddress {
    mux::FrameworkElement el{nullptr};
    SavedProp opacity, clip, hit, tab;
    int64_t opacityToken = 0, clipToken = 0;
    winrt::event_token textToken{};
    bool textWatched = false;
};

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
static void Detach(const mux::UIElement& el, const muxc::Panel& known) {
    uint32_t i;
    for (auto p : {muxm::VisualTreeHelper::GetParent(el).try_as<muxc::Panel>(), known})
        if (p && p.Children().IndexOf(el, i)) {
            p.Children().RemoveAt(i);
            return;
        }
}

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
static thread_local std::map<InstanceHandle, ArcState> t_arc;

static mux::FrameworkElement FindInRoot(const wchar_t* name, const mux::XamlRoot& root) {
    for (auto h : FindNodes(name))
        if (auto fe = Obj<mux::FrameworkElement>(h); fe && fe.XamlRoot() == root) return fe;
    return nullptr;
}

static mux::FrameworkElement FindByName(const mux::DependencyObject& under, const wchar_t* name) {
    return FindVisual(under, [name](const mux::DependencyObject& d) {
        auto fe = d.try_as<mux::FrameworkElement>();
        return fe && fe.Name() == name;
    }).try_as<mux::FrameworkElement>();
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
static void FlushArcTrailing(ArcState& st) {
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
static void OpenCommandBar() {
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
static bool ToolbarReadyForMove(const mux::FrameworkElement& bar) {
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
        static thread_local std::set<void*> tapHooked;
        if (tapHooked.insert(winrt::get_abi(address)).second)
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

// The address editor opens in one of Dia's popovers (PopoverLayoutRoot on a placement canvas), which
// Dia stretches across the page under the old toolbar spot. In Arc mode it becomes Arc's command bar:
// anchored over the sidebar pill and capped in width. Re-applied the moment Dia positions it.
static const double kCommandBarWidth = 600;
static thread_local std::set<InstanceHandle> t_popoverHooked;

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

static bool InNewTabMode();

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
static void CheckLiftedBar() {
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

static void UnthemePopovers() {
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
static void HookCommandBarPopovers(bool place) {
    static thread_local unsigned long long t_lastPopoverRev = 0;
    unsigned long long rev = Engine_TreeRevision();
    if (!place && rev == t_lastPopoverRev) return;
    t_lastPopoverRev = rev;
    for (auto h : FindNodes(L"PopoverLayoutRoot")) {
        auto layout = Obj<mux::FrameworkElement>(h);
        if (!layout) continue;
        bool fresh = !t_popoverHooked.count(h);
        if (fresh) {
            t_popoverHooked.insert(h);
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

static void ResetCommandBars() {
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

static void UpdateAddressField();
static thread_local bool t_adoptPending = false;
static thread_local winrt::event_token t_adoptToken{};

static void UpdateArcBar();
// Dia shows a tab by inserting that tab's view (with its own toolbar) and dropping the previous one.
// Swap our sidebar controls over right before the next frame is drawn, so no stale or half-styled
// frame is ever shown.
static void StyleStartPages();
static void UpdateArcWindows();
static void UpdateAddressBars();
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

static void ScheduleTitleBar();
static void ScheduleNewTabEffect();
static void ScheduleLastTabCheck();
static void NoteTabView();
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

static void UpdateArcBar() {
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
};
static thread_local std::map<InstanceHandle, ArcWinBar> t_arcWin;

    // Bookmark in ⋯ menu: while Dia's bookmark editor is open, the hidden ☆ it's anchored to stays shown (no
// width, see-through): the editor closes as soon as its anchor is collapsed. (EndBookmarkPress puts it back.)
struct BookmarkPress {
    winrt::weak_ref<mux::FrameworkElement> star;
    SavedProp minW, maxW, op, hit, margin;
    ULONGLONG since = 0;
};
static thread_local BookmarkPress t_bookmarkPress;
static bool BookmarkPressing(const mux::FrameworkElement& fe) {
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

static void LayoutArcWinSafe(const std::function<bool(const ArcWinBar&)>& which) {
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
    auto d = FindByName(host, L"AddressRichEditBox");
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
static void LayoutArcWin(ArcWinBar& b) {
    auto bar = b.toolbar.get();
    auto label = b.label;
    auto pill = b.pill.get();
    if (!bar || !label || !pill) return;
    auto source = b.st.source.get();
    auto host = source ? FindByName(source, L"AssistantBarHost") : nullptr;
    auto bookmark = host ? FindByName(host, L"BookmarkButton") : nullptr;
    auto siteMenu = host ? FindByName(host, L"SiteMenuButton") : nullptr;
    auto copyLink = host ? FindByName(host, L"CopyLinkButton") : nullptr;
    // Dia hides the site menu on chat pages, but leaves ☆ and Copy link visible. Centered exposes
    // UrlBarTrailingStack permanently, so both follow the site menu (and restore Dia's binding when a site
    // returns). Bookmark in ⋯ menu hides ☆ too (here, not in UpdateBookmarkInMenu: one owner for Visibility).
    bool siteMenuHidden = siteMenu && siteMenu.Visibility() != mux::Visibility::Visible;
    bool shown = host && host.Visibility() == mux::Visibility::Visible && host.ActualWidth() > 0;
    if (shown) AttachArcWinDisplay(b, host);
    auto reb = b.display.el.try_as<muxc::RichEditBox>();
    // (On Dia's New Tab page the field says "New Tab": that's the empty state too.)
    std::wstring text = shown && reb && !Ui_State(L"newTab") ? SiteOnly(reb) : L"";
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
    auto cards = pageGroup ? FindByName(pageGroup, L"CardCanvas") : nullptr;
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
    if (empty) text = L"Search or Enter URL…";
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
    auto ref = FindByName(bar, L"ReloadButton").try_as<muxc::Control>();
    // In the title bar, use the sidebar color directly: Dia can briefly recolor
    // the reload button on hover before the toolbar look restores its foreground.
    auto fg = ToolbarSidebar() ? SidebarTextBrush() : ref ? ref.Foreground() : reb ? reb.Foreground() : label.Foreground();
    if (label.Foreground() != fg) label.Foreground(fg);

    // Dia's page buttons that are showing: the first goes before the site, the rest after it.
    std::vector<mux::FrameworkElement> buttons;
    auto trailing = host ? FindByName(host, L"UrlBarTrailingStack").try_as<muxc::Panel>() : nullptr;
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
    } else if (auto reload = FindByName(bar, L"ReloadButton")) {  // the field's spot: after reload
        fieldL = reload.TransformToVisual(bar).TransformPoint({0, 0}).X + reload.ActualWidth() + 8;
        fieldR = barW - 8;
    }
    if (auto left = FindByName(bar, L"diatweaksArcWinLeft"); left && left.ActualWidth() > 0)
        fieldL = (std::max)(fieldL, (double)left.TransformToVisual(bar).TransformPoint({0, 0}).X + left.ActualWidth());
    if (auto right = FindByName(bar, L"diatweaksArcWinRight"); right && right.ActualWidth() > 0)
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
        else if (auto reload = FindByName(bar, L"ReloadButton")) h = reload.ActualHeight();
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
            if (trailing && trailing.ActualHeight() > 0) {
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
    auto fill = b.hover && empty ? BrushRes(L"SubtleFillColorTertiaryBrush", Rgba(0xff, 0xff, 0xff, 0x0a))
                : b.hover || empty ? BrushRes(L"SubtleFillColorSecondaryBrush", Rgba(0xff, 0xff, 0xff, 0x0f))
                                   : clear;
    if (pill.Background() != fill) pill.Background(fill);
}

static HWND TopWindowFor(const mux::XamlRoot& root);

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
            if (!source || FindByName(source, L"AssistantBarHost") != host) continue;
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
    static thread_local std::set<void*> hooked;
    auto xr = el ? el.XamlRoot() : nullptr;
    auto content = xr ? xr.Content() : nullptr;
    if (!content || !hooked.insert(winrt::get_abi(content)).second) return;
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

static void UpdateArcWindows() {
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
        auto host = FindByName(bar, L"AssistantBarHost");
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
static void UpdateCaptionTrim();
static void UpdateAddressBars() {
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

static void StyleStartPages() {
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

static bool InPopover(mux::DependencyObject d) {
    for (; d; d = muxm::VisualTreeHelper::GetParent(d))
        if (auto a = d.try_as<mux::FrameworkElement>(); a && a.Name() == L"PopoverLayoutRoot") return true;
    return false;
}

static void UpdateNewTabEffect() {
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

static void ScheduleNewTabEffect() {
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

static bool FloatingNewTabOn() { return Engine_TweakOn(L"floatingNewTab") && !Engine_Disabled(); }

static std::atomic<bool> g_newTabMode{false};
static std::atomic<bool> g_newTabClearOnOpen{false};
static std::atomic<bool> g_newTabUserArrowed{false};
static std::atomic<bool> g_newTabLayoutVisible{false};
static std::atomic<double> g_newTabTriggeredAt{-1e9};
static thread_local winrt::weak_ref<mux::FrameworkElement> t_newTabLayout;
static thread_local std::set<void*> t_hookedCommandBars;

static bool InNewTabMode() {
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
static void AfterFrames(int frames, std::function<void()> fn);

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

    if (t_hookedCommandBars.insert(winrt::get_abi(bar)).second) {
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

static void UpdateFloatingNewTabHook() {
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

static void AfterFrames(int frames, std::function<void()> fn) {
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

// ---------------------------------------------------------------- Toolbar in the title bar
// Dia builds a toolbar into every tab's pane, inside the pane's rounded border, so it scales and shows the
// pane's outline when a side panel opens. Here the shown tab's whole toolbar (NavigationBarHost, the real
// element, so everything in it keeps working) moves into a row of its own at the top of the window grid,
// above the page and side panels; the pane's toolbar row is closed up, so the page card starts below it.
// Switching tabs moves the new tab's toolbar up and gives the old one back. Split view keeps Dia's own
// layout (a toolbar in each pane, in the sidebar's colors): while more than one pane shows, the toolbar
// goes back to its pane (TitleBarMoveOn is off then, and the rules have state!=split).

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
static thread_local std::vector<TitleBarState> t_titleBars;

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

static void UpdateTitleBar() {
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
static void ScheduleTitleBar() {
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
static thread_local std::set<void*> t_noDragSidebars;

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

static HWND TopWindowFor(const mux::XamlRoot& root);

static void UpdateSidebarNoDrag() {
    if (!ArcSidebarOn() && !ArcWindowsOn()) return;  // (checked again on each press: off gives Dia its drag back)
    for (auto h : FindNodes(L"SpacesScrollViewer")) {
        auto sv = Obj<mux::UIElement>(h);
        if (!sv || !t_noDragSidebars.insert(winrt::get_abi(sv)).second) continue;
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

static void HookSidebarNewTabButtons() {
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
    static thread_local std::set<void*> hooked;
    for (auto h : FindNodes(L"SpacePagingRoot")) {
        auto el = Obj<mux::FrameworkElement>(h);
        if (!el || el.XamlRoot() != root || !hooked.insert(winrt::get_abi(el)).second) continue;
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
static void NoteTabView() { t_viewAddedAt = NowMs(); }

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
static void CheckLastTabClosed();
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
static void ScheduleLastTabCheck() {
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

static void CheckLastTabClosed() {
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

// ---------------------------------------------------------------- window buttons (minimize/maximize/close)
// Hidden window buttons must also stop being buttons: Dia registers their areas with Windows
// (InputNonClientPointerSource), so a click on the empty spot would still minimize or close Dia. While
// hidden, those regions are cleared; Dia's latest ones are put back when the buttons return.

namespace mui = winrt::Microsoft::UI::Input;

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
static thread_local std::map<InstanceHandle, CaptionState> t_caption;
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

static void TrimCaption(CaptionState& c) {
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

static void UntrimCaption(CaptionState& c) {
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
static double SlideMs(bool show) { return show ? kShowMs : kHideMs; }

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

static HWND TopWindowFor(const mux::XamlRoot& root);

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
static bool IsPeekRoot(const mux::XamlRoot& root);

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
static double TitleGapFor(const mux::FrameworkElement& group, double groupTop) {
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

static void AlignSidebarHeader() {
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
static void UpdateCaptionButtons(const std::function<bool(const mux::FrameworkElement&)>& toolbarHidden,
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

static double NowMs() {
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

static void UpdateThinToolbar() {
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

static void UpdateCaptionsForToolbar();

// Peek's preview is a Dia window shown clipped to its page: its toolbar stays where Dia puts it (so the
// page is laid out plainly under it, and the clip cuts the toolbar away).
static HWND TopWindowFor(const mux::XamlRoot& root);
static HWND t_peekWindow = nullptr;
void Ui_SetPeekWindow(HWND w) { t_peekWindow = w; }
static bool IsPeekRoot(const mux::XamlRoot& root) { return t_peekWindow && root && TopWindowFor(root) == t_peekWindow; }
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

static void UpdateHiddenToolbar() {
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
static HWND TopWindowFor(const mux::XamlRoot& root) {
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
static void UpdateCaptionTrim() {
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
static void UpdateCaptionsForToolbar() {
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

static thread_local std::set<std::pair<InstanceHandle, std::wstring>> t_watched;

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

void Ui_WatchProperty(InstanceHandle h, const std::wstring& prop) {
    if (t_watched.count({h, prop})) return;
    try {
        auto o = Obj<mux::DependencyObject>(h);
        if (!o) return;
        auto dp = PropFor(o, prop);
        if (!dp) return;
        t_watched.insert({h, prop});
        o.RegisterPropertyChangedCallback(dp, [h, prop](mux::DependencyObject const& sender,
                                                        mux::DependencyProperty const& p) {
            try {
                Engine_OnDiaChanged(h, prop, ValueText(sender.ReadLocalValue(p)));
            } catch (...) {
            }
        });
    } catch (...) {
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

// Toolbar in the title bar: Dia's drag button over the address box is gone up there and the address text
// only displays (tweaks.conf), so a click on the field opens Dia's address box, as Ctrl+L does. Clicks on
// the field's own buttons (site menu, ...) stay theirs.
// The fields already hooked, by the element itself (a handle can be reused for a new one), and only while
// Dia keeps them: fields it has dropped (each tab brings its own) are let go as new ones come.
static thread_local std::vector<winrt::weak_ref<mux::UIElement>> t_addressClickHooked;

static void HookAddressClicks() {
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

static void UpdateBookmarkInMenu() {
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

static void UpdateDownloadsFolderButton() {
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

// ---------------------------------------------------------------- tick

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

static void UpdateChatButtonHover() {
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

static void UpdateLoadingClip() {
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

static void UpdateAddressButtonHover() {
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

static void UpdateTabChatIndicators() {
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
    std::function<void(const mux::DependencyObject&, bool)> walkTabs = [&](const mux::DependencyObject& d, bool rootHasChat) {
        if (!d) return;
        if (auto uc = d.try_as<muxc::UserControl>()) {
            if (auto g = uc.Content().try_as<muxc::Grid>(); g && g.ColumnDefinitions().Size() == 5) {
                bool active = false;
                if (auto b = uc.Background().try_as<muxm::SolidColorBrush>()) active = b.Color().A == 255;
                void* id = winrt::get_abi(uc);
                if (active && ShownOnScreen(uc)) {
                    if (rootHasChat) t_chatTabRows[id] = winrt::make_weak(uc);
                    else t_chatTabRows.erase(id);
                }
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
        for (int i = 0; i < cnt; i++) walkTabs(muxm::VisualTreeHelper::GetChild(d, i), rootHasChat);
    };
    for (auto h : FindNodes(L"SpacePagingRoot")) {
        auto rootEl = Obj<mux::FrameworkElement>(h);
        if (!rootEl || !rootEl.XamlRoot() || !ShownOnScreen(rootEl)) continue;
        bool rootHasChat = chatOpenRoots.count(winrt::get_abi(rootEl.XamlRoot())) != 0;
        walkTabs(rootEl, rootHasChat);
    }
}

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

