// ==WindhawkMod==
// @id              glazewm-workspace-indicator
// @name            GlazeWM Workspace Indicator
// @description     Native workspace buttons immediately to the right of Start on Windows 11
// @version         0.1.5
// @author          slashblade
// @include         explorer.exe
// @architecture    x86-64
// @compilerOptions -lole32 -loleaut32 -lruntimeobject -lwinhttp
// @license         GPL-3.0-or-later
// ==/WindhawkMod==

// ==WindhawkModReadme==
/*
# GlazeWM Workspace Indicator
Windows 11 native XAML workspace buttons beside Start. Requires GlazeWM 3.x.
Each taskbar shows every workspace in GlazeWM configuration order, including
empty ones. Click a button to focus its workspace. The strip uses its full width.

A short accent underline marks the focused workspace. Buttons use native
hover, keyboard focus, tooltips and theme resources.
Connects directly to local GlazeWM IPC; no Zebar or helper process required.

Experimental: Windows taskbar internals vary by build. First enable may require
Microsoft symbol downloads. Horizontal Windows 11 taskbar only. Use the mod's
own settings to hide Start or pinned and running app buttons.
Settings changes reload the mod. Disconnected indicators hide automatically.
*/
// ==/WindhawkModReadme==

// ==WindhawkModSettings==
/*
- port: 6123
  $name: GlazeWM IPC port
- refreshMs: 300
  $name: Fallback polling interval (ms)
  $description: Used when event subscriptions are unavailable. Clicks and focus events always trigger immediate updates.
- configPath: ''
  $name: GlazeWM config file
  $description: Leave blank to read %USERPROFILE%\.glzr\glazewm\config.yaml.
- labelMode: name
  $name: Workspace label
  $options:
    - name: Workspace name / number
    - displayName: Display name
- buttonHeight: 32
  $name: Button height (DIPs)
- hideStartButton: false
  $name: Hide Start button
  $name:zh-CN: 不显示开始按钮
- hideTaskbarApps: false
  $name: Hide taskbar app buttons
  $name:zh-CN: 不显示任务栏应用按钮
  $description: Hide buttons for pinned and running apps on each taskbar.
*/
// ==/WindhawkModSettings==

#include <windhawk_utils.h>
#include <winhttp.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <deque>
#include <limits>
#include <mutex>
#include <string>
#include <vector>
#undef GetCurrentTime
#include <winrt/Windows.Data.Json.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.UI.Xaml.Automation.h>
#include <winrt/Windows.UI.Xaml.Controls.h>
#include <winrt/Windows.UI.Xaml.Controls.Primitives.h>
#include <winrt/Windows.UI.Xaml.Markup.h>
#include <winrt/Windows.UI.Xaml.Media.h>

using namespace winrt::Windows::UI::Xaml;
using namespace winrt::Windows::Data::Json;
using namespace winrt::Windows::Foundation;

struct Workspace {
    std::wstring id, name, label;
    bool focused = false, displayed = false;
    bool operator==(const Workspace&) const = default;
};
struct Monitor {
    std::wstring device;
    int x = 0, y = 0;
    std::vector<Workspace> workspaces;
    bool operator==(const Monitor&) const = default;
};
struct Settings {
    int port = 6123, refresh = 300, height = 32;
    bool names = true, hideStart = false, hideApps = false;
    std::wstring configPath;
} g_settings;
std::mutex g_stateMutex;
std::vector<Monitor> g_monitors;
std::deque<std::string> g_commands;
std::atomic<bool> g_unloading = false;
std::atomic<bool> g_subscribed = false;
HANDLE g_stop = nullptr, g_queryWake = nullptr, g_uiWake = nullptr;
// Short-lived Explorer processes can exit without Wh_ModBeforeUninit.
// A global joinable std::thread would terminate the host during DLL detach.
// Windows reclaims these handles on process exit. Normal unload waits below.
HANDLE g_network = nullptr, g_refresh = nullptr, g_events = nullptr;

std::vector<Monitor> ParseMonitors(std::string_view json) {
    auto root = JsonObject::Parse(winrt::to_hstring(json));
    if (!root.GetNamedBoolean(L"success", false)) throw std::runtime_error("IPC request failed");
    std::vector<Monitor> monitors;
    for (auto value : root.GetNamedObject(L"data").GetNamedArray(L"monitors")) {
        auto obj = value.GetObject();
        Monitor monitor;
        monitor.device = obj.GetNamedString(L"deviceName", L"");
        monitor.x = static_cast<int>(obj.GetNamedNumber(L"x"));
        monitor.y = static_cast<int>(obj.GetNamedNumber(L"y"));
        for (auto child : obj.GetNamedArray(L"children")) {
            auto ws = child.GetObject();
            if (ws.GetNamedString(L"type", L"") != L"workspace") continue;
            Workspace w;
            w.id = ws.GetNamedString(L"id");
            w.name = ws.GetNamedString(L"name");
            auto display = ws.GetNamedValue(L"displayName", JsonValue::CreateNullValue());
            w.label = display.ValueType() == JsonValueType::String ? std::wstring(display.GetString()) : w.name;
            w.focused = ws.GetNamedBoolean(L"hasFocus", false);
            w.displayed = ws.GetNamedBoolean(L"isDisplayed", false);
            monitor.workspaces.push_back(std::move(w));
        }
        monitors.push_back(std::move(monitor));
    }
    return monitors;
}

