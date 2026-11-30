# Display reconfiguration: what the clients of the real WindowServer expect (macOS 26.7.2 SkyLight, decompiled 2026-11-20)

Evidence: `SkyLight` of the dyld cache (`llvm-objdump` of `initDisplays`, `___initDisplays_block_invoke`, `_displayConfigNotifyProc`, `_CGSReconfigNotifierCalloutListInit`).

* The process-wide display code of SkyLight (`initDisplays`, run once per process by `SLDisplayRegisterReconfigurationCallback` and the other display calls) adds six callbacks to the process notifier (`ProcessNotifier::add_callback(type, proc, ...)`), i.e. the process asks the server for these notification types:
  | type | callback | meaning |
  |---|---|---|
  | `0x64` (100) | `displayWillConfigNotifyProc` | a display is about to be reconfigured |
  | `0x70` (112) / `0x71` (113) | `displayConfigAddMonitorProc` / `displayConfigRemoveMonitorProc` | a display was added / removed |
  | `0x72` (114) | `displayConfigNotifyProc` | the configuration changed |
  | `0x73` (115) | `displayConfigFinalizedProc` | the reconfiguration is finalized: the process calls its `CGDisplayReconfigurationCallBack`s (the list is copied by `CGSReconfigNotifierCalloutListInit`) |
  | `0x79` (121) | `displayAcceleratorChangedProc` | the display's GPU changed |
* The callbacks do not read the new geometry from the notification: they query the server (`SLSDisplayStatusQuery`, the display list, bounds and modes), update their `gDisplayList`, flag what changed and call the registered callbacks.  So the server has to (1) answer the queries with the new size and (2) send 100, then 114, then 115 to every connection whose interests list those types.
* AppKit turns the callback into `NSApplicationDidChangeScreenParametersNotification`, which is what the Finder's desktop window, the Dock and the menu bar act on.

## What the clients need from the server (found 2026-11-30 on the ISO VM, a VM window resized)

* **124 (0x7c) carries the new display system state seed** (8 bytes).  `display_notify_proc` (SkyLight's connection notifier) stores it; `get_current_display_system_state` keeps its cached state while the cached seed (bytes 4..11 of the GetDisplaySystemState blob: the deserializer reads 4 bytes, then the 8-byte seed) equals that global.  Without 124 a process never fetches the state again and keeps the old size.
* **115 carries the CGDisplayChangeSummaryFlags as 4 bytes.** `displayConfigFinalizedProc` takes the 0x7000 bits when the length is 4; HIToolbox's `CGDisplayChangedCallback` (its toolbox listener 'dcf2', mapped to 0x73 in `gNotificationMappings`) reads `*(uint32_t *)data` without a length check: a 115 without data crashed every HIToolbox client (Spotlight, ControlCenter: SIGSEGV in `CGDisplayChangedCallback + 12`).
* **The process interests are a separate list.** `SLSRegisterNotifyProc` of `initDisplays` sends the process's whole list each time (SetProcessNotifyInterests, mode 0 and mode 2) and the connection's own list (SetConnectionNotifyInterests) replaces only the connection's: the server keeps both (114 was lost before and SkyLight never queued a pending note).
* `testAndUpdateDisplayFlaggingParameters` compares the display's origin (`SLSGetDisplayBounds`) and current mode id (`SLSGetCurrentDisplayMode`, the mode record's id) with the cached ones; a size change is flagged through the mode id (kCGDisplaySetModeFlag).

Not working yet: with 124, 100, 114 and 115 delivered the Mac frameworks' processes fetch the new state, but the callbacks of `CGDisplayRegisterReconfigurationCallback` were still not called in the Dock.  Until that is found WindowServer restarts the Dock, ControlCenter, Spotlight and SystemUIServer 1.5 s after the display settles (launchd brings them back laid out on the new screen); the Finder and the GNUstep menu bar lay themselves out from `NSApplicationDidChangeScreenParametersNotification`.  A test without a host window: `echo 1440x900 > /var/run/WindowServer.mode` (a mode the connector lists; removing the file goes back to the preferred mode).

Implementation: `WindowServer/src/wsd.c`, `display_changed()` raises `sls_display_seed` (SkyLight `server/sls_display.c`) and pushes 124 (the seed), 100, 114, 115 (the flags) with `wsd_note_mach` to the connections that asked for them; `restart_layout_clients()` is the interim restart (`WSD_NO_RESTART_CLIENTS=1` tests the notifications alone).  Not verified yet: the answers of `SLSDisplayStatusQuery` after a resize.
