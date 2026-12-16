#include "../glazewm-workspace-indicator.wh.cpp"
#include <winrt/Windows.UI.Xaml.Hosting.h>
#include <psapi.h>
#include <chrono>
#include <iostream>
#include <stdexcept>

void Check(bool ok, const char* message) { if (!ok) throw std::runtime_error(message); }
void TestWorkspaceConfig() {
    auto entries = ParseWorkspaceConfig(
        "\xEF\xBB\xBFgeneral:\r\n  name: ignore\r\nworkspaces: # ordered\r\n"
        "  - name: '1'\r\n    display_name: \"聊天 #1\" # comment\r\n"
        "  - display_name: 'it''s music'\n    name: '8'\n"
        "  # An inactive workspace comes before an active one.\n"
        "  - name: 6 # empty\n  - name: dev\n    bind_to_monitor: 1\n"
        "window_rules:\n  - name: ignored\n");
    Check(entries.size() == 4 && entries[0].label == L"聊天 #1" && entries[1].label == L"it's music" &&
          entries[2].name == L"6" && entries[2].label == L"6", "workspace config labels and order");
    std::vector<Monitor> monitors = {
        {L"A", 0, 0, {{L"id-1", L"dev", L"dev", true, true}}},
        {L"B", 1920, 0, {{L"id-2", L"1", L"chat", false, true}}}
    };
    auto snapshot = monitors;
    ApplyWorkspaceConfig(snapshot, entries);
    auto& first = snapshot[0].workspaces;
    auto& second = snapshot[1].workspaces;
    Check(first.size() == 4 && first[3].focused && first[3].displayed && !first[0].displayed &&
          second[0].displayed && !second[3].displayed && SameWorkspaceButtons(first, second),
          "all configured buttons with per-monitor runtime state");
    g_monitors = snapshot;
    FocusWorkspace(first[2].name);
    Check(g_commands == std::deque<std::string>{"command focus --workspace=6"}, "focus inactive workspace");
    g_commands.clear();
    monitors[0].workspaces = {{L"new-id", L"6", L"6", true, true}};
    ApplyWorkspaceConfig(monitors, entries);
    Check(SameWorkspaceButtons(first, monitors[0].workspaces) && monitors[0].workspaces[2].focused,
          "activation preserves button identity");
    auto updated = ParseWorkspaceConfig("workspaces:\n- name: dev\n- name: '9'\n");
    ApplyWorkspaceConfig(monitors, updated);
    Check(monitors[0].workspaces == updated, "reflect workspace additions, removals and order");
    ApplyWorkspaceConfig(monitors, ParseWorkspaceConfig("workspaces:\n  - display_name: incomplete\n"));
    Check(monitors[0].workspaces == updated, "invalid config leaves IPC snapshot intact");
}