// GlazeWM 3.x only reports active workspaces over IPC. Read just the top-level
// workspaces block in its standard config format, without a YAML dependency.
std::string_view Trim(std::string_view value) {
    auto first = value.find_first_not_of(" \t\r");
    if (first == value.npos) return {};
    return value.substr(first, value.find_last_not_of(" \t\r") - first + 1);
}

std::wstring WorkspaceScalar(std::string_view value) {
    value = Trim(value);
    if (value.empty() || value.front() == '#') return {};
    if (value.front() == '\'' || value.front() == '"') {
        std::string decoded;
        for (size_t i = 1; i < value.size(); ++i) {
            if (value.front() == '"' && value[i] == '\\') { ++i; continue; }
            if (value[i] != value.front()) { decoded += value[i]; continue; }
            if (value.front() == '\'' && i + 1 < value.size() && value[i + 1] == '\'') {
                decoded += '\'';
                ++i;
                continue;
            }
            auto rest = Trim(value.substr(i + 1));
            if (!rest.empty() && rest.front() != '#') break;
            if (value.front() == '\'') return std::wstring(winrt::to_hstring(decoded));
            return std::wstring(JsonValue::Parse(winrt::to_hstring(value.substr(0, i + 1))).GetString());
        }
        throw std::runtime_error("Invalid quoted workspace field");
    }
    value = Trim(value.substr(0, std::min(value.find(" #"), value.find("\t#"))));
    if (value == "null" || value == "~") return {};
    if (value.find_first_of("|>&*![{") == 0) throw std::runtime_error("Unsupported workspace field");
    return std::wstring(winrt::to_hstring(value));
}

std::vector<Workspace> ParseWorkspaceConfig(std::string_view yaml) {
    if (yaml.starts_with("\xEF\xBB\xBF")) yaml.remove_prefix(3);
    std::vector<Workspace> result;
    bool inWorkspaces = false;
    size_t listIndent = yaml.npos;
    while (!yaml.empty()) {
        auto end = yaml.find('\n');
        auto raw = yaml.substr(0, end);
        yaml.remove_prefix(end == yaml.npos ? yaml.size() : end + 1);
        auto line = Trim(raw);
        if (line.empty() || line.front() == '#') continue;
        auto indent = raw.find_first_not_of(" \t");
        if (!inWorkspaces) {
            if (indent == 0 && line.starts_with("workspaces:")) {
                auto tail = Trim(line.substr(sizeof("workspaces:") - 1));
                if (!tail.empty() && tail.front() != '#') return {};
                inWorkspaces = true;
            }
            continue;
        }
        bool item = line == "-" || line.starts_with("- ");
        if (!indent && !item) break;
        if (item && (listIndent == yaml.npos || indent == listIndent)) {
            listIndent = indent;
            result.emplace_back();
            line = Trim(line.substr(1));
        } else if (result.empty() || indent <= listIndent) return {};
        if (line.starts_with("name:")) result.back().name = WorkspaceScalar(line.substr(5));
        else if (line.starts_with("display_name:")) result.back().label = WorkspaceScalar(line.substr(13));
    }
    for (auto& ws : result) {
        if (ws.name.empty()) return {};
        if (ws.label.empty()) ws.label = ws.name;
    }
    return result;
}

std::wstring WorkspaceConfigPath() {
    if (!g_settings.configPath.empty()) return g_settings.configPath;
    wchar_t path[MAX_PATH];
    DWORD size = ExpandEnvironmentStringsW(L"%USERPROFILE%\\.glzr\\glazewm\\config.yaml", path, ARRAYSIZE(path));
    return size && size <= ARRAYSIZE(path) ? path : L"";
}

struct WorkspaceConfig {
    std::wstring path = WorkspaceConfigPath();
    std::vector<Workspace> entries;
    FILETIME modified{};
    ULONGLONG nextCheck = 0;

    void Refresh() {
        auto now = GetTickCount64();
        if (now < nextCheck) return;
        nextCheck = now + 1000;
        WIN32_FILE_ATTRIBUTE_DATA info{};
        if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &info)) {
            entries.clear();
            modified = {};
            return;
        }
        if (CompareFileTime(&modified, &info.ftLastWriteTime) == 0) return;
        if (info.nFileSizeHigh || info.nFileSizeLow > 4 * 1024 * 1024) {
            entries.clear();
            return;
        }
        std::string data(info.nFileSizeLow, '\0');
        HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                  nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file == INVALID_HANDLE_VALUE) return;
        DWORD bytes = 0;
        BOOL read = ReadFile(file, data.data(), info.nFileSizeLow, &bytes, nullptr);
        CloseHandle(file);
        if (!read || bytes != data.size()) return;
        try { entries = ParseWorkspaceConfig(data); }
        catch (...) { entries.clear(); }
        modified = info.ftLastWriteTime;
        if (entries.empty()) Wh_Log(L"Could not read the workspace list, showing active workspaces only");
    }
};

void ApplyWorkspaceConfig(std::vector<Monitor>& monitors, const std::vector<Workspace>& entries) {
    if (entries.empty()) return;
    for (auto& monitor : monitors) {
        auto active = std::move(monitor.workspaces);
        monitor.workspaces = entries;
        for (auto& ws : monitor.workspaces) {
            auto match = std::find_if(active.begin(), active.end(), [&](const auto& item) { return item.name == ws.name; });
            if (match == active.end()) continue;
            // The name is the click target. Keep the button when a workspace
            // gains or loses a runtime id, including while the pointer is down.
            ws.focused = match->focused;
            ws.displayed = match->displayed;
        }
    }
}

