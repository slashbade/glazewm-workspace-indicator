# GlazeWM Workspace Indicator

A Windhawk mod that adds GlazeWM workspace buttons immediately to the right of the Windows 11 Start button.

```text
Start   [ 1 ━ ] [ 2 ] [ 3 ] [ 4 ] [ 5 ] [ 6 ] [ 7 ] [ 8 ] [ 9 ]   Search / Task View / Apps …
```

The indicator uses native Windows XAML controls inside the taskbar, with system theme colors, rounded buttons, tooltips, and keyboard focus support. It connects directly to GlazeWM; no Zebar, Node.js, or helper process is required.

Version 0.1.5 is experimental. See [Compatibility](#compatibility) before enabling it.

## Features

- Each taskbar shows every configured workspace in config order, including empty and inactive workspaces.
- Buttons show the workspace name or number by default. The optional display name comes from `display_name` in the config.
- A short accent underline marks the focused workspace. Single digits are spaced 24 DIPs apart to match the system tray. Longer labels expand the buttons to fit.
- Keyboard switches trigger an update through GlazeWM events. A click wakes the command worker immediately. The underline follows the focus reported by GlazeWM.
- Clicking a button switches to its workspace using the configured `name`. GlazeWM 3.10.1 splits IPC arguments on whitespace, so use a single-token `name` and put spaces in `displayName` if needed.
- The strip uses the full width of its buttons without horizontal scrolling. Very long labels or many workspaces can crowd other items on a narrow taskbar.
- Stale workspace buttons disappear when GlazeWM disconnects and return after reconnection.

GlazeWM 3.10.1 reports only active workspaces over IPC. The mod reads the ordered `workspaces` list from `%USERPROFILE%\.glzr\glazewm\config.yaml` and checks for edits about once a second while connected. It never changes the file. Reload GlazeWM after editing so it recognizes new workspace names.

The reader supports the standard UTF-8 block list with plain or quoted single-line `name` and `display_name` values. If the file is missing or the list cannot be read, each taskbar falls back to its monitor's active workspaces.

## Requirements

- Windows 11 x64 with the native horizontal taskbar.
- Windhawk with its compiler installed.
- GlazeWM 3.x running locally.

## Installation

To update a local copy, edit the existing mod in Windhawk, replace its source with [glazewm-workspace-indicator.wh.cpp](glazewm-workspace-indicator.wh.cpp), and compile it again. Check that Windhawk shows version 0.1.5.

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
| GlazeWM config file | Blank | Set the full file path if you start GlazeWM with a custom `--config` path. |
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
```

To use a different Windhawk installation, pass `-Windhawk 'D:\Windhawk'` to the build script.

The `-Test` run first loads a test DLL in a separate process and exits with all worker threads started, skipping Windhawk's normal unload callbacks. The live IPC test queries GlazeWM on the default port and checks event subscription support. Only the local mock server in `tests/stalled-peer.py` receives test workspace-switch commands. Its timings exclude Explorer rendering.

The XAML test uses stand-in controls in a separate process to exercise both frame layouts, spacing with Start hidden or visible, and restoration on unload. It leaves Explorer untouched. The DLL in `build/` is for compilation checks. Install through the Windhawk editor so Windhawk generates its managed lifecycle entry points.

### How it works

One local WebSocket listens for focus, workspace, monitor and configuration changes. Notifications and button clicks wake a worker that sends any queued commands and requests `query monitors` on a second socket. This keeps unsolicited events separate from command replies. Only changed snapshots wake the UI worker, which also checks periodically for changes to the taskbar layout.

While subscribed, the worker checks the snapshot once a second during idle periods to recover from missed events and pick up file edits. If the subscription fails, it polls at the configured fallback interval and retries the subscription. Requests have a two-second deadline. A failed snapshot clears stale buttons until the connection recovers.

The UI locates the XAML root through `TaskbarHost`, reserves space beside Start, and inserts the workspace strip into the taskbar's root grid. It leaves the Windows taskbar alignment setting unchanged.

When the taskbar frame is the XAML content root, hiding Start keeps a zero-width, non-interactive Start button in the layout. Its right margin reserves space for the strip. This keeps the taskbar repeater in place so tray icons stay aligned with their hit targets.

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
| Mod disable / re-enable | Original spacing is restored, with no leftover buttons or callbacks. |

## Contributing

Bug reports and pull requests are welcome. For taskbar issues, include your Windows build, Windhawk and GlazeWM versions, monitor scaling, taskbar alignment, other taskbar mods, and relevant Windhawk logs. Include build and test results with code changes, and describe any manual UI checks performed.

## License and attribution

Licensed under **GPL-3.0-or-later**. See [LICENSE](LICENSE) for the license text and [NOTICE.md](NOTICE.md) for upstream credits and references.