void TestConfigReload() {
    wchar_t directory[MAX_PATH], path[MAX_PATH];
    auto length = GetTempPathW(ARRAYSIZE(directory), directory);
    Check(length && length < ARRAYSIZE(directory) && GetTempFileNameW(directory, L"gwm", 0, path),
          "create temporary workspace config");
    struct Cleanup {
        PCWSTR path;
        ~Cleanup() { DeleteFileW(path); }
    } cleanup{path};
    WorkspaceConfig config;
    config.path = path;
    auto rewrite = [&](std::string_view contents, DWORD stamp) {
        auto file = CreateFileW(path, GENERIC_WRITE, 0, nullptr, TRUNCATE_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        Check(file != INVALID_HANDLE_VALUE, "open temporary workspace config");
        DWORD bytes = 0;
        FILETIME modified{stamp, 31000000};
        bool ok = WriteFile(file, contents.data(), static_cast<DWORD>(contents.size()), &bytes, nullptr) &&
                  bytes == contents.size() && SetFileTime(file, nullptr, nullptr, &modified);
        CloseHandle(file);
        Check(ok, "write temporary workspace config");
        config.nextCheck = 0;
        config.Refresh();
    };
    rewrite("workspaces:\n  - name: '1'\n", 10000000);
    Check(config.entries.size() == 1, "first read");
    rewrite("workspaces:\n  - name: '1'\n  - name: '9'\n", 40000000);
    Check(config.entries.size() == 2 && config.entries.back().name == L"9", "automatic addition");
    Check(CreateWorkerEvents(), "config notification events");
    ConfigWatch watch(path);
    Check(watch.change != INVALID_HANDLE_VALUE, "start config watch");
    rewrite("workspaces:\n  - name: '9'\n", 70000000);
    Check(WaitForSingleObject(watch.change, 1000) == WAIT_OBJECT_0, "file change notification");
    config.modified = {};
    config.entries.clear();
    g_settings.refresh = 2000;
    bool refreshed = watch.Wait(config);
    Check(refreshed, "watch handles file change");
    g_settings.refresh = 300;
    CloseWorkerEvents();
    Check(config.entries.size() == 1 && config.entries.front().name == L"9", "automatic removal");
}


void TestInputLimits() {
    std::string yaml = "workspaces:\n";
    for (size_t i = 0; i < kMaxWorkspaces; ++i) yaml += "- name: " + std::to_string(i) + "\n";
    Check(ParseWorkspaceConfig(yaml).size() == kMaxWorkspaces, "allow bounded workspace list");
    Check(ParseWorkspaceConfig(yaml + "- name: extra\n").empty(), "reject excessive control count");
    Check(ParseWorkspaceConfig("workspaces:\n- name: " + std::string(kMaxText + 1, 'x')).empty(),
          "reject oversized workspace name");
    g_settings.configPath = LR"(\\example.invalid\share\config.yaml)";
    Check(WorkspaceConfigPath().empty(), "reject UNC config path");
    g_settings.configPath.clear();
    for (double value : {1.5, 1e100, -1e100, std::numeric_limits<double>::quiet_NaN()}) {
        bool rejected = false;
        try { Coordinate(value); } catch (const std::runtime_error&) { rejected = true; }
        Check(rejected, "invalid monitor coordinate");
    }
    g_monitors.clear();
    FocusWorkspace(L"1");
    Check(g_commands.empty(), "ignore clicks on stale UI");
}

void TestStripCleanup() {
    auto hwnd = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE,
                                nullptr, GetModuleHandle(nullptr), nullptr);
    Check(hwnd && CreateWorkerEvents(), "create mock taskbar window");
    g_updateMessage = RegisterWindowMessageW(L"GlazeWM_Indicator_Test");
    g_taskbar = hwnd;
    Check(WindhawkUtils::SetWindowSubclassFromAnyThread(hwnd, TaskbarProc, 0), "install subclass");
    Controls::Grid root;
    Controls::Button start;
    start.MinWidth(32);
    auto& strip = g_strips.emplace_back();
    strip.hwnd = hwnd;
    strip.root = root;
    strip.start = start;
    strip.view = Controls::Border();
    strip.panel = Controls::StackPanel();
    strip.view.Child(strip.panel);
    root.Children().Append(strip.view);
    g_settings.hideStart = true;
    PrepareSpacing(strip, true);
    ReserveSpace(strip, 100);
    SyncButtons(strip, {{L"id", L"1", L"one"}});
    auto button = strip.handlers.front().first;
    SyncButtons(strip, {{L"id", L"1", L"one", true, true}});
    Check(strip.handlers.front().first == button, "focus preserves native control");
    DetachStrip(hwnd);
    Check(root.Children().Size() == 0 && start.MinWidth() == 32 && start.IsHitTestVisible() &&
          start.Margin() == Thickness{} && g_strips.empty(), "disconnect restores taskbar");
    SendMessageW(hwnd, WM_DISPLAYCHANGE, 0, 0);
    Check(WaitForSingleObject(g_uiWake, 0) == WAIT_OBJECT_0, "display change wakes UI");
    DestroyWindow(hwnd);
    Check(!g_taskbar, "release destroyed taskbar");
    CloseWorkerEvents();
}