void FocusWorkspace(const std::wstring& name) {
    if (g_unloading) return;
    // GlazeWM's IPC parser uses Rust split_whitespace(), even inside quotes.
    constexpr std::wstring_view whitespace = L" \t\n\v\f\r\u0085\u00a0\u1680"
        L"\u2000\u2001\u2002\u2003\u2004\u2005\u2006\u2007\u2008\u2009\u200a\u2028\u2029\u202f\u205f\u3000";
    if (name.find_first_of(whitespace) != std::wstring::npos) {
        Wh_Log(L"GlazeWM IPC cannot address a workspace name containing whitespace");
        return;
    }
    std::lock_guard lock(g_stateMutex);
    if (g_commands.size() < 16) {
        g_commands.push_back("command focus --workspace=" + winrt::to_string(name));
        if (g_queryWake) SetEvent(g_queryWake);
    }
}

struct HttpHandle {
    HINTERNET value = nullptr;
    explicit HttpHandle(HINTERNET h = nullptr) : value(h) {}
    ~HttpHandle() { if (value) WinHttpCloseHandle(value); }
    HttpHandle(const HttpHandle&) = delete;
};
// One worker owns each channel. The watchdog and unload path can cancel
// a blocking receive by closing its published WebSocket handle.
struct SocketSlot {
    std::mutex mutex;
    HINTERNET handle = nullptr;
    ULONGLONG deadline = 0;

    void Cancel(bool force) {
        std::lock_guard lock(mutex);
        if (handle && (force || (deadline && GetTickCount64() >= deadline))) {
            WinHttpCloseHandle(handle);
            handle = nullptr;
            deadline = 0;
        }
    }
} g_querySocket, g_eventSocket;

struct WebSocket {
    SocketSlot& slot;
    HttpHandle session, connection, request;
    HINTERNET socket = nullptr;

    explicit WebSocket(SocketSlot& slot) : slot(slot) {}
    ~WebSocket() { slot.Cancel(true); }

    void Connect() {
        session.value = WinHttpOpen(L"GlazeWM Windhawk/0.1", WINHTTP_ACCESS_TYPE_NO_PROXY, nullptr, nullptr, 0);
        if (!session.value) throw std::runtime_error("WinHttpOpen");
        WinHttpSetTimeouts(session.value, 1000, 1000, 1000, 1000);
        connection.value = WinHttpConnect(session.value, L"127.0.0.1", g_settings.port, 0);
        if (!connection.value) throw std::runtime_error("WinHttpConnect");
        request.value = WinHttpOpenRequest(connection.value, L"GET", L"/", nullptr, nullptr, nullptr, 0);
        if (!request.value || !WinHttpSetOption(request.value, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, nullptr, 0) ||
            !WinHttpSendRequest(request.value, nullptr, 0, nullptr, 0, 0, 0) || !WinHttpReceiveResponse(request.value, nullptr))
            throw std::runtime_error("IPC connection");
        std::lock_guard lock(slot.mutex);
        if (g_unloading) throw std::runtime_error("Unloading");
        socket = WinHttpWebSocketCompleteUpgrade(request.value, 0);
        if (!socket) throw std::runtime_error("IPC upgrade");
        slot.handle = socket;
    }

    void Receive(std::string& response) {
        response.clear();
        for (;;) {
            char buffer[8192];
            DWORD count = 0;
            WINHTTP_WEB_SOCKET_BUFFER_TYPE type;
            if (g_unloading || WinHttpWebSocketReceive(socket, buffer, sizeof(buffer), &count, &type) ||
                (type != WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE && type != WINHTTP_WEB_SOCKET_UTF8_FRAGMENT_BUFFER_TYPE) ||
                response.size() + count > 8 * 1024 * 1024) throw std::runtime_error("IPC receive");
            response.append(buffer, count);
            if (type == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE) return;
        }
    }

    void Exchange(const std::string& command, std::string& response) {
        {
            std::lock_guard lock(slot.mutex);
            if (slot.handle != socket || g_unloading) throw std::runtime_error("IPC closed");
            slot.deadline = GetTickCount64() + 2000;
        }
        if (WinHttpWebSocketSend(socket, WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE,
                                 const_cast<char*>(command.data()), static_cast<DWORD>(command.size())))
            throw std::runtime_error("IPC send");
        Receive(response);
        std::lock_guard lock(slot.mutex);
        if (slot.handle != socket) throw std::runtime_error("IPC timeout");
        slot.deadline = 0;
    }
};

// Keep notifications off the request socket so a push can never be
// mistaken for a command reply. Auto-reset events coalesce pending updates.
void EventLoop() {
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    while (!g_unloading) {
        try {
            WebSocket events(g_eventSocket);
            events.Connect();
            std::string message;
            events.Exchange("sub -e focus_changed workspace_activated workspace_deactivated workspace_updated "
                            "monitor_added monitor_removed monitor_updated user_config_changed", message);
            auto reply = JsonObject::Parse(winrt::to_hstring(message));
            if (!reply.GetNamedBoolean(L"success", false) || !reply.GetNamedObject(L"data").HasKey(L"subscriptionId"))
                throw std::runtime_error("Subscription failed");
            g_subscribed = true;
            SetEvent(g_queryWake); // Cover changes between the first snapshot and subscription.
            while (!g_unloading) {
                events.Receive(message); // An idle subscription has no response deadline.
                SetEvent(g_queryWake);
            }
        } catch (...) { /* Poll while GlazeWM is unavailable or lacks these events. */ }
        if (g_subscribed.exchange(false)) SetEvent(g_queryWake);
        if (WaitForSingleObject(g_stop, 2000) != WAIT_TIMEOUT) break;
    }
    winrt::uninit_apartment();
}

