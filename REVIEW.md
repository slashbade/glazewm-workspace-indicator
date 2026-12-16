# Engineering review for 0.1.6

## What the measurements cover

On 2026-12-16 the Windhawk 1.7.3 x64 compiler built the mod and test executable with optimization enabled. GlazeWM 3.10.1 was running locally with nine configured workspaces. Both versions used the same isolated worker benchmark. For the baseline, the benchmark was compiled against the mod source at `4d6e86a`. Each sample started a new process, warmed up for two seconds and sampled for 30 seconds. All six runs established the event subscription.

| Worker benchmark | 0.1.5 samples | 0.1.6 samples |
| --- | --- | --- |
| Process CPU time in ms | 78.125, 15.625, 93.75 | 0, 31.25, 0 |
| Private commit increase in KiB | 1896, 1476, 1600 | 1472, 1376, 1436 |
| Shutdown duration in ms | 0, 0, 0 | 0, 16, 0 |

The busiest new sample consumed about 0.10% of one logical CPU over the interval. The observed CPU time granularity was 15.625 ms. A zero reading can hide work below that resolution. The private memory ranges overlap, so these samples establish no clear memory saving. Private commit includes Windows runtime initialization. Neither the Explorer taskbar nor the GlazeWM server runs in this test process.

The more predictable saving is the idle query schedule. After subscription settles, the fallback snapshot interval increases from 1 to 15 seconds, about 60 to 4 requests per idle minute. The mock server checks that the first 2.6 seconds contain at most two queries, including subscription reconciliation. The previous 100 ms cancellation check is gone. A blocked WinHTTP operation now waits on completion or stop. With app hiding enabled, the scheduled taskbar check drops from every 300 ms to every 3 seconds. Repeater changes and workspace updates can wake it sooner.

In one mock run the event reached the next snapshot request in 0.21 ms. Click to UI notification took 0.33 ms with subscription and 0.36 ms in polling fallback. A separate XAML test took 14.34 ms to create, measure and arrange nine buttons, then averaged 68 microseconds per focus change across 1,000 changes. These are separate measurements. They exclude real monitor discovery, the taskbar's visual tree, composition and time to the next visible frame. Reproduce with the [development commands](README.md#development).

## Implementation decisions

| Area | Decision and reason |
| --- | --- |
| State | [i3bar](https://github.com/i3/i3/blob/next/i3bar/src/ipc.c) refreshes workspace state on relevant IPC events. [Zebar](https://github.com/glzr-io/zebar/blob/main/packages/client-api/src/providers/glazewm/create-glazewm-provider.ts) queries monitors and windows to serve a more general provider. This indicator needs just the monitor snapshot. It skips window queries, discards notification bodies and coalesces bursts over 16 ms. |
| Labels | GlazeWM 3.10.1 omits inactive workspaces from queries. A limited block-list reader supplies their order and names. It cannot interpret arbitrary YAML. The published snapshot preserves the local monitor's focus and displayed state. A name stays clickable across workspace activation. |
| UI | Reuse native XAML buttons for focus and label changes. User strings are assigned as text after loading static markup. Windows handles accessibility, focus, themes and scaling. The [Start button mod](https://github.com/ramensoftware/windhawk-mods/blob/main/mods/taskbar-start-button-position.wh.cpp) uses the same private taskbar host technique. This mod uses Windhawk's subclass helper to dispatch updates. |
| Lifecycle | On normal unload the workers stop, WinHTTP drains callbacks, and the UI thread revokes handlers and restores saved properties. Following [Windhawk's shutdown guidance](https://github.com/ramensoftware/windhawk/wiki/Global-objects-and-process-shutdown), process exit skips destruction of the XAML container. |
| Distribution | The source stays self-contained for Windhawk. The build script reads the mod's ID, version and linker flags directly. Existing setting keys remain flat to preserve local users' settings. The architecture is AMD64 because the instruction pattern is x64 specific. |

## Risks and release checks

1. **Explorer stability.** Windows exposes no supported insertion point beside Start for this layout. Private symbols, vtable lookup and the instruction pattern can change. Unknown instruction patterns are rejected. Matching the pattern cannot guarantee object layout compatibility. Verify a stock Explorer cold start, sign-in and repeated disable/reload on the target Windows builds. Check the Windows Application log.
2. **Local IPC.** The old watchdog could close a synchronous handle during a blocking receive. [Microsoft's concurrency rules](https://learn.microsoft.com/en-us/windows/win32/winhttp/concurrency-in-winhttp) disallow that pattern. The asynchronous implementation uses [session unload notification](https://learn.microsoft.com/en-us/windows/win32/winhttp/option-flags#winhttp_option_unload_notify_event) to keep callback state alive. Redirects are disabled. A process that owns the configured local port can still present false data, observe clicked names or generate load. Input limits bound the UI but cannot prevent all resource pressure during JSON parsing. Use a trusted config and listener.
3. **UI verification.** Complete the [manual checklist](README.md#manual-ui-checklist), including default settings without other mods, 125% and 150% scaling, mixed DPI, centered alignment, hot-plug, auto-hide and both hide switches. Profile Explorer with the mod disabled and enabled under the same workload. Include app launches and rapid workspace switching. A same-count app replacement can take up to the next layout check to hide again.
4. **Catalog submission.** Follow the [official checklist](https://github.com/ramensoftware/windhawk-mods/wiki/Submission-checklist). Add a real screenshot on a stock taskbar to the embedded readme using an accepted host. Verify that the submitting account is `slashbade`, taken from this repository's origin. Review license compatibility and attribution. Explain the loopback connection, retained setting keys and periodic recovery checks in the PR. [Taskbar Desktop Indicator](https://github.com/ramensoftware/windhawk-mods/blob/main/mods/taskbar-desktop-indicator.wh.cpp) addresses Windows virtual desktops in the clock area. This mod switches GlazeWM workspaces. Recheck catalog overlap before filing.
5. **Review.** Submit only `mods/glazewm-workspace-indicator.wh.cpp`. Complete the PR authorship section, pass CI and follow the [official review sequence](https://github.com/ramensoftware/windhawk/wiki/Mod-submission-review-process) with `/ai-review` followed by `/ready-for-reviewer`. No official review has run.