void ProfileXaml() {
    using Clock = std::chrono::steady_clock;
    Strip strip{};
    strip.panel = Controls::StackPanel();
    strip.panel.Orientation(Controls::Orientation::Horizontal);
    std::vector<Workspace> items;
    for (int i = 1; i <= 9; ++i)
        items.push_back({L"", std::to_wstring(i), std::to_wstring(i)});
    auto render = [&] {
        SyncButtons(strip, items);
        strip.panel.Arrange({0, 0, static_cast<float>(MeasureStrip(strip.panel)), 32});
    };
    auto start = Clock::now();
    render();
    auto initial = Clock::now();
    for (int i = 0; i < 1000; ++i) {
        items[(i + 8) % 9].focused = false;
        items[i % 9].focused = true;
        render();
    }
    auto end = Clock::now();
    std::cout << "Detached XAML, nine buttons, creation_ms="
              << std::chrono::duration<double, std::milli>(initial - start).count()
              << " mean_focus_update_us="
              << std::chrono::duration<double, std::micro>(end - initial).count() / 1000 << '\n';
    ClearButtons(strip);
}

void TestStripWidth() {
    Controls::StackPanel panel;
    panel.Orientation(Controls::Orientation::Horizontal);
    for (int i = 1; i <= 9; ++i)
        panel.Children().Append(MakeButton({L"", std::to_wstring(i), L""}));
    Check(MeasureStrip(panel) == 9 * 24, "match tray icon spacing for single digits");
    auto first = panel.Children().GetAt(0).as<Controls::Button>();
    UpdateButton(first, {L"", L"1", L"", true, true});
    Check(MeasureStrip(panel) == 9 * 24, "selection does not move labels");
    panel.Arrange({0, 0, 9 * 24, 32});
    auto grid = first.Content().as<Controls::Grid>();
    auto line = grid.FindName(L"ActiveLine").as<Controls::Border>();
    Check(first.ActualWidth() == 24 && first.ActualHeight() == 32, "full-height hit area");
    Check(grid.Children().Size() == 2 && line.Visibility() == Visibility::Visible, "only label and focus underline");
    Check(line.ActualWidth() == 10 && line.ActualHeight() == 2, "compact accent underline");
    auto bottom = line.TransformToVisual(first).TransformPoint({0, 0}).Y + line.ActualHeight();
    Check(std::abs(first.ActualHeight() - bottom - 3) < 0.5, "match the native app underline inset");
    UpdateButton(first, {L"", L"1", L"", false, true});
    Check(line.Visibility() == Visibility::Collapsed, "only the focused workspace is underlined");
    auto label = MakeButton({L"", L"music", L""});
    panel.Children().Append(label);
    auto width = MeasureStrip(panel);
    Check(width > 10 * 24, "short names expand to fit");
    for (int i = 0; i < 4; ++i) panel.Children().Append(MakeButton({L"", L"9", L""}));
    Check(MeasureStrip(panel) == width + 4 * 24, "show all buttons past the old width limit");
    panel.Children().RemoveAtEnd();
    Check(MeasureStrip(panel) == width + 3 * 24, "recompute full width on removal");
}