void PublishMonitors(std::vector<Monitor> monitors) {
    {
        std::lock_guard lock(g_stateMutex);
        if (g_monitors == monitors) return;
        g_monitors = std::move(monitors);
    }
    SetEvent(g_uiWake);
}

void NetworkLoop() {
    winrt::init_apartment(winrt::apartment_type::multi_threaded);
    WorkspaceConfig config;
    HANDLE wake[] = {g_stop, g_queryWake};
    while (!g_unloading) {
        try {
            WebSocket queries(g_querySocket);
            queries.Connect();
            while (!g_unloading) {
                std::deque<std::string> commands;
                { std::lock_guard lock(g_stateMutex); commands.swap(g_commands); }
                std::string response;
                for (auto& command : commands) {
                    queries.Exchange(command, response);
                    if (!JsonObject::Parse(winrt::to_hstring(response)).GetNamedBoolean(L"success", false))
                        Wh_Log(L"GlazeWM rejected focus command: %s", winrt::to_hstring(response).c_str());
                }
                queries.Exchange("query monitors", response);
                auto monitors = ParseMonitors(response);
                config.Refresh();
                ApplyWorkspaceConfig(monitors, config.entries);
                PublishMonitors(std::move(monitors));
                // Periodic reconciliation also picks up config edits and missed events.
                DWORD timeout = g_subscribed ? 1000 : g_settings.refresh;
                if (WaitForMultipleObjects(ARRAYSIZE(wake), wake, FALSE, timeout) == WAIT_OBJECT_0) break;
            }
        } catch (...) { /* GlazeWM absent/restarting: hide stale data, then retry. */ }
        PublishMonitors({});
        { std::lock_guard lock(g_stateMutex); g_commands.clear(); }
        if (WaitForSingleObject(g_stop, 1000) != WAIT_TIMEOUT) break;
    }
    winrt::uninit_apartment();
}

template <typename F>
FrameworkElement EnumChildElements(FrameworkElement element, F callback) {
    for (int i = 0; i < Media::VisualTreeHelper::GetChildrenCount(element); ++i) {
        auto child = Media::VisualTreeHelper::GetChild(element, i).try_as<FrameworkElement>();
        if (child && callback(child)) return child;
    }
    return nullptr;
}
FrameworkElement FindChildByName(FrameworkElement parent, PCWSTR name) {
    return EnumChildElements(parent, [=](auto child) { return child.Name() == name; });
}

FrameworkElement FindSelfOrChildByClassName(FrameworkElement content, PCWSTR className) {
    if (!content) return nullptr;
    auto matches = [=](const FrameworkElement& element) { return winrt::get_class_name(element) == className; };
    return matches(content) ? content : EnumChildElements(content, matches);
}

struct Strip {
    HWND hwnd;
    FrameworkElement start{nullptr};
    FrameworkElement repeater{nullptr};
    FrameworkElement marginOwner{nullptr};
    Controls::Grid root{nullptr};
    Controls::Border view{nullptr};
    Controls::StackPanel panel{nullptr};
    Thickness originalMargin{};
    std::vector<std::pair<DependencyProperty, winrt::Windows::Foundation::IInspectable>> savedProperties;
    std::vector<std::pair<Controls::Button, winrt::event_token>> handlers;
    std::vector<Workspace> shown;
    struct HiddenButton {
        FrameworkElement element;
        winrt::Windows::Foundation::IInspectable originalVisibility;
    };
    std::vector<HiddenButton> hidden;
    double reserved = 0;
};
// Accessed only on the taskbar UI thread.
thread_local std::vector<Strip> g_strips;

// On 26H2 a left margin on the repeater shifts the tray visuals without
// moving their hit targets. Keep Start in layout as a zero-width spacer
// and reserve the strip in its trailing margin, just as for visible Start.
void PrepareSpacing(Strip& strip, bool frameIsContent) {
    bool useRepeater = g_settings.hideStart && !frameIsContent;
    strip.marginOwner = useRepeater ? strip.repeater : strip.start;
    auto& owner = strip.marginOwner;
    strip.originalMargin = owner.Margin();
    auto save = [&](DependencyProperty property) {
        strip.savedProperties.emplace_back(property, owner.ReadLocalValue(property));
    };
    save(FrameworkElement::MarginProperty());
    if (g_settings.hideStart && frameIsContent) {
        save(FrameworkElement::MinWidthProperty());
        save(FrameworkElement::MaxWidthProperty());
        save(UIElement::IsHitTestVisibleProperty());
        auto control = owner.try_as<Controls::Control>();
        if (control) save(Controls::Control::IsTabStopProperty());
        owner.MinWidth(0);
        owner.MaxWidth(0);
        owner.IsHitTestVisible(false);
        if (control) control.IsTabStop(false);
    }
}

void ReserveSpace(Strip& strip, double reserve) {
    if (strip.reserved == reserve) return;
    auto margin = strip.originalMargin;
    if (strip.marginOwner == strip.repeater) margin.Left += reserve;
    else margin.Right += reserve;
    strip.marginOwner.Margin(margin);
    strip.reserved = reserve;
}

void RestoreSpacing(Strip& strip) {
    for (const auto& [property, value] : strip.savedProperties) {
        if (value == DependencyProperty::UnsetValue()) strip.marginOwner.ClearValue(property);
        else strip.marginOwner.SetValue(property, value);
    }
}

