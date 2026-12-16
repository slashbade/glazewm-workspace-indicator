// ==WindhawkMod==
// @id              glazewm-workspace-indicator
// @name            GlazeWM Workspace Indicator
// @description     Native workspace buttons immediately to the right of Start on Windows 11
// @version         0.1.6
// @author          slashblade
// @github          https://github.com/slashbade
// @include         explorer.exe
// @architecture    amd64
// @compilerOptions -lole32 -loleaut32 -lruntimeobject -lwinhttp -lcomctl32
// @license         GPL-3.0-or-later
// ==/WindhawkMod==

// ==WindhawkModReadme==
/*
# GlazeWM Workspace Indicator

Switch GlazeWM workspaces from the Windows 11 taskbar. Click a button next
to Start or use keyboard navigation. The underline follows the focused
workspace. Each monitor shows the configured list in order, including empty
workspaces. Long labels can crowd other taskbar items.

Use the horizontal Windows 11 x64 taskbar and GlazeWM 3.x. The first load
may need Microsoft symbols. Windows updates and other mods that move or
hide Start can affect the layout.

The mod reads the workspace list from the local config file. If the list
is unavailable, each monitor shows its active workspaces. Use single-word
workspace names for clicks. Put spaces in `display_name` instead.

While enabled, the mod connects to GlazeWM at `127.0.0.1` on the selected
port (default 6123). It subscribes to changes, requests monitor state and
sends the workspace name when you activate a button. Use a trusted local
GlazeWM port. A disconnect removes the strip and restores hidden buttons.
Changing settings reloads the mod.

Taskbar integration adapted from m417z and ptrkhh.
*/
// ==/WindhawkModReadme==

