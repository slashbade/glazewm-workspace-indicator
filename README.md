# GlazeWM Workspace Indicator

A Windhawk mod that adds GlazeWM workspace buttons immediately to the right of the Windows 11 Start button.

```text
Start   [ 1 ━ ] [ 2 ] [ 3 ] [ 4 ] [ 5 ] [ 6 ] [ 7 ] [ 8 ] [ 9 ]   Search / Task View / Apps …
```

The indicator uses native Windows XAML controls inside the taskbar, with system theme colors, rounded buttons, tooltips, and keyboard focus support. It connects directly to GlazeWM; no Zebar, Node.js, or helper process is required.

Version 0.1.6 is experimental. See [Compatibility](#compatibility) before enabling it.

## Features

- Each taskbar shows every configured workspace in config order, including empty and inactive workspaces.
- Buttons show the workspace name or number by default. The optional display name comes from `display_name` in the config.
- A short accent underline marks the focused workspace. Single digits are spaced 24 DIPs apart to match the system tray. Longer labels expand the buttons to fit.
- Keyboard switches trigger an update through GlazeWM events. A click wakes the command worker immediately. The underline follows the focus reported by GlazeWM.
- Clicking a button switches to its workspace using the configured `name`. GlazeWM 3.10.1 splits IPC arguments on whitespace, so use a single-token `name` and put spaces in `display_name` if needed.
- The strip uses the full width of its buttons without horizontal scrolling. Very long labels or many workspaces can crowd other items on a narrow taskbar.
- Disconnecting removes the strip and restores hidden taskbar buttons. Reconnecting reapplies the settings.

GlazeWM 3.10.1 reports only active workspaces over IPC. The mod reads the ordered `workspaces` list from `%USERPROFILE%\.glzr\glazewm\config.yaml` and watches its containing directory for changes while connected. It never changes the file. Reload GlazeWM after editing so it recognizes new workspace names.

The reader supports the standard UTF-8 block list with plain or quoted single-line `name` and `display_name` values. If the file is missing or the list cannot be read, each taskbar falls back to its monitor's active workspaces.

### Local data and limits

The mod opens two WebSockets to 127.0.0.1 on the configured port. It subscribes to events, requests monitor snapshots and sends a workspace name on activation. The listener is unauthenticated. Only use a port controlled by a trusted GlazeWM instance. Proxies, HTTP redirects, cookies and automatic authentication are disabled. The mod does not upload the config or log IPC payloads. Windows symbol downloads are handled by Windhawk.

The config reader accepts files up to 4 MiB. Use a trusted local file. Custom UNC paths and mapped network drives are unsupported. The mod limits incoming messages to 8 MiB, snapshots to 32 monitors and each list to 128 workspaces. Workspace names, IDs and labels are limited to 256 UTF-16 code units each. An invalid config list falls back to active workspaces. An invalid monitor snapshot clears the strip until a fresh query succeeds.

## Requirements

- Windows 11 x64 with the native horizontal taskbar.
- Windhawk with its compiler installed.
- GlazeWM 3.x running locally.

## Installation

To update a local copy, edit the existing mod in Windhawk, replace its source with [glazewm-workspace-indicator.wh.cpp](glazewm-workspace-indicator.wh.cpp), and compile it again. Check that Windhawk shows version 0.1.6.

For a new installation, follow these steps.

1. Open Windhawk and select **Create a new mod**.
2. Replace the editor contents with the complete [glazewm-workspace-indicator.wh.cpp](glazewm-workspace-indicator.wh.cpp) file.
3. Compile the mod and enable it. The first load may require Windows symbol downloads.
4. Open the mod settings to customize labels, dimensions, or the connection settings.

By default, the mod connects to `127.0.0.1:6123`. Changing settings reloads the mod. Disabling it removes the buttons and restores the Start button's original spacing.

## Configuration

Settings are available in Windhawk's mod settings panel.

| Setting | Default | Description |
| --- | --- | --- |
| GlazeWM IPC port | `6123` | Port used to connect to GlazeWM on localhost. |
| Fallback polling interval | `300` ms | Used while event subscriptions are unavailable. Clamped to 100–5000 ms. |
| GlazeWM config file | Blank | Set an absolute path on a local drive if you start GlazeWM with a custom `--config` path. |
| Workspace label | Workspace name / number | Optionally show the display name, falling back to the workspace name. |
| Button height | `32` DIPs | Height of the clickable area. The label stays centered and the underline sits 3 DIPs above the bottom of the button. |
| Hide Start button | Off | Hide Start and place the workspace strip before the taskbar buttons. |
| Hide taskbar app buttons | Off | Hide pinned and running app buttons. Search, Task View and the system tray keep their usual controls. |

The switches can be combined and apply to all monitors.

## Compatibility

The mod relies on undocumented Windows taskbar symbols and layout details, which can change with Windows updates. Unsupported machine-code layouts are rejected and reported in the Windhawk log.

On some Windows 11 26H2 builds, `Taskbar.TaskbarFrame` is the XAML content root. The mod checks both the root and its direct children on each taskbar. With Windhawk logging enabled, look for `TaskbarFrame is XamlRoot.Content` or `TaskbarFrame is a child of XamlRoot.Content` when the mod creates a strip.

Windows 10, ExplorerPatcher's legacy taskbar, and vertical taskbars are unsupported. Use this mod's setting to hide Start. Other mods that hide or reposition Start or change taskbar margins can conflict.

Left and centered taskbar alignment, mixed-DPI monitors, auto-hide, and behavior across Windows updates still need manual UI validation. Compilation and IPC tests do not verify taskbar rendering.

## Development

The build script uses the compiler bundled with Windhawk, installed at `C:\Program Files\Windhawk` by default. Run these commands from the repository root in PowerShell:

```powershell
# Compile and link the mod; output is written to build/.
.\scripts\build.ps1

# Test host exit, XAML frame lookup, parsing, command validation, live IPC, and normal unload.
.\scripts\build.ps1 -Test

# Test event delivery, click latency, polling fallback, and stalled connections.
# Requires Python 3 and the test executable built above.
python tests/stalled-peer.py

# Sample the isolated worker process for 30 seconds after a two-second warm-up.
.\build\tests.exe --profile
```

To use a different Windhawk installation, pass `-Windhawk 'D:\Windhawk'` to the build script.

The `-Test` run first loads a test DLL in a separate process and exits with all worker threads started, skipping Windhawk's normal unload callbacks. The live IPC test queries GlazeWM on the default port and checks event subscription support. Only the local mock server in `tests/stalled-peer.py` receives test workspace-switch commands. Its timings exclude Explorer rendering.

The XAML test uses stand-in controls and a message-only window in a separate process to exercise both frame layouts, focus updates, spacing, disconnect and cleanup. It times creation and 1,000 focus changes on a detached panel. It leaves Explorer untouched. The DLL in `build/` is for compilation checks. Install through the Windhawk editor so Windhawk generates its managed lifecycle entry points.

### How it works

The single mod source has three workers. The listener wakes the query worker on focus, workspace, monitor and configuration events. Queries and click commands share a second socket, keeping replies separate from notifications. Both workers use asynchronous WinHTTP. Each owns its handles, can cancel pending work on stop and waits for callbacks to finish before exit. Handshakes and individual command exchanges have two-second deadlines.

While subscribed, an idle client reconciles the snapshot every 15 seconds. Directory notifications trigger a file timestamp check so ordinary config edits appear sooner. Without a subscription the client uses the fallback interval and retries the subscription. A burst of events is coalesced over roughly one frame. Queued clicks bypass this delay.

Changed snapshots wake a third worker. It posts a coalesced window message through a Windhawk subclass on the primary taskbar. All XAML work stays on the taskbar thread. Display and layout changes trigger updates. A three-second check covers silent XAML replacement while connected. With app hiding enabled, a changed repeater child count also triggers a rescan. If Explorer recycles a button without changing that count, it may remain visible until the next check.

The UI locates the XAML root through `TaskbarHost`, reserves space beside Start, and inserts the workspace strip into the taskbar's root grid. It leaves the Windows taskbar alignment setting unchanged.

When the taskbar frame is the XAML content root, hiding Start keeps a zero-width, non-interactive Start button in the layout. Its right margin reserves space for the strip. This keeps the taskbar repeater in place so tray icons stay aligned with their hit targets.

See the [engineering review](REVIEW.md) for measurements, implementation trade-offs and outstanding release checks.

### Manual UI checklist

| Scenario | Expected behavior |
| --- | --- |
| Windows sign-in | The indicator appears once GlazeWM starts. No new Explorer crashes in the Windows Application log. |
| Left / centered taskbar | Buttons sit beside Start without overlapping Search or app icons. |
| Hide Start / hide apps, separately and together | Workspace buttons remain clickable. Turning a switch off restores its taskbar buttons, including apps opened while hidden. |
| 26H2 with Start hidden | Switch between numbers and display names. The clock and battery stay at the right edge, and hovering or clicking each icon targets the correct control. |
| Inactive workspaces | Click an empty workspace, then switch back. All buttons remain in config order. |
| Multiple monitors with different scaling | Each taskbar shows its monitor's workspaces at the correct scale. |
| Mouse / keyboard activation | The target workspace receives focus without opening Start. |
| Unicode, special characters, and long labels | Labels render at their natural width and tooltips show workspace details. |
| Light, dark, and high-contrast themes | Text, backgrounds, and focus indicators remain readable. |
| Auto-hide, resolution changes, and monitor hot-plug | The strip follows the taskbar and recovers its position. |
| GlazeWM stop / restart | Stale information disappears and reconnects automatically. |
| Mod disable / re-enable | Original spacing and visibility are restored, with no leftover buttons or callbacks. |

## Contributing

Bug reports and pull requests are welcome. For taskbar issues, include your Windows build, Windhawk and GlazeWM versions, monitor scaling, taskbar alignment, other taskbar mods, and relevant Windhawk logs. Include build and test results with code changes, and describe any manual UI checks performed.

## License and attribution

Licensed under **GPL-3.0-or-later**. See [LICENSE](LICENSE) for the license text and [NOTICE.md](NOTICE.md) for upstream credits and references.