void RestoreVisibility(const Strip::HiddenButton& button) {
    auto property = UIElement::VisibilityProperty();
    if (button.originalVisibility == DependencyProperty::UnsetValue()) button.element.ClearValue(property);
    else button.element.SetValue(property, button.originalVisibility);
}

void CollectAppButtons(FrameworkElement parent, std::vector<FrameworkElement>& buttons) {
    for (int i = 0, count = Media::VisualTreeHelper::GetChildrenCount(parent); i < count; ++i) {
        auto child = Media::VisualTreeHelper::GetChild(parent, i).try_as<FrameworkElement>();
        if (!child) continue;
        auto type = winrt::get_class_name(child);
        if (type == L"Taskbar.TaskListButton" || type == L"Taskbar.TaskListLabeledButton") buttons.push_back(child);
        else CollectAppButtons(child, buttons);
    }
}

void UpdateHiddenButtons(Strip& strip) {
    std::vector<FrameworkElement> targets;
    if (strip.marginOwner == strip.repeater && strip.start) targets.push_back(strip.start);
    if (g_settings.hideApps) CollectAppButtons(strip.repeater, targets);
    // Explorer can detach or recycle an app button between snapshots.
    std::erase_if(strip.hidden, [&](const auto& saved) {
        if (std::find(targets.begin(), targets.end(), saved.element) != targets.end()) return false;
        RestoreVisibility(saved);
        return true;
    });
    for (const auto& element : targets) {
        if (element.Visibility() == Visibility::Collapsed) continue;
        if (std::none_of(strip.hidden.begin(), strip.hidden.end(), [&](const auto& saved) { return saved.element == element; }))
            strip.hidden.push_back({element, element.ReadLocalValue(UIElement::VisibilityProperty())});
        element.Visibility(Visibility::Collapsed);
    }
}
void ClearButtons(Strip& strip) {
    for (auto& [button, token] : strip.handlers) button.Click(token);
    strip.handlers.clear();
    strip.panel.Children().Clear();
}
void RemoveStrip(Strip& strip) {
    ClearButtons(strip);
    uint32_t index;
    if (strip.root.Children().IndexOf(strip.view, index)) strip.root.Children().RemoveAt(index);
    RestoreSpacing(strip);
    for (const auto& button : strip.hidden) RestoreVisibility(button);
}

// Keep the same controls while focus/display state changes. Replacing a pressed
// button during polling loses its pointer capture, so release never fires Click.
bool SameWorkspaceButtons(const std::vector<Workspace>& before, const std::vector<Workspace>& after) {
    return before.size() == after.size() && std::equal(before.begin(), before.end(), after.begin(),
        [](const auto& a, const auto& b) { return a.id == b.id && a.name == b.name; });
}

void UpdateButton(const Controls::Button& button, const Workspace& workspace) {
    auto grid = button.Content().as<Controls::Grid>();
    grid.FindName(L"Label").as<Controls::TextBlock>().Text(g_settings.names ? workspace.name : workspace.label);
    grid.FindName(L"ActiveLine").as<Controls::Border>().Visibility(workspace.focused ? Visibility::Visible : Visibility::Collapsed);
    std::wstring accessible = L"GlazeWM " + workspace.name + L": " + workspace.label;
    if (workspace.focused) accessible += L" (focused)";
    else if (workspace.displayed) accessible += L" (displayed)";
    Automation::AutomationProperties::SetName(button, accessible);
    Controls::ToolTipService::SetToolTip(button, winrt::box_value(accessible));
}

Controls::Button MakeButton(const Workspace& workspace) {
    // Match the 24-DIP tray icon pitch for numbers. Longer labels expand
    // the cell symmetrically. Keep text centered and anchor the underline
    // 3 DIPs above the bottom edge, like the compact taskbar app indicator.
    auto button = Markup::XamlReader::Load(LR"(<Button xmlns="http://schemas.microsoft.com/winfx/2006/xaml/presentation"
        xmlns:x="http://schemas.microsoft.com/winfx/2006/xaml"
        Padding="0" MinWidth="24" MinHeight="0" Margin="0" CornerRadius="5" BorderThickness="0"
        Background="Transparent" FontFamily="Segoe UI Variable Text, Segoe UI" FontSize="12"
        Foreground="{ThemeResource SystemControlForegroundBaseHighBrush}" VerticalAlignment="Center"
        HorizontalContentAlignment="Stretch" VerticalContentAlignment="Stretch">
        <Grid MinWidth="24">
        <TextBlock x:Name="Label" Margin="6,0" VerticalAlignment="Center" TextAlignment="Center"/>
        <Border x:Name="ActiveLine" Height="2" Width="10" CornerRadius="1" HorizontalAlignment="Center" VerticalAlignment="Bottom" Margin="0,0,0,3" Background="{ThemeResource SystemControlHighlightAccentBrush}"/>
        </Grid></Button>)").as<Controls::Button>();
    button.Height(g_settings.height);
    UpdateButton(button, workspace);
    return button;
}

double MeasureStrip(const Controls::StackPanel& panel) {
    panel.Measure({std::numeric_limits<float>::infinity(), static_cast<float>(g_settings.height)});
    return panel.DesiredSize().Width;
}