void TestFrameLookup() {
    // Use a real XAML tree with a Border standing in for Explorer's private TaskbarFrame.
    constexpr auto frameClass = L"Windows.UI.Xaml.Controls.Border";
    Controls::Grid container;
    Controls::Border frame;
    container.Children().Append(frame);
    Check(FindSelfOrChildByClassName(frame, frameClass) == frame, "26H2 frame as content");
    Check(FindSelfOrChildByClassName(container, frameClass) == frame, "legacy frame inside content");
    Check(!FindSelfOrChildByClassName(container, L"Taskbar.TaskbarFrame"), "unrelated content");
    Check(!FindSelfOrChildByClassName(nullptr, frameClass), "missing content");
}
void TestTaskbarSpacing() {
    Controls::StackPanel repeater;
    repeater.Orientation(Controls::Orientation::Horizontal);
    Controls::Button start;
    start.Width(40);
    start.MinWidth(32);
    start.IsTabStop(true);
    Controls::Border app;
    app.Width(30);
    repeater.Children().Append(start);
    repeater.Children().Append(app);
    auto layout = [&] {
        repeater.Measure({1600, 32});
        repeater.Arrange({0, 0, 1600, 32});
        return app.TransformToVisual(repeater).TransformPoint({0, 0}).X;
    };
    Check(layout() == 40, "initial app position");
    Strip strip{};
    strip.repeater = repeater;
    strip.start = start;
    g_settings.hideStart = true;
    PrepareSpacing(strip, true);
    for (double space : {288., 120., 0., 288.}) {
        ReserveSpace(strip, space);
        Check(layout() == space && start.ActualWidth() == 0, "only reserve the workspace strip");
        Check(repeater.Margin() == Thickness{}, "26H2 tray container must not move");
        Check(!start.IsHitTestVisible() && !start.IsTabStop(), "hidden Start must not take input");
    }
    RestoreSpacing(strip);
    Check(layout() == 40 && start.MinWidth() == 32 && start.IsHitTestVisible() && start.IsTabStop(),
          "restore Start on unload");
    Check(start.ReadLocalValue(FrameworkElement::MaxWidthProperty()) == DependencyProperty::UnsetValue(),
          "restore unset maximum width");
    Strip legacy{};
    legacy.repeater = repeater;
    legacy.start = start;
    PrepareSpacing(legacy, false);
    UpdateHiddenButtons(legacy);
    ReserveSpace(legacy, 120);
    Check(start.Visibility() == Visibility::Collapsed && repeater.Margin().Left == 120,
          "legacy hidden Start spacing");
    RestoreSpacing(legacy);
    for (const auto& hidden : legacy.hidden) RestoreVisibility(hidden);
    Check(layout() == 40 && repeater.Margin() == Thickness{}, "restore legacy layout");

    g_settings.hideStart = false;
    start.Margin({0, 0, 4, 0});
    Strip visible{};
    visible.repeater = repeater;
    visible.start = start;
    PrepareSpacing(visible, true);
    ReserveSpace(visible, 120);
    Check(layout() == 164 && start.IsHitTestVisible() && repeater.Margin() == Thickness{},
          "visible Start keeps original spacing and input");
    RestoreSpacing(visible);
    Check(layout() == 44, "restore explicit Start margin");
}
void StartWorkersForTest() {
    Check(CreateWorkerEvents(), "create worker events");
    Wh_ModAfterInit();
    Check(g_network && g_refresh && g_events, "start all workers");
}
void UnloadForTest() {
    Wh_ModBeforeUninit();
    Wh_ModUninit();
    Check(!g_network && !g_refresh && !g_events && !g_stop && !g_queryWake && !g_uiWake,
          "release worker and event handles");
}
void TestEventWake(int port, bool fallback) {
    g_settings.port = port;
    g_settings.configPath = L"missing-test-config.yaml";
    g_settings.refresh = fallback ? 150 : 5000;
    // Consume UI notifications here instead of invoking the Explorer bridge.
    Check(CreateWorkerEvents(), "create worker events");
    g_network = CreateThread(nullptr, 0, RunWorker<NetworkLoop>, nullptr, 0, nullptr);
    g_events = CreateThread(nullptr, 0, RunWorker<EventLoop>, nullptr, 0, nullptr);
    auto waitForFocus = [](PCWSTR name, DWORD timeout) {
        if (WaitForSingleObject(g_uiWake, timeout) != WAIT_OBJECT_0) return false;
        std::lock_guard lock(g_stateMutex);
        return !g_monitors.empty() && !g_monitors.front().workspaces.empty() &&
               g_monitors.front().workspaces.front().name == name && g_monitors.front().workspaces.front().focused;
    };
    bool initial = waitForFocus(L"1", 2000);
    bool refreshed = waitForFocus(L"2", 750) && g_subscribed.load() == !fallback;
    auto start = std::chrono::steady_clock::now();
    FocusWorkspace(L"3");
    bool clicked = waitForFocus(L"3", 500);
    auto elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start);
    UnloadForTest();
    Check(initial && refreshed, "event or fallback poll must publish changed state");
    Check(clicked, "click must wake the query worker before the next poll");
    std::cout << (fallback ? "PASS: polling fallback" : "PASS: event wakeup")
              << ", mock click to UI notification in " << elapsed.count() << " ms\n";
}