// ==WindhawkModSettings==
/*
- port: 6123
  $name: GlazeWM IPC port
- refreshMs: 300
  $name: Fallback polling interval (ms)
  $description: Used when GlazeWM event subscriptions are unavailable.
- configPath: ''
  $name: Local GlazeWM config file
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
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>
#undef GetCurrentTime
#include <winrt/Windows.Data.Json.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.UI.Xaml.Automation.h>
#include <winrt/Windows.UI.Xaml.Controls.Primitives.h>
#include <winrt/Windows.UI.Xaml.Controls.h>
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
// The network worker publishes immutable snapshots. UI clicks travel in
// the opposite direction. Never hold this lock across IPC or XAML calls.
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

// Limit the number and size of native controls created from local input.
constexpr size_t kMaxWorkspaces = 128;
constexpr size_t kMaxText = 256;

bool ValidWorkspace(const Workspace& ws) {
    return !ws.name.empty() && ws.name.size() <= kMaxText &&
           ws.label.size() <= kMaxText && ws.id.size() <= kMaxText &&
           ws.name.find(L'\0') == ws.name.npos &&
           ws.label.find(L'\0') == ws.label.npos;
}

int Coordinate(double value) {
    if (!std::isfinite(value) || value < std::numeric_limits<int>::min() ||
        value > std::numeric_limits<int>::max() || std::trunc(value) != value)
        throw std::runtime_error("Invalid monitor coordinate");
    return static_cast<int>(value);
}

std::vector<Monitor> ParseMonitors(std::string_view json) {
    auto root = JsonObject::Parse(winrt::to_hstring(json));
    if (!root.GetNamedBoolean(L"success", false))
        throw std::runtime_error("IPC request failed");
    std::vector<Monitor> monitors;
    for (auto value : root.GetNamedObject(L"data").GetNamedArray(L"monitors")) {
        if (monitors.size() >= 32)
            throw std::runtime_error("Too many monitors");
        auto obj = value.GetObject();
        Monitor monitor;
        monitor.device = obj.GetNamedString(L"deviceName", L"");
        if (monitor.device.size() > kMaxText)
            throw std::runtime_error("Invalid device name");
        monitor.x = Coordinate(obj.GetNamedNumber(L"x"));
        monitor.y = Coordinate(obj.GetNamedNumber(L"y"));
        for (auto child : obj.GetNamedArray(L"children")) {
            auto ws = child.GetObject();
            if (ws.GetNamedString(L"type", L"") != L"workspace")
                continue;
            Workspace w;
            w.id = ws.GetNamedString(L"id");
            w.name = ws.GetNamedString(L"name");
            auto display =
                ws.GetNamedValue(L"displayName", JsonValue::CreateNullValue());
            w.label = display.ValueType() == JsonValueType::String
                          ? std::wstring(display.GetString())
                          : w.name;
            w.focused = ws.GetNamedBoolean(L"hasFocus", false);
            w.displayed = ws.GetNamedBoolean(L"isDisplayed", false);
            if (!ValidWorkspace(w) ||
                monitor.workspaces.size() >= kMaxWorkspaces)
                throw std::runtime_error("Invalid workspace");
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
    if (first == value.npos)
        return {};
    return value.substr(first, value.find_last_not_of(" \t\r") - first + 1);
}

std::wstring WorkspaceScalar(std::string_view value) {
    value = Trim(value);
    if (value.empty() || value.front() == '#')
        return {};
    if (value.front() == '\'' || value.front() == '"') {
        std::string decoded;
        for (size_t i = 1; i < value.size(); ++i) {
            if (value.front() == '"' && value[i] == '\\') {
                ++i;
                continue;
            }
            if (value[i] != value.front()) {
                decoded += value[i];
                continue;
            }
            if (value.front() == '\'' && i + 1 < value.size() &&
                value[i + 1] == '\'') {
                decoded += '\'';
                ++i;
                continue;
            }
            auto rest = Trim(value.substr(i + 1));
            if (!rest.empty() && rest.front() != '#')
                break;
            if (value.front() == '\'')
                return std::wstring(winrt::to_hstring(decoded));
            return std::wstring(
                JsonValue::Parse(winrt::to_hstring(value.substr(0, i + 1)))
                    .GetString());
        }
        throw std::runtime_error("Invalid quoted workspace field");
    }
    value =
        Trim(value.substr(0, std::min(value.find(" #"), value.find("\t#"))));
    if (value == "null" || value == "~")
        return {};
    if (value.find_first_of("|>&*![{") == 0)
        throw std::runtime_error("Unsupported workspace field");
    return std::wstring(winrt::to_hstring(value));
}

std::vector<Workspace> ParseWorkspaceConfig(std::string_view yaml) {
    if (yaml.starts_with("\xEF\xBB\xBF"))
        yaml.remove_prefix(3);
    std::vector<Workspace> result;
    bool inWorkspaces = false;
    size_t listIndent = yaml.npos;
    while (!yaml.empty()) {
        auto end = yaml.find('\n');
        auto raw = yaml.substr(0, end);
        yaml.remove_prefix(end == yaml.npos ? yaml.size() : end + 1);
        auto line = Trim(raw);
        if (line.empty() || line.front() == '#')
            continue;
        auto indent = raw.find_first_not_of(" \t");
        if (!inWorkspaces) {
            if (indent == 0 && line.starts_with("workspaces:")) {
                auto tail = Trim(line.substr(sizeof("workspaces:") - 1));
                if (!tail.empty() && tail.front() != '#')
                    return {};
                inWorkspaces = true;
            }
            continue;
        }
        bool item = line == "-" || line.starts_with("- ");
        if (!indent && !item)
            break;
        if (item && (listIndent == yaml.npos || indent == listIndent)) {
            listIndent = indent;
            if (result.size() >= kMaxWorkspaces)
                return {};
            result.emplace_back();
            line = Trim(line.substr(1));
        } else if (result.empty() || indent <= listIndent)
            return {};
        if (line.starts_with("name:"))
            result.back().name = WorkspaceScalar(line.substr(5));
        else if (line.starts_with("display_name:"))
            result.back().label = WorkspaceScalar(line.substr(13));
    }
    for (auto& ws : result) {
        if (!ValidWorkspace(ws))
            return {};
        if (ws.label.empty())
            ws.label = ws.name;
    }
    return result;
}

std::wstring WorkspaceConfigPath() {
    if (!g_settings.configPath.empty()) {
        const auto& path = g_settings.configPath;
        // Only ordinary drive paths. Avoid UNC shares and device namespaces.
        if (path.size() < 3 || path[1] != L':' ||
            (path[2] != L'\\' && path[2] != L'/'))
            return {};
        auto drive = path.substr(0, 2) + L"\\";
        return GetDriveTypeW(drive.c_str()) == DRIVE_REMOTE ? L"" : path;
    }
    wchar_t path[MAX_PATH];
    DWORD size = ExpandEnvironmentStringsW(
        L"%USERPROFILE%\\.glzr\\glazewm\\config.yaml", path, ARRAYSIZE(path));
    return size && size <= ARRAYSIZE(path) ? path : L"";
}

struct WorkspaceConfig {
    std::wstring path = WorkspaceConfigPath();
    std::vector<Workspace> entries;
    FILETIME modified{};
    ULONGLONG nextCheck = 0;

    void Refresh() {
        if (path.empty())
            return;
        auto now = GetTickCount64();
        if (now < nextCheck)
            return;
        nextCheck = now + 1000;
        WIN32_FILE_ATTRIBUTE_DATA info{};
        if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &info)) {
            entries.clear();
            modified = {};
            return;
        }
        if (CompareFileTime(&modified, &info.ftLastWriteTime) == 0)
            return;
        if (info.nFileSizeHigh || info.nFileSizeLow > 4 * 1024 * 1024) {
            entries.clear();
            modified = {};
            return;
        }
        std::string data(info.nFileSizeLow, '\0');
        winrt::file_handle file{CreateFileW(
            path.c_str(), GENERIC_READ,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
            OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)};
        if (!file || GetFileType(file.get()) != FILE_TYPE_DISK)
            return;
        DWORD bytes = 0;
        BOOL read = ReadFile(file.get(), data.data(), info.nFileSizeLow, &bytes,
                             nullptr);
        if (!read || bytes != data.size())
            return;
        try {
            entries = ParseWorkspaceConfig(data);
        } catch (...) {
            entries.clear();
        }
        modified = info.ftLastWriteTime;
        if (entries.empty())
            Wh_Log(
                L"Could not read the workspace list, showing active workspaces "
                L"only");
    }
};

void ApplyWorkspaceConfig(std::vector<Monitor>& monitors,
                          const std::vector<Workspace>& entries) {
    if (entries.empty())
        return;
    for (auto& monitor : monitors) {
        auto active = std::move(monitor.workspaces);
        monitor.workspaces = entries;
        for (auto& ws : monitor.workspaces) {
            auto match = std::find_if(
                active.begin(), active.end(),
                [&](const auto& item) { return item.name == ws.name; });
            if (match == active.end())
                continue;
            // The name is the click target. Keep the button when a workspace
            // gains or loses a runtime id, including while the pointer is down.
            ws.focused = match->focused;
            ws.displayed = match->displayed;
        }
    }
}

void FocusWorkspace(const std::wstring& name) {
    if (g_unloading)
        return;
    // GlazeWM's IPC parser uses Rust split_whitespace(), even inside quotes.
    constexpr std::wstring_view whitespace =
        L" \t\n\v\f\r\u0085\u00a0\u1680"
        L"\u2000\u2001\u2002\u2003\u2004\u2005\u2006\u2007\u2008\u2009\u200a"
        L"\u2028\u2029\u202f\u205f\u3000";
    if (name.empty() || name.size() > kMaxText ||
        name.find(L'\0') != name.npos ||
        name.find_first_of(whitespace) != std::wstring::npos) {
        Wh_Log(L"Invalid workspace name for GlazeWM IPC");
        return;
    }
    std::lock_guard lock(g_stateMutex);
    if (g_monitors.empty())
        return;
    if (g_commands.size() < 16) {
        g_commands.push_back("command focus --workspace=" +
                             winrt::to_string(name));
        if (g_queryWake)
            SetEvent(g_queryWake);
    }
}

// One outstanding operation per channel. The worker owns all WinHTTP handles.
// Async mode lets it wait for cancellation without closing a synchronous
// handle from another thread. Buffers live until the session drains.
class WebSocket {
    winrt::handle completed{CreateEvent(nullptr, FALSE, FALSE, nullptr)};
    winrt::handle drained{CreateEvent(nullptr, FALSE, FALSE, nullptr)};
    HINTERNET session{}, connection{}, request{}, socket{};
    DWORD status{};
    WINHTTP_WEB_SOCKET_STATUS read{};
    char buffer[8192];
    std::string outgoing;

    static void CALLBACK OnStatus(HINTERNET,
                                  DWORD_PTR context,
                                  DWORD code,
                                  void* info,
                                  DWORD size) noexcept {
        if (!context)
            return;
        auto& self = *reinterpret_cast<WebSocket*>(context);
        if (code == WINHTTP_CALLBACK_STATUS_READ_COMPLETE) {
            if (size != sizeof(self.read))
                code = WINHTTP_CALLBACK_STATUS_REQUEST_ERROR;
            else
                self.read = *static_cast<WINHTTP_WEB_SOCKET_STATUS*>(info);
        }
        self.status = code;
        SetEvent(self.completed.get());
    }

    void Wait(DWORD expected, ULONGLONG deadline) {
        HANDLE events[] = {g_stop, completed.get()};
        auto now = GetTickCount64();
        if ((deadline && now >= deadline) ||
            WaitForMultipleObjects(ARRAYSIZE(events), events, FALSE,
                                   deadline ? static_cast<DWORD>(deadline - now)
                                            : INFINITE) != WAIT_OBJECT_0 + 1 ||
            status != expected) {
            throw std::runtime_error("IPC cancelled, failed or timed out");
        }
    }

   public:
    ~WebSocket() {
        for (auto handle : {socket, request, connection, session}) {
            if (handle)
                WinHttpCloseHandle(handle);
        }
        // Even a cancelled receive can deliver a final callback. Never let
        // the context, buffers or mod DLL go away while it is still running.
        if (session)
            WaitForSingleObject(drained.get(), INFINITE);
    }

    void Connect() {
        auto deadline = GetTickCount64() + 2000;
        HANDLE done = drained.get();
        if (!done || !completed)
            throw std::runtime_error("IPC events");
        auto handle =
            WinHttpOpen(L"GlazeWM Windhawk", WINHTTP_ACCESS_TYPE_NO_PROXY,
                        nullptr, nullptr, WINHTTP_FLAG_ASYNC);
        if (!handle)
            throw std::runtime_error("WinHttpOpen");
        if (!WinHttpSetOption(handle, WINHTTP_OPTION_UNLOAD_NOTIFY_EVENT, &done,
                              sizeof(done))) {
            WinHttpCloseHandle(handle);
            throw std::runtime_error("WinHTTP unload notification");
        }
        session = handle;
        if (WinHttpSetStatusCallback(session, OnStatus,
                                     WINHTTP_CALLBACK_FLAG_ALL_COMPLETIONS,
                                     0) == WINHTTP_INVALID_STATUS_CALLBACK)
            throw std::runtime_error("WinHTTP callback");
        connection = WinHttpConnect(session, L"127.0.0.1", g_settings.port, 0);
        if (!connection)
            throw std::runtime_error("WinHttpConnect");
        request = WinHttpOpenRequest(connection, L"GET", L"/", nullptr, nullptr,
                                     nullptr, 0);
        DWORD disabled = WINHTTP_DISABLE_REDIRECTS |
                         WINHTTP_DISABLE_AUTHENTICATION |
                         WINHTTP_DISABLE_COOKIES;
        auto context = reinterpret_cast<DWORD_PTR>(this);
        if (!request ||
            !WinHttpSetOption(request, WINHTTP_OPTION_DISABLE_FEATURE,
                              &disabled, sizeof(disabled)) ||
            !WinHttpSetOption(request, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET,
                              nullptr, 0) ||
            !WinHttpSendRequest(request, nullptr, 0, nullptr, 0, 0, context))
            throw std::runtime_error("IPC connection");
        Wait(WINHTTP_CALLBACK_STATUS_SENDREQUEST_COMPLETE, deadline);
        if (!WinHttpReceiveResponse(request, nullptr))
            throw std::runtime_error("IPC handshake");
        Wait(WINHTTP_CALLBACK_STATUS_HEADERS_AVAILABLE, deadline);
        socket = WinHttpWebSocketCompleteUpgrade(request, context);
        if (!socket)
            throw std::runtime_error("IPC upgrade");
    }

    // Notifications only wake the query worker. Discard their payloads
    // (including config contents) instead of retaining another full copy.
    void Receive(std::string* response = nullptr, ULONGLONG deadline = 0) {
        size_t total = 0;
        if (response)
            response->clear();
        for (;;) {
            if (WinHttpWebSocketReceive(socket, buffer, sizeof(buffer), nullptr,
                                        nullptr))
                throw std::runtime_error("IPC receive");
            Wait(WINHTTP_CALLBACK_STATUS_READ_COMPLETE, deadline);
            if ((read.eBufferType !=
                     WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE &&
                 read.eBufferType !=
                     WINHTTP_WEB_SOCKET_UTF8_FRAGMENT_BUFFER_TYPE) ||
                read.dwBytesTransferred > sizeof(buffer) ||
                total + read.dwBytesTransferred > 8 * 1024 * 1024)
                throw std::runtime_error("Invalid IPC message");
            total += read.dwBytesTransferred;
            if (response)
                response->append(buffer, read.dwBytesTransferred);
            if (read.eBufferType == WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE)
                return;
        }
    }

    void Exchange(std::string_view command, std::string& response) {
        auto deadline = GetTickCount64() + 2000;
        outgoing = command;
        if (WinHttpWebSocketSend(
                socket, WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE,
                outgoing.data(), static_cast<DWORD>(outgoing.size())))
            throw std::runtime_error("IPC send");
        Wait(WINHTTP_CALLBACK_STATUS_WRITE_COMPLETE, deadline);
        Receive(&response, deadline);
    }
};

// Keep notifications off the request socket so a push can never be
// mistaken for a command reply. Auto-reset events coalesce pending updates.
void EventLoop() {
    while (!g_unloading) {
        try {
            WebSocket events;
            events.Connect();
            std::string message;
            events.Exchange(
                "sub -e focus_changed workspace_activated "
                "workspace_deactivated workspace_updated "
                "monitor_added monitor_removed monitor_updated "
                "user_config_changed",
                message);
            auto reply = JsonObject::Parse(winrt::to_hstring(message));
            if (!reply.GetNamedBoolean(L"success", false) ||
                !reply.GetNamedObject(L"data").HasKey(L"subscriptionId"))
                throw std::runtime_error("Subscription failed");
            g_subscribed = true;
            // Cover changes between the first snapshot and subscription.
            SetEvent(g_queryWake);
            while (!g_unloading) {
                events.Receive();
                SetEvent(g_queryWake);
            }
        } catch (...) {
            // Poll while GlazeWM is unavailable or lacks these events.
        }
        if (g_subscribed.exchange(false))
            SetEvent(g_queryWake);
        if (WaitForSingleObject(g_stop, 2000) != WAIT_TIMEOUT)
            break;
    }
}

void PublishMonitors(std::vector<Monitor> monitors) {
    {
        std::lock_guard lock(g_stateMutex);
        if (monitors.empty())
            g_commands.clear();
        if (g_monitors == monitors)
            return;
        g_monitors = std::move(monitors);
    }
    SetEvent(g_uiWake);
}

// Watch the parent so editor saves that replace config.yaml also wake us.
// On failure, the periodic snapshot still checks the file timestamp.
struct ConfigWatch {
    HANDLE change = INVALID_HANDLE_VALUE;
    ConfigWatch(const ConfigWatch&) = delete;
    ConfigWatch& operator=(const ConfigWatch&) = delete;

    explicit ConfigWatch(const std::wstring& path) {
        auto slash = path.find_last_of(L"\\/");
        if (slash != path.npos) {
            change = FindFirstChangeNotificationW(
                path.substr(0, slash + 1).c_str(), FALSE,
                FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_LAST_WRITE |
                    FILE_NOTIFY_CHANGE_SIZE);
        }
    }
    ~ConfigWatch() {
        if (change != INVALID_HANDLE_VALUE)
            FindCloseChangeNotification(change);
    }

    bool Wait(WorkspaceConfig& config) {
        // Unrelated writes in the same directory must not trigger IPC.
        auto deadline =
            GetTickCount64() + (g_subscribed ? 15000 : g_settings.refresh);
        for (;;) {
            HANDLE wake[] = {g_stop, g_queryWake, change};
            DWORD count = change == INVALID_HANDLE_VALUE ? 2 : 3;
            auto now = GetTickCount64();
            if (now >= deadline)
                return true;
            DWORD timeout = static_cast<DWORD>(deadline - now);
            auto result = WaitForMultipleObjects(count, wake, FALSE, timeout);
            if (result == WAIT_OBJECT_0 || result == WAIT_FAILED)
                return false;
            if (result == WAIT_OBJECT_0 + 2) {
                if (!FindNextChangeNotification(change)) {
                    FindCloseChangeNotification(change);
                    change = INVALID_HANDLE_VALUE;
                }
                config.nextCheck = 0;
                auto before = config.modified;
                config.Refresh();
                if (CompareFileTime(&before, &config.modified) == 0)
                    continue;
            }
            return true;
        }
    }
};

void RunQueries(WorkspaceConfig& config) {
    WebSocket queries;
    queries.Connect();
    ConfigWatch watch(config.path);
    std::string response;
    ULONGLONG nextQuery = 0;
    do {
        // Coalesce bursts of focus and activation events. An isolated event
        // does not wait. Commands arriving during this wait are included.
        std::deque<std::string> commands;
        {
            std::unique_lock lock(g_stateMutex);
            auto now = GetTickCount64();
            if (g_commands.empty() && now < nextQuery) {
                lock.unlock();
                if (WaitForSingleObject(g_stop,
                                        static_cast<DWORD>(nextQuery - now)) !=
                    WAIT_TIMEOUT)
                    return;
                lock.lock();
            }
            nextQuery = GetTickCount64() + 16;
            // The following query also covers events received during the wait.
            ResetEvent(g_queryWake);
            commands.swap(g_commands);
        }
        for (auto& command : commands) {
            queries.Exchange(command, response);
            if (!JsonObject::Parse(winrt::to_hstring(response))
                     .GetNamedBoolean(L"success", false))
                Wh_Log(L"GlazeWM rejected a focus command");
        }
        queries.Exchange("query monitors", response);
        auto monitors = ParseMonitors(response);
        config.Refresh();
        ApplyWorkspaceConfig(monitors, config.entries);
        PublishMonitors(std::move(monitors));
    } while (!g_unloading && watch.Wait(config));
}

void NetworkLoop() {
    WorkspaceConfig config;
    while (!g_unloading) {
        try {
            RunQueries(config);
        } catch (...) {
            // GlazeWM absent or restarting. Never replay clicks on reconnect.
        }
        PublishMonitors({});
        if (WaitForSingleObject(g_stop, 1000) != WAIT_TIMEOUT)
            break;
    }
}

// Taskbar UI thread only from here through the window subclass.

template <typename F>
FrameworkElement EnumChildElements(FrameworkElement element, F callback) {
    for (int i = 0, count = Media::VisualTreeHelper::GetChildrenCount(element);
         i < count; ++i) {
        auto child = Media::VisualTreeHelper::GetChild(element, i)
                         .try_as<FrameworkElement>();
        if (child && callback(child))
            return child;
    }
    return nullptr;
}

FrameworkElement FindChildByName(FrameworkElement parent, PCWSTR name) {
    return EnumChildElements(parent,
                             [=](auto child) { return child.Name() == name; });
}

FrameworkElement FindSelfOrChildByClassName(FrameworkElement content,
                                            PCWSTR className) {
    if (!content)
        return nullptr;
    auto matches = [=](const FrameworkElement& element) {
        return winrt::get_class_name(element) == className;
    };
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
    std::vector<
        std::pair<DependencyProperty, winrt::Windows::Foundation::IInspectable>>
        savedProperties;
    std::vector<std::pair<Controls::Button, winrt::event_token>> handlers;
    std::vector<Workspace> shown;
    struct HiddenButton {
        FrameworkElement element;
        winrt::Windows::Foundation::IInspectable originalVisibility;
    };
    std::vector<HiddenButton> hidden;
    int repeaterChildren = 0;
    winrt::event_token layoutToken{};
    double reserved = 0;
};
// Accessed only on the taskbar UI thread.
// COM releases must run on this thread during normal unload, never from
// process detach after the XAML runtime has shut down.
[[clang::no_destroy]] std::vector<Strip> g_strips;

// On 26H2 a left margin on the repeater shifts the tray visuals without
// moving their hit targets. Keep Start in layout as a zero-width spacer
// and reserve the strip in its trailing margin, just as for visible Start.
void PrepareSpacing(Strip& strip, bool frameIsContent) {
    bool useRepeater = g_settings.hideStart && !frameIsContent;
    strip.marginOwner = useRepeater ? strip.repeater : strip.start;
    auto& owner = strip.marginOwner;
    strip.originalMargin = owner.Margin();
    auto save = [&](DependencyProperty property) {
        strip.savedProperties.emplace_back(property,
                                           owner.ReadLocalValue(property));
    };
    save(FrameworkElement::MarginProperty());
    if (g_settings.hideStart && frameIsContent) {
        save(FrameworkElement::MinWidthProperty());
        save(FrameworkElement::MaxWidthProperty());
        save(UIElement::IsHitTestVisibleProperty());
        auto control = owner.try_as<Controls::Control>();
        if (control)
            save(Controls::Control::IsTabStopProperty());
        owner.MinWidth(0);
        owner.MaxWidth(0);
        owner.IsHitTestVisible(false);
        if (control)
            control.IsTabStop(false);
    }
}

void ReserveSpace(Strip& strip, double reserve) {
    if (strip.reserved == reserve)
        return;
    auto margin = strip.originalMargin;
    if (strip.marginOwner == strip.repeater)
        margin.Left += reserve;
    else
        margin.Right += reserve;
    strip.marginOwner.Margin(margin);
    strip.reserved = reserve;
}

void RestoreSpacing(Strip& strip) {
    for (const auto& [property, value] : strip.savedProperties) {
        if (value == DependencyProperty::UnsetValue())
            strip.marginOwner.ClearValue(property);
        else
            strip.marginOwner.SetValue(property, value);
    }
}

void RestoreVisibility(const Strip::HiddenButton& button) {
    auto property = UIElement::VisibilityProperty();
    if (button.originalVisibility == DependencyProperty::UnsetValue())
        button.element.ClearValue(property);
    else
        button.element.SetValue(property, button.originalVisibility);
}

void CollectAppButtons(FrameworkElement parent,
                       std::vector<FrameworkElement>& buttons) {
    for (int i = 0, count = Media::VisualTreeHelper::GetChildrenCount(parent);
         i < count; ++i) {
        auto child = Media::VisualTreeHelper::GetChild(parent, i)
                         .try_as<FrameworkElement>();
        if (!child)
            continue;
        auto type = winrt::get_class_name(child);
        if (type == L"Taskbar.TaskListButton" ||
            type == L"Taskbar.TaskListLabeledButton")
            buttons.push_back(child);
        else
            CollectAppButtons(child, buttons);
    }
}

void UpdateHiddenButtons(Strip& strip) {
    std::vector<FrameworkElement> targets;
    if (strip.marginOwner == strip.repeater && strip.start)
        targets.push_back(strip.start);
    if (g_settings.hideApps) {
        strip.repeaterChildren =
            Media::VisualTreeHelper::GetChildrenCount(strip.repeater);
        CollectAppButtons(strip.repeater, targets);
    }
    // Explorer can detach or recycle an app button between snapshots.
    std::erase_if(strip.hidden, [&](const auto& saved) {
        if (std::find(targets.begin(), targets.end(), saved.element) !=
            targets.end())
            return false;
        RestoreVisibility(saved);
        return true;
    });
    for (const auto& element : targets) {
        if (element.Visibility() == Visibility::Collapsed)
            continue;
        if (std::none_of(
                strip.hidden.begin(), strip.hidden.end(),
                [&](const auto& saved) { return saved.element == element; }))
            strip.hidden.push_back(
                {element,
                 element.ReadLocalValue(UIElement::VisibilityProperty())});
        element.Visibility(Visibility::Collapsed);
    }
}

void ClearButtons(Strip& strip) {
    for (auto& [button, token] : strip.handlers)
        button.Click(token);
    strip.handlers.clear();
    strip.shown.clear();
    strip.panel.Children().Clear();
}

void RemoveStrip(Strip& strip) noexcept {
    if (strip.layoutToken)
        strip.panel.LayoutUpdated(strip.layoutToken);
    // Revoke delegates before touching a possibly detached XAML tree.
    try {
        ClearButtons(strip);
    } catch (...) {
        Wh_Log(L"Could not clear workspace buttons");
    }
    try {
        uint32_t index;
        if (strip.root.Children().IndexOf(strip.view, index))
            strip.root.Children().RemoveAt(index);
    } catch (...) {
        Wh_Log(L"Could not detach workspace strip");
    }
    try {
        RestoreSpacing(strip);
    } catch (...) {
        Wh_Log(L"Could not restore taskbar spacing");
    }
    for (const auto& button : strip.hidden) {
        try {
            RestoreVisibility(button);
        } catch (...) {
            Wh_Log(L"Could not restore taskbar button");
        }
    }
}

// Keep the same controls while focus/display state changes. Replacing a pressed
// button during polling loses its pointer capture, so release never fires
// Click.
bool SameWorkspaceButtons(const std::vector<Workspace>& before,
                          const std::vector<Workspace>& after) {
    return before.size() == after.size() &&
           std::equal(before.begin(), before.end(), after.begin(),
                      [](const auto& a, const auto& b) {
                          return a.id == b.id && a.name == b.name;
                      });
}

void UpdateButton(const Controls::Button& button, const Workspace& workspace) {
    auto grid = button.Content().as<Controls::Grid>();
    grid.FindName(L"Label").as<Controls::TextBlock>().Text(
        g_settings.names ? workspace.name : workspace.label);
    grid.FindName(L"ActiveLine")
        .as<Controls::Border>()
        .Visibility(workspace.focused ? Visibility::Visible
                                      : Visibility::Collapsed);
    std::wstring accessible =
        L"GlazeWM " + workspace.name + L": " + workspace.label;
    if (workspace.focused)
        accessible += L" (focused)";
    else if (workspace.displayed)
        accessible += L" (displayed)";
    Automation::AutomationProperties::SetName(button, accessible);
    Controls::ToolTipService::SetToolTip(button, winrt::box_value(accessible));
}

Controls::Button MakeButton(const Workspace& workspace) {
    // Match the 24-DIP tray icon pitch for numbers. Longer labels expand
    // the cell symmetrically. Keep text centered and anchor the underline
    // 3 DIPs above the bottom edge, like the compact taskbar app indicator.
    auto button =
        Markup::XamlReader::Load(
            LR"(<Button xmlns="http://schemas.microsoft.com/winfx/2006/xaml/presentation"
        xmlns:x="http://schemas.microsoft.com/winfx/2006/xaml"
        Padding="0" MinWidth="24" MinHeight="0" Margin="0" CornerRadius="5" BorderThickness="0"
        Background="Transparent" FontFamily="Segoe UI Variable Text, Segoe UI" FontSize="12"
        Foreground="{ThemeResource SystemControlForegroundBaseHighBrush}" VerticalAlignment="Center"
        HorizontalContentAlignment="Stretch" VerticalContentAlignment="Stretch">
        <Grid MinWidth="24">
        <TextBlock x:Name="Label" Margin="6,0" VerticalAlignment="Center" TextAlignment="Center"/>
        <Border x:Name="ActiveLine" Height="2" Width="10" CornerRadius="1"
                HorizontalAlignment="Center" VerticalAlignment="Bottom" Margin="0,0,0,3"
                Background="{ThemeResource SystemControlHighlightAccentBrush}"/>
        </Grid></Button>)")
            .as<Controls::Button>();
    button.Height(g_settings.height);
    UpdateButton(button, workspace);
    return button;
}

double MeasureStrip(const Controls::StackPanel& panel) {
    panel.Measure({std::numeric_limits<float>::infinity(),
                   static_cast<float>(g_settings.height)});
    return panel.DesiredSize().Width;
}

std::vector<Workspace> WorkspacesForTaskbar(HWND hwnd) {
    MONITORINFOEXW info{};
    info.cbSize = sizeof(info);
    if (!GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST),
                         &info))
        return {};
    std::lock_guard lock(g_stateMutex);
    for (const auto& monitor : g_monitors) {
        if (_wcsicmp(monitor.device.c_str(), info.szDevice) == 0)
            return monitor.workspaces;
    }
    for (const auto& monitor : g_monitors) {
        if (monitor.x == info.rcMonitor.left && monitor.y == info.rcMonitor.top)
            return monitor.workspaces;
    }
    return {};
}

void SyncButtons(Strip& strip, const std::vector<Workspace>& workspaces) {
    if (strip.shown == workspaces)
        return;
    if (SameWorkspaceButtons(strip.shown, workspaces)) {
        for (size_t i = 0; i < workspaces.size(); ++i) {
            if (strip.shown[i] != workspaces[i])
                UpdateButton(strip.handlers[i].first, workspaces[i]);
        }
    } else {
        ClearButtons(strip);
        strip.handlers.reserve(workspaces.size());
        for (const auto& workspace : workspaces) {
            auto button = MakeButton(workspace);
            auto token = button.Click([name = workspace.name](auto&&, auto&&) {
                FocusWorkspace(name);
            });
            strip.handlers.emplace_back(button, token);
            strip.panel.Children().Append(button);
        }
    }
    strip.shown = workspaces;
}

void SizeStrip(Strip& strip) {
    auto width = MeasureStrip(strip.panel);
    auto reserve = width + 8;
    ReserveSpace(strip, reserve);
    if (strip.view.Width() != width)
        strip.view.Width(width);
}

Thickness StripPlacement(const Strip& strip) {
    auto position =
        strip.marginOwner.TransformToVisual(strip.root).TransformPoint({0, 0});
    double left = strip.marginOwner == strip.repeater
                      ? position.X - strip.reserved + 4
                      : position.X + strip.start.ActualWidth() + 4;
    double centerY = g_settings.hideStart
                         ? strip.root.ActualHeight() / 2
                         : position.Y + strip.start.ActualHeight() / 2;
    return {std::max(0.0, left),
            std::max(0.0, centerY - g_settings.height / 2.0), 0, 0};
}

void DetachStrip(HWND hwnd) {
    std::erase_if(g_strips, [hwnd](Strip& strip) {
        if (strip.hwnd != hwnd)
            return false;
        RemoveStrip(strip);
        return true;
    });
}

bool ApplyStyle(XamlRoot xamlRoot,
                HWND hwnd,
                const std::vector<Workspace>& workspaces) {
    auto content = xamlRoot.Content().try_as<FrameworkElement>();
    // The new 26H2 taskbar uses TaskbarFrame itself as Content. Older
    // layouts put it directly inside a container. Check each taskbar
    // separately.
    auto frame = FindSelfOrChildByClassName(content, L"Taskbar.TaskbarFrame");
    if (!frame) {
        static thread_local bool reported = false;
        if (content && !reported) {
            Wh_Log(L"TaskbarFrame not found in XAML content (%s)",
                   winrt::get_class_name(content).c_str());
            reported = true;
        }
        return false;
    }
    auto rootElement = FindChildByName(frame, L"RootGrid");
    auto root = rootElement ? rootElement.try_as<Controls::Grid>() : nullptr;
    if (!root)
        return false;
    auto repeater = FindChildByName(root, L"TaskbarFrameRepeater");
    if (!repeater)
        return false;
    auto start = EnumChildElements(repeater, [](auto child) {
        return Automation::AutomationProperties::GetAutomationId(child) ==
               L"StartButton";
    });
    if (!start && (!g_settings.hideStart || frame == content))
        return false;
    if (root.ActualHeight() > root.ActualWidth() ||
        (!g_settings.hideStart && start.Visibility() != Visibility::Visible))
        return false;
    auto it = std::find_if(g_strips.begin(), g_strips.end(),
                           [&](auto& s) { return s.hwnd == hwnd; });
    if (it != g_strips.end() &&
        (it->start != start || it->root != root || it->repeater != repeater)) {
        RemoveStrip(*it);
        g_strips.erase(it);
        it = g_strips.end();
    }
    if (it == g_strips.end()) {
        Wh_Log(L"Taskbar %p: TaskbarFrame is %s", hwnd,
               frame == content ? L"XamlRoot.Content"
                                : L"a child of XamlRoot.Content");
        Strip s;
        s.hwnd = hwnd;
        s.start = start;
        s.root = root;
        s.repeater = repeater;
        s.panel = Controls::StackPanel();
        s.panel.Orientation(Controls::Orientation::Horizontal);
        s.view = Controls::Border();
        s.view.Child(s.panel);
        s.view.HorizontalAlignment(HorizontalAlignment::Left);
        s.view.VerticalAlignment(VerticalAlignment::Top);
        Controls::Grid::SetColumnSpan(
            s.view, std::max(1u, root.ColumnDefinitions().Size()));
        Controls::Grid::SetRowSpan(s.view,
                                   std::max(1u, root.RowDefinitions().Size()));
        Controls::Canvas::SetZIndex(s.view, 100);
        s.view.Height(g_settings.height);
        g_strips.push_back(std::move(s));
        it = std::prev(g_strips.end());
        PrepareSpacing(*it, frame == content);
        root.Children().Append(it->view);
        // Centered taskbars move Start as apps open and close. Reposition
        // on the next message, outside the XAML layout callback.
        it->layoutToken = it->panel.LayoutUpdated([hwnd](auto&&, auto&&) {
            if (g_unloading)
                return;
            auto match = std::find_if(
                g_strips.begin(), g_strips.end(),
                [hwnd](const auto& item) { return item.hwnd == hwnd; });
            if (match != g_strips.end()) {
                try {
                    bool appsChanged =
                        g_settings.hideApps &&
                        match->repeaterChildren !=
                            Media::VisualTreeHelper::GetChildrenCount(
                                match->repeater);
                    if (appsChanged ||
                        match->view.Margin() != StripPlacement(*match))
                        SetEvent(g_uiWake);
                } catch (...) {
                    Wh_Log(L"Taskbar alignment failed");
                }
            }
        });
    }
    auto& s = *it;
    if (s.marginOwner == repeater || g_settings.hideApps)
        UpdateHiddenButtons(s);
    SyncButtons(s, workspaces);
    SizeStrip(s);
    auto placement = StripPlacement(s);
    if (s.view.Margin() != placement)
        s.view.Margin(placement);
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
    if (!taskbarHostSharedPtr[1])
        return nullptr;
    std::unique_ptr<void, std__Ref_count_base__Decref_t> release(
        taskbarHostSharedPtr[1], std__Ref_count_base__Decref_Original);
    if (!taskbarHostSharedPtr[0])
        return nullptr;

    size_t offset;
    const BYTE* b = static_cast<const BYTE*>(TaskbarHost_FrameHeight_Original);
    // x64: sub rsp, imm8 followed by add rcx, offset.
    if (b[0] == 0x48 && b[1] == 0x83 && b[2] == 0xEC && b[4] == 0x48 &&
        b[5] == 0x83 && b[6] == 0xC1 && b[7] >= sizeof(void*) && b[7] <= 0x7F &&
        b[7] % sizeof(void*) == 0)
        offset = b[7];
    else {
        Wh_Log(
            L"Unsupported TaskbarHost::FrameHeight; refusing to guess an "
            L"offset");
        return nullptr;
    }

    auto* host = static_cast<BYTE*>(taskbarHostSharedPtr[0]);
    auto* unk = *reinterpret_cast<::IUnknown**>(host + offset);
    FrameworkElement fe = nullptr;
    if (unk)
        unk->QueryInterface(winrt::guid_of<FrameworkElement>(),
                            winrt::put_abi(fe));

    return fe ? fe.XamlRoot() : nullptr;
}

XamlRoot GetTaskbarXamlRoot(HWND hWnd, bool isSecondary) {
    HWND hTaskSwWnd =
        isSecondary ? (HWND)FindWindowEx(hWnd, nullptr, L"WorkerW", nullptr)
                    : (HWND)GetProp(hWnd, L"TaskbandHWND");
    if (!hTaskSwWnd ||
        GetWindowThreadProcessId(hTaskSwWnd, nullptr) != GetCurrentThreadId())
        return nullptr;

    void* vftable = isSecondary ? CSecondaryTaskBand_ITaskListWndSite_vftable
                                : CTaskBand_ITaskListWndSite_vftable;
    void* p = (void*)GetWindowLongPtr(hTaskSwWnd, 0);
    if (!p)
        return nullptr;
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
        DWORD pid = 0;
        GetWindowThreadProcessId(hWnd, &pid);
        if (pid == GetCurrentProcessId())
            return hWnd;
    }
    return nullptr;
}

void ApplySettingsFromTaskbarThread() {
    for (auto it = g_strips.begin(); it != g_strips.end();) {
        if (!IsWindow(it->hwnd)) {
            RemoveStrip(*it);
            it = g_strips.erase(it);
        } else
            ++it;
    }
    EnumThreadWindows(
        GetCurrentThreadId(),
        [](HWND hWnd, LPARAM) -> BOOL {
            WCHAR cls[32];
            if (GetClassName(hWnd, cls, ARRAYSIZE(cls)) == 0)
                return TRUE;

            bool secondary = _wcsicmp(cls, L"Shell_SecondaryTrayWnd") == 0;
            if (!secondary && _wcsicmp(cls, L"Shell_TrayWnd") != 0)
                return TRUE;
            try {
                auto workspaces = WorkspacesForTaskbar(hWnd);
                if (!workspaces.empty()) {
                    auto root = GetTaskbarXamlRoot(hWnd, secondary);
                    if (root && ApplyStyle(root, hWnd, workspaces))
                        return TRUE;
                }
            } catch (...) {
                Wh_Log(L"Taskbar layout update failed");
            }
            // Leave a usable taskbar on disconnect or unsupported layouts.
            DetachStrip(hWnd);
            return TRUE;
        },
        0);
}

// Post updates to Explorer's UI thread. The subclass is installed once per
// primary taskbar and removed synchronously before the module is unloaded.
UINT g_updateMessage;
std::atomic<HWND> g_taskbar;
std::atomic<bool> g_updatePending;

void ClearStrips() {
    for (auto& strip : g_strips)
        RemoveStrip(strip);
    std::vector<Strip>().swap(g_strips);
}

LRESULT CALLBACK
TaskbarProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam, DWORD_PTR) {
    if (msg == g_updateMessage) {
        g_updatePending = false;
        if (g_unloading)
            ClearStrips();
        else
            ApplySettingsFromTaskbarThread();
        return 0;
    }
    if (msg == WM_NCDESTROY) {
        ClearStrips();
        g_taskbar = nullptr;
        g_updatePending = false;
        SetEvent(g_uiWake);
    } else if (msg == WM_DISPLAYCHANGE || msg == WM_DPICHANGED ||
               msg == WM_SETTINGCHANGE || msg == WM_SIZE) {
        SetEvent(g_uiWake);
    }
    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

HMODULE g_taskbarModule;

bool HookTaskbarDllSymbols() {
    g_taskbarModule =
        LoadLibraryEx(L"taskbar.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!g_taskbarModule)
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
    return WindhawkUtils::HookSymbols(g_taskbarModule, taskbarDllHooks,
                                      ARRAYSIZE(taskbarDllHooks));
}

void RefreshLoop() {
    HANDLE wake[] = {g_stop, g_uiWake};
    while (!g_unloading) {
        bool connected;
        {
            std::lock_guard lock(g_stateMutex);
            connected = !g_monitors.empty();
        }
        if (connected && !g_taskbar) {
            if (auto hwnd = FindCurrentProcessTaskbarWnd()) {
                g_updatePending = false;
                g_taskbar = hwnd;
                if (!WindhawkUtils::SetWindowSubclassFromAnyThread(
                        hwnd, TaskbarProc, 0))
                    g_taskbar = nullptr;
            }
        }
        HWND hwnd = g_taskbar;
        if (hwnd && !g_updatePending.exchange(true) &&
            !PostMessage(hwnd, g_updateMessage, 0, 0))
            g_updatePending = false;
        // Explorer can recycle XAML children without sending a window message.
        // Recheck occasionally even when the child count is unchanged.
        DWORD timeout = INFINITE;
        if (connected)
            timeout = hwnd ? 3000 : 1000;
        DWORD result =
            WaitForMultipleObjects(ARRAYSIZE(wake), wake, FALSE, timeout);
        if (result == WAIT_OBJECT_0 || result == WAIT_FAILED)
            break;
    }
}

void CloseWorkerEvents() {
    for (auto event : {&g_stop, &g_queryWake, &g_uiWake}) {
        if (*event)
            CloseHandle(*event);
        *event = nullptr;
    }
}

bool CreateWorkerEvents() {
    g_stop = CreateEvent(nullptr, TRUE, FALSE, nullptr);
    g_queryWake = CreateEvent(nullptr, FALSE, FALSE, nullptr);
    g_uiWake = CreateEvent(nullptr, FALSE, FALSE, nullptr);
    if (g_stop && g_queryWake && g_uiWake)
        return true;
    CloseWorkerEvents();
    return false;
}

BOOL Wh_ModInit() {
    // At sign-in the shell window might not exist yet.
    DWORD shellPid = 0;
    if (GetWindowThreadProcessId(GetShellWindow(), &shellPid) &&
        shellPid != GetCurrentProcessId())
        return FALSE;
    g_updateMessage = RegisterWindowMessage(L"Windhawk_Update_" WH_MOD_ID);
    if (!g_updateMessage)
        return FALSE;
    g_settings.hideStart = Wh_GetIntSetting(L"hideStartButton");
    g_settings.hideApps = Wh_GetIntSetting(L"hideTaskbarApps");
    g_settings.port = std::clamp(Wh_GetIntSetting(L"port"), 1, 65535);
    g_settings.refresh = std::clamp(Wh_GetIntSetting(L"refreshMs"), 100, 5000);
    g_settings.height = std::clamp(Wh_GetIntSetting(L"buttonHeight"), 24, 48);
    auto mode = WindhawkUtils::StringSetting::make(L"labelMode");
    g_settings.names =
        !mode.get() || std::wstring_view(mode.get()) != L"displayName";
    auto path = WindhawkUtils::StringSetting::make(L"configPath");
    if (path.get())
        g_settings.configPath = path.get();
    if (HookTaskbarDllSymbols() && CreateWorkerEvents())
        return TRUE;
    if (g_taskbarModule)
        FreeLibrary(g_taskbarModule);
    g_taskbarModule = nullptr;
    return FALSE;
}

template <void (*Loop)()>
DWORD WINAPI RunWorker(void*) noexcept {
    try {
        winrt::init_apartment();
        struct Apartment {
            ~Apartment() { winrt::uninit_apartment(); }
        } apartment;
        Loop();
        return 0;
    } catch (...) {
        Wh_Log(L"Background thread failed");
        return 1;
    }
}

void StopWorkers() {
    g_unloading = true;
    if (g_stop)
        SetEvent(g_stop);
    for (auto worker : {&g_network, &g_events, &g_refresh}) {
        if (!*worker)
            continue;
        WaitForSingleObject(*worker, INFINITE);
        CloseHandle(*worker);
        *worker = nullptr;
    }
}

void Wh_ModAfterInit() {
    g_network =
        CreateThread(nullptr, 0, RunWorker<NetworkLoop>, nullptr, 0, nullptr);
    if (g_network)
        g_refresh = CreateThread(nullptr, 0, RunWorker<RefreshLoop>, nullptr, 0,
                                 nullptr);
    if (!g_refresh) {
        StopWorkers();
        Wh_Log(L"Could not start background threads");
        return;
    }
    g_events =
        CreateThread(nullptr, 0, RunWorker<EventLoop>, nullptr, 0, nullptr);
    if (!g_events)
        Wh_Log(L"Could not start event listener, using polling");
}

void Wh_ModSettingsChanged(BOOL* reload) {
    *reload = TRUE;
}

void Wh_ModBeforeUninit() {
    StopWorkers();
    if (HWND taskbar = g_taskbar) {
        SendMessage(taskbar, g_updateMessage, 0, 0);
        WindhawkUtils::RemoveWindowSubclassFromAnyThread(taskbar, TaskbarProc);
    }
}

void Wh_ModUninit() {
    CloseWorkerEvents();
    if (g_taskbarModule)
        FreeLibrary(g_taskbarModule);
}