bool ApplyStyle(XamlRoot xamlRoot, HWND hwnd) {
    auto content = xamlRoot.Content().try_as<FrameworkElement>();
    // The new 26H2 taskbar uses TaskbarFrame itself as Content. Older
    // layouts put it directly inside a container. Check each taskbar separately.
    auto frame = FindSelfOrChildByClassName(content, L"Taskbar.TaskbarFrame");
    if (!frame) {
        static thread_local bool reported = false;
        if (content && !reported) {
            Wh_Log(L"TaskbarFrame not found in XAML content (%s)", winrt::get_class_name(content).c_str());
            reported = true;
        }
        return false;
    }
    auto rootElement = FindChildByName(frame, L"RootGrid");
    auto root = rootElement ? rootElement.try_as<Controls::Grid>() : nullptr;
    if (!root) return false;
    auto repeater = FindChildByName(root, L"TaskbarFrameRepeater");
    if (!repeater) return false;
    auto start = EnumChildElements(repeater, [](auto child) { return Automation::AutomationProperties::GetAutomationId(child) == L"StartButton"; });
    if (!start && (!g_settings.hideStart || frame == content)) return false;
    auto it = std::find_if(g_strips.begin(), g_strips.end(), [&](auto& s) { return s.hwnd == hwnd; });
    if (it != g_strips.end() && (it->start != start || it->root != root || it->repeater != repeater)) {
        RemoveStrip(*it); g_strips.erase(it); it = g_strips.end();
    }
    if (it == g_strips.end()) {
        Wh_Log(L"Taskbar %p: TaskbarFrame is %s", hwnd, frame == content ? L"XamlRoot.Content" : L"a child of XamlRoot.Content");
        Strip s;
        s.hwnd = hwnd; s.start = start; s.root = root; s.repeater = repeater;
        s.panel = Controls::StackPanel(); s.panel.Orientation(Controls::Orientation::Horizontal);
        s.view = Controls::Border(); s.view.Child(s.panel);
        s.view.HorizontalAlignment(HorizontalAlignment::Left);
        s.view.VerticalAlignment(VerticalAlignment::Top);
        Controls::Grid::SetColumnSpan(s.view, std::max(1u, root.ColumnDefinitions().Size()));
        Controls::Grid::SetRowSpan(s.view, std::max(1u, root.RowDefinitions().Size()));
        Controls::Canvas::SetZIndex(s.view, 100);
        root.Children().Append(s.view);
        g_strips.push_back(std::move(s)); it = std::prev(g_strips.end());
        PrepareSpacing(*it, frame == content);
    }
    auto& s = *it;
    if (s.marginOwner == repeater || g_settings.hideApps) UpdateHiddenButtons(s);
    MONITORINFOEXW info{}; info.cbSize = sizeof(info);
    GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &info);
    std::vector<Workspace> workspaces;
    {
        std::lock_guard lock(g_stateMutex);
        auto monitor = std::find_if(g_monitors.begin(), g_monitors.end(), [&](auto& m) { return _wcsicmp(m.device.c_str(), info.szDevice) == 0; });
        if (monitor == g_monitors.end()) monitor = std::find_if(g_monitors.begin(), g_monitors.end(), [&](auto& m) { return m.x == info.rcMonitor.left && m.y == info.rcMonitor.top; });
        if (monitor != g_monitors.end()) workspaces = monitor->workspaces;
    }
    if (root.ActualHeight() > root.ActualWidth() ||
        (!g_settings.hideStart && start.Visibility() != Visibility::Visible)) workspaces.clear();
    if (s.shown != workspaces) {
        if (SameWorkspaceButtons(s.shown, workspaces)) {
            for (size_t i = 0; i < workspaces.size(); ++i) {
                if (s.shown[i] != workspaces[i]) UpdateButton(s.handlers[i].first, workspaces[i]);
            }
        } else {
            ClearButtons(s);
            for (auto& workspace : workspaces) {
                auto button = MakeButton(workspace);
                auto token = button.Click([name = workspace.name](auto&&, auto&&) { FocusWorkspace(name); });
                s.handlers.emplace_back(button, token);
                s.panel.Children().Append(button);
            }
        }
        s.shown = workspaces;
    }
    double width = workspaces.empty() ? 0 : MeasureStrip(s.panel);
    double reserve = width ? width + 8 : 0;
    ReserveSpace(s, reserve);
    if (s.view.Width() != width) s.view.Width(width);
    if (s.view.Height() != g_settings.height) s.view.Height(g_settings.height);
    auto position = s.marginOwner.TransformToVisual(root).TransformPoint({0, 0});
    double left = s.marginOwner == repeater ? position.X - reserve + 4 : position.X + start.ActualWidth() + 4;
    double centerY = g_settings.hideStart ? root.ActualHeight() / 2 : position.Y + start.ActualHeight() / 2;
    Thickness placement{std::max(0.0, left), std::max(0.0, centerY - g_settings.height / 2.0), 0, 0};
    if (s.view.Margin() != placement) s.view.Margin(placement);
    auto visibility = width > 0 ? Visibility::Visible : Visibility::Collapsed;
    if (s.view.Visibility() != visibility) s.view.Visibility(visibility);
    return true;
}

// Taskbar host discovery / UI-thread bridge adapted from m417z's
// taskbar-start-button-position and ptrkhh's hide-start-button (GPL-3.0).
void* CTaskBand_ITaskListWndSite_vftable;
void* CSecondaryTaskBand_ITaskListWndSite_vftable;

using CTaskBand_GetTaskbarHost_t = void*(WINAPI*)(void* pThis, void** result);
CTaskBand_GetTaskbarHost_t CTaskBand_GetTaskbarHost_Original;

void* TaskbarHost_FrameHeight_Original;