// Measure the workers in isolation. This process has no Explorer taskbar.
void ProfileWorkers() {
    auto cpu = [] {
        FILETIME created, exited, kernel, user;
        Check(GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user), "CPU sample");
        auto ticks = [](FILETIME time) { return (ULONGLONG(time.dwHighDateTime) << 32) | time.dwLowDateTime; };
        return ticks(kernel) + ticks(user);
    };
    auto memory = [] {
        PROCESS_MEMORY_COUNTERS_EX counters{};
        Check(GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters),
                                   sizeof(counters)), "memory sample");
        return static_cast<long long>(counters.PrivateUsage / 1024);
    };
    auto baseline = memory();
    StartWorkersForTest();
    Sleep(2000);
    auto first = cpu();
    auto start = GetTickCount64();
    Sleep(30000);
    auto elapsed = GetTickCount64() - start;
    auto used = cpu() - first;
    auto delta = memory() - baseline;
    bool subscribed = g_subscribed;
    auto stop = GetTickCount64();
    UnloadForTest();
    std::cout << "subscribed=" << subscribed << " elapsed_ms=" << elapsed
              << " cpu_ms=" << used / 10000.0 << " private_delta_KiB=" << delta
              << " shutdown_ms=" << GetTickCount64() - stop << '\n';
}

int main(int argc, char** argv) {
    try {
        if (argc == 2 && std::string(argv[1]) == "--host-exit") {
            auto dll = LoadLibraryW(L"host-exit-test.dll");
            Check(dll != nullptr, "load test mod");
            auto start = reinterpret_cast<BOOL (*)()>(GetProcAddress(dll, "StartTestWorkers"));
            Check(start && start(), "start test mod");
            // Simulate Explorer exiting without calling Windhawk's unload callbacks.
            ExitProcess(0);
        }
        if (argc == 2 && std::string(argv[1]) == "--xaml") {
            winrt::init_apartment(winrt::apartment_type::single_threaded);
            auto manager = Hosting::WindowsXamlManager::InitializeForCurrentThread();
            ProfileXaml();
            TestFrameLookup();
            TestTaskbarSpacing();
            TestStripWidth();
            TestStripCleanup();
            manager.Close();
            std::cout << "PASS: XAML frame lookup, hidden Start spacing, restoration and full strip width\n";
            return 0;
        }
        winrt::init_apartment();
        if (argc == 2 && std::string(argv[1]) == "--profile") {
            ProfileWorkers();
            return 0;
        }
        if (argc == 3 && (std::string(argv[1]) == "--wake-port" || std::string(argv[1]) == "--fallback-port")) {
            TestEventWake(std::stoi(argv[2]), std::string(argv[1]) == "--fallback-port");
            return 0;
        }
        if (argc == 3 && (std::string(argv[1]) == "--handshake-port" ||
                          std::string(argv[1]) == "--redirect-port" ||
                          std::string(argv[1]) == "--idle-port")) {
            g_settings.port = std::stoi(argv[2]);
            g_settings.configPath = L"missing-test-config.yaml";
            StartWorkersForTest();
            bool idle = std::string(argv[1]) == "--idle-port";
            Sleep(idle ? 2600 : 400);
            bool subscribed = g_subscribed;
            auto before = GetTickCount64();
            UnloadForTest();
            Check(subscribed == idle, "mock subscription state");
            Check(GetTickCount64() - before < 1000, "cancel handshake / idle subscription");
            std::cout << "PASS: " << argv[1] << '\n';
            return 0;
        }
        if (argc == 3 && std::string(argv[1]) == "--stall-port") {
            g_settings.port = std::stoi(argv[2]);
            Monitor stale; stale.device = L"stale";
            g_monitors.push_back(stale);
            StartWorkersForTest();
            // A mock server accepts the upgrade but never answers the query.
            Sleep(3500);
            bool cleared;
            { std::lock_guard lock(g_stateMutex); cleared = g_monitors.empty(); }
            auto before = GetTickCount64();
            UnloadForTest();
            Check(cleared, "stalled IPC must clear stale workspaces");
            Check(GetTickCount64() - before < 1500, "shutdown must cancel pending receive");
            std::cout << "PASS: stalled receive deadline, stale-state cleanup, pending receive cancellation\n";
            return 0;
        }
        TestWorkspaceConfig();
        TestConfigReload();
        std::cout << "PASS: configuration order, inactive buttons, activation and config changes\n";
        const auto monitors = ParseMonitors(R"({"success":true,"data":{"monitors":[
          {"deviceName":"display1","x":-1920,"y":0,"children":[
            {"type":"workspace","id":"aa6e95c5-ac46-48d7-aeec-e9f7947902e8","name":"1","displayName":"聊天 <&>","hasFocus":true,"isDisplayed":true},
            {"type":"workspace","id":"b977a2b6-9972-444c-8997-6c5438907910","name":"2","displayName":null,"hasFocus":false,"isDisplayed":false},
            {"type":"workspace","id":"b977a2b6-9972-444c-8997-6c5438907910","name":"3","displayName":"","hasFocus":false,"isDisplayed":true}]},
          {"deviceName":"display2","x":0,"y":0,"children":[]}]}})");
        Check(monitors.size() == 2 && monitors[0].x == -1920, "monitor mapping / negative coordinates");
        auto& w = monitors[0].workspaces;
        Check(w.size() == 3 && w[0].label == L"聊天 <&>", "Unicode displayName");
        Check(w[1].label == L"2" && w[2].label.empty(), "Zebar nullish fallback");
        Check(w[0].focused && w[0].displayed && !w[2].focused && w[2].displayed, "focused vs displayed");
        auto changed = w;
        changed[0].focused = false;
        changed[1].focused = true;
        changed[0].displayed = false;
        changed[1].displayed = true;
        changed[0].label = L"renamed";
        Check(SameWorkspaceButtons(w, changed), "focus/display/label refresh must preserve pressed buttons");
        changed[0].id = L"cc6e95c5-ac46-48d7-aeec-e9f7947902e8";
        Check(!SameWorkspaceButtons(w, changed), "replacement workspace must replace captured click target");
        changed = w;
        std::swap(changed[0], changed[1]);
        Check(!SameWorkspaceButtons(w, changed), "workspace reorder must update click targets");
        changed.pop_back();
        Check(!SameWorkspaceButtons(w, changed), "workspace removal must remove buttons");
        changed = w;
        changed[0].name = L"new";
        Check(!SameWorkspaceButtons(w, changed), "renamed workspace must update captured name");
        bool rejected = false;
        try { ParseMonitors(R"({"success":false,"error":"failed"})"); } catch (...) { rejected = true; }
        Check(rejected, "IPC failure must not become an empty success");
        rejected = false;
        try { ParseMonitors("not json"); } catch (...) { rejected = true; }
        Check(rejected, "malformed JSON rejected");
        TestInputLimits();
        g_monitors = monitors;
        FocusWorkspace(L"");
        FocusWorkspace(std::wstring(L"a\0b", 3));
        FocusWorkspace(std::wstring(kMaxText + 1, L'a'));
        FocusWorkspace(w[0].name);
        FocusWorkspace(L"-聊天");
        FocusWorkspace(L"two words");
        FocusWorkspace(L"two\u3000words");
        Check(g_commands == std::deque<std::string>{"command focus --workspace=1", "command focus --workspace=-聊天"},
              "focus by configured name with one IPC argument");
        g_monitors.clear();
        g_commands.clear(); // Tests never change the user's focused workspace.
        std::cout << "PASS: parsing, Unicode, state distinctions, command validation\n";

        // Exercise the actual WinHTTP client against the locally running WM.
        WorkspaceConfig config;
        config.Refresh();
        StartWorkersForTest();
        bool connected = false;
        bool complete = false;
        for (int i = 0; i < 50; ++i) {
            Sleep(100);
            std::lock_guard lock(g_stateMutex);
            if (!g_monitors.empty()) {
                connected = true;
                complete = std::all_of(g_monitors.begin(), g_monitors.end(), [&](const Monitor& monitor) {
                    return SameWorkspaceButtons(config.entries, monitor.workspaces);
                });
                break;
            }
        }
        for (int i = 0; i < 40 && !g_subscribed; ++i) Sleep(25);
        bool subscribed = g_subscribed;
        UnloadForTest();
        Check(connected, "live GlazeWM IPC unavailable (start GlazeWM before tests)");
        std::cout << (subscribed ? "PASS: live event subscription\n" : "INFO: using polling fallback\n");
        if (!config.entries.empty()) {
            Check(complete, "live configured workspace list");
            std::cout << "PASS: " << config.entries.size() << " configured workspaces per monitor\n";
        }
        std::cout << "PASS: live WebSocket query and shutdown\n";
        return 0;
    } catch (const std::exception& error) { std::cerr << error.what() << '\n'; return 1; }
      catch (const winrt::hresult_error& error) { std::cerr << winrt::to_string(error.message()) << '\n'; return 1; }
}