using CSecondaryTaskBand_GetTaskbarHost_t = void*(WINAPI*)(void* pThis,
                                                           void** result);
CSecondaryTaskBand_GetTaskbarHost_t CSecondaryTaskBand_GetTaskbarHost_Original;

using std__Ref_count_base__Decref_t = void(WINAPI*)(void* pThis);
std__Ref_count_base__Decref_t std__Ref_count_base__Decref_Original;

XamlRoot XamlRootFromTaskbarHostSharedPtr(void* taskbarHostSharedPtr[2]) {
    if (!taskbarHostSharedPtr[0] && !taskbarHostSharedPtr[1])
        return nullptr;

    size_t offset;
    const BYTE* b = (const BYTE*)TaskbarHost_FrameHeight_Original;
    if (b[0] == 0x48 && b[1] == 0x83 && b[2] == 0xEC && b[4] == 0x48 &&
        b[5] == 0x83 && b[6] == 0xC1 && b[7] <= 0x7F)
        offset = b[7];
    else {
        Wh_Log(L"Unsupported TaskbarHost::FrameHeight; refusing to guess an offset");
        std__Ref_count_base__Decref_Original(taskbarHostSharedPtr[1]);
        return nullptr;
    }

    auto* unk = *(::IUnknown**)((BYTE*)taskbarHostSharedPtr[0] + offset);
    FrameworkElement fe = nullptr;
    if (unk) unk->QueryInterface(winrt::guid_of<FrameworkElement>(),
                        winrt::put_abi(fe));

    auto result = fe ? fe.XamlRoot() : nullptr;
    std__Ref_count_base__Decref_Original(taskbarHostSharedPtr[1]);
    return result;
}

XamlRoot GetTaskbarXamlRoot(HWND hWnd, bool isSecondary) {
    HWND hTaskSwWnd = isSecondary
        ? (HWND)FindWindowEx(hWnd, nullptr, L"WorkerW", nullptr)
        : (HWND)GetProp(hWnd, L"TaskbandHWND");
    if (!hTaskSwWnd)
        return nullptr;

    void* vftable = isSecondary ? CSecondaryTaskBand_ITaskListWndSite_vftable
                                : CTaskBand_ITaskListWndSite_vftable;
    void* p = (void*)GetWindowLongPtr(hTaskSwWnd, 0); if (!p) return nullptr;
    for (int i = 0; *(void**)p != vftable; i++) {
        if (i == 20)
            return nullptr;
        p = (void**)p + 1;
    }

    void* sharedPtr[2]{};
    if (isSecondary)
        CSecondaryTaskBand_GetTaskbarHost_Original(p, sharedPtr);
    else
        CTaskBand_GetTaskbarHost_Original(p, sharedPtr);
    return XamlRootFromTaskbarHostSharedPtr(sharedPtr);
}

HWND FindCurrentProcessTaskbarWnd() {
    HWND hWnd = nullptr;
    while ((hWnd = FindWindowEx(nullptr, hWnd, L"Shell_TrayWnd", nullptr))) {
        DWORD pid;
        GetWindowThreadProcessId(hWnd, &pid);
        if (pid == GetCurrentProcessId())
            return hWnd;
    }
    return nullptr;
}

void ApplySettingsFromTaskbarThread() {
    if (g_unloading) {
        for (auto& strip : g_strips) {
            try { RemoveStrip(strip); } catch (...) { Wh_Log(L"Strip cleanup failed"); }
        }
        g_strips.clear();
        return;
    }
    for (auto it = g_strips.begin(); it != g_strips.end();) {
        if (!IsWindow(it->hwnd)) {
            try { RemoveStrip(*it); } catch (...) {}
            it = g_strips.erase(it);
        } else ++it;
    }
    EnumThreadWindows(
        GetCurrentThreadId(),
        [](HWND hWnd, LPARAM) -> BOOL {
            WCHAR cls[32];
            if (GetClassName(hWnd, cls, ARRAYSIZE(cls)) == 0)
                return TRUE;

            try {
                XamlRoot xamlRoot = nullptr;
                if (_wcsicmp(cls, L"Shell_TrayWnd") == 0)
                    xamlRoot = GetTaskbarXamlRoot(hWnd, false);
                else if (_wcsicmp(cls, L"Shell_SecondaryTrayWnd") == 0)
                    xamlRoot = GetTaskbarXamlRoot(hWnd, true);

                if (xamlRoot) ApplyStyle(xamlRoot, hWnd);
            } catch (...) { Wh_Log(L"Taskbar layout update failed"); }
            return TRUE;
        },
        0);
}

void ApplySettings(HWND hTaskbarWnd) {
    static const UINT msg =
        RegisterWindowMessage(L"Windhawk_RunFromWindowThread_" WH_MOD_ID);

    DWORD threadId = GetWindowThreadProcessId(hTaskbarWnd, nullptr);
    if (!threadId)
        return;

    if (threadId == GetCurrentThreadId()) {
        ApplySettingsFromTaskbarThread();
        return;
    }

    HHOOK hook = SetWindowsHookEx(
        WH_CALLWNDPROC,
        [](int nCode, WPARAM wParam, LPARAM lParam) -> LRESULT {
            if (nCode == HC_ACTION &&
                ((const CWPSTRUCT*)lParam)->message == msg)
                ApplySettingsFromTaskbarThread();
            return CallNextHookEx(nullptr, nCode, wParam, lParam);
        },
        nullptr, threadId);
    if (!hook)
        return;

    SendMessage(hTaskbarWnd, msg, 0, 0);
    UnhookWindowsHookEx(hook);
}

bool HookTaskbarDllSymbols() {
    HMODULE module =
        LoadLibraryEx(L"taskbar.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!module)
        return false;

    WindhawkUtils::SYMBOL_HOOK taskbarDllHooks[] = {
        {{LR"(const CTaskBand::`vftable'{for `ITaskListWndSite'})"},
         &CTaskBand_ITaskListWndSite_vftable},
        {{LR"(const CSecondaryTaskBand::`vftable'{for `ITaskListWndSite'})"},
         &CSecondaryTaskBand_ITaskListWndSite_vftable},
        {{LR"(public: virtual class std::shared_ptr<class TaskbarHost> __cdecl CTaskBand::GetTaskbarHost(void)const )"},
         &CTaskBand_GetTaskbarHost_Original},
        {{LR"(public: int __cdecl TaskbarHost::FrameHeight(void)const )"},
         &TaskbarHost_FrameHeight_Original},
        {{LR"(public: virtual class std::shared_ptr<class TaskbarHost> __cdecl CSecondaryTaskBand::GetTaskbarHost(void)const )"},
         &CSecondaryTaskBand_GetTaskbarHost_Original},
        {{LR"(public: void __cdecl std::_Ref_count_base::_Decref(void))"},
         &std__Ref_count_base__Decref_Original},
    };
    return HookSymbols(module, taskbarDllHooks, ARRAYSIZE(taskbarDllHooks));
}

void RefreshLoop() {
    HANDLE wake[] = {g_stop, g_uiWake};
    ULONGLONG nextLayout = 0;
    bool changed = false;
    while (!g_unloading) {
        g_querySocket.Cancel(false);
        g_eventSocket.Cancel(false);
        auto now = GetTickCount64();
        // Periodic layout checks cover taskbar recreation and new app buttons.
        if (changed || now >= nextLayout) {
            if (auto taskbar = FindCurrentProcessTaskbarWnd()) ApplySettings(taskbar);
            nextLayout = now + (g_settings.hideApps ? 300 : 1000);
        }
        DWORD result = WaitForMultipleObjects(ARRAYSIZE(wake), wake, FALSE, 100);
        if (result == WAIT_OBJECT_0 || result == WAIT_FAILED) break;
        changed = result == WAIT_OBJECT_0 + 1;
    }
}
void CloseWorkerEvents() {
    for (auto event : {&g_stop, &g_queryWake, &g_uiWake}) {
        if (*event) CloseHandle(*event);
        *event = nullptr;
    }
}
bool CreateWorkerEvents() {
    g_stop = CreateEvent(nullptr, TRUE, FALSE, nullptr);
    g_queryWake = CreateEvent(nullptr, FALSE, FALSE, nullptr);
    g_uiWake = CreateEvent(nullptr, FALSE, FALSE, nullptr);
    if (g_stop && g_queryWake && g_uiWake) return true;
    CloseWorkerEvents();
    return false;
}
BOOL Wh_ModInit() {
    g_settings.hideStart = Wh_GetIntSetting(L"hideStartButton");
    g_settings.hideApps = Wh_GetIntSetting(L"hideTaskbarApps");
    g_settings.port = std::clamp(Wh_GetIntSetting(L"port"), 1, 65535);
    g_settings.refresh = std::clamp(Wh_GetIntSetting(L"refreshMs"), 100, 5000);
    g_settings.height = std::clamp(Wh_GetIntSetting(L"buttonHeight"), 24, 48);
    auto mode = Wh_GetStringSetting(L"labelMode");
    g_settings.names = !mode || std::wstring_view(mode) != L"displayName";
    Wh_FreeStringSetting(mode);
    auto path = Wh_GetStringSetting(L"configPath");
    g_settings.configPath = path ? path : L"";
    Wh_FreeStringSetting(path);
    if (!HookTaskbarDllSymbols()) return FALSE;
    return CreateWorkerEvents();
}
template <void (*Loop)()>
DWORD WINAPI RunWorker(void*) noexcept {
    try {
        Loop();
        return 0;
    } catch (...) {
        Wh_Log(L"Background thread failed");
        return 1;
    }
}

void StopWorkers() {
    g_unloading = true;
    if (g_stop) SetEvent(g_stop);
    g_querySocket.Cancel(true);
    g_eventSocket.Cancel(true);
    for (auto worker : {&g_network, &g_events, &g_refresh}) {
        if (!*worker) continue;
        WaitForSingleObject(*worker, INFINITE);
        CloseHandle(*worker);
        *worker = nullptr;
    }
}

void Wh_ModAfterInit() {
    g_network = CreateThread(nullptr, 0, RunWorker<NetworkLoop>, nullptr, 0, nullptr);
    if (g_network)
        g_refresh = CreateThread(nullptr, 0, RunWorker<RefreshLoop>, nullptr, 0, nullptr);
    if (!g_refresh) {
        StopWorkers();
        Wh_Log(L"Could not start background threads");
        return;
    }
    g_events = CreateThread(nullptr, 0, RunWorker<EventLoop>, nullptr, 0, nullptr);
    if (!g_events) Wh_Log(L"Could not start event listener, using polling");
}
void Wh_ModSettingsChanged(BOOL* reload) { *reload = TRUE; }
void Wh_ModBeforeUninit() {
    StopWorkers();
    if (auto taskbar = FindCurrentProcessTaskbarWnd()) ApplySettings(taskbar);
}
void Wh_ModUninit() {
    CloseWorkerEvents();
}
