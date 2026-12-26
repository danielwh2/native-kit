# Dormer SDK

Use the extracted `Dormer` folder on Apple Silicon, macOS 14+, or Linux x86-64 with WebKitGTK 4.1. Linux ships `libdormer.so`, the CLI, Python, Node, Rust and C clients. Swift and the six Scene tools require macOS. The SDK includes its runtime. Consumers need no Blood compiler. WebKit requires a logged-in desktop session, including for offscreen capture. In the source repo, run `make package` and change into `dist/Dormer` before trying the commands below.

| Host | Entry point | Lifetime |
| --- | --- | --- |
| AppKit or SwiftUI | Local Swift package `Dormer` | Retain one `BrowserTab` per view on the main actor |
| Terminal UI or script | Python `Session` or `bin/dormer session` | One subprocess per independent session |
| Agent | `bin/dormer mcp` | One stdio connection per trusted client |
| Node or TypeScript | `lib/index.mjs` | Async `Session` per child or direct `call` on main thread |
| C, Rust or another native host | `include/dormer.h` and `lib/libdormer.dylib` | One runtime per process, main-thread calls |

## Discover and run

`bin/dormer list` prints the same input schemas as `tools.json` and MCP `tools/list`. Send only the listed keys. Use a single command for a media job or keep a process open for a sequence. This offline example uses one tab and no network access.

```sh
bin/dormer session <<'JSONL'
{"name":"preview_open","arguments":{"url":"about:blank","tabId":"demo"}}
{"name":"preview_evaluate","arguments":{"tabId":"demo","expression":"6 * 7"}}
{"name":"preview_close","arguments":{"tabId":"demo"}}
JSONL
```

Each line produces one JSON object. The middle reply is `{"value":42}`. On `{"error":"…"}`, correct the arguments or handle the failure before continuing. Untagged commands run serially. A lost response can follow a successful write or click. Check state before retrying. Close stdin to exit. Requests have a 1 MiB limit.

### Concurrent sessions

Send `{"v":2,"id":7,"name":"preview_status","arguments":{"tabId":"demo"}}`. Read `{"v":2,"id":7,"result":{...}}` and check `result.error` and `result.code`. Use a unique number or string for each outstanding request. Results can arrive out of order. Runtime operations on one tab share a queue, media jobs share a worker and up to 32 commands can be outstanding. Validation errors can return immediately. MCP uses its own JSON-RPC IDs. The catalog carries `_meta.version` and `_meta.capability`.

### Browser actions

- By default the view is detached. For background input use `offscreen:true` to attach it to a transparent window. `open:true` requests a visible window instead. Desktop hosts own their activation policy and attached views.
- Take `preview_snapshot` with `marks:true` for an annotated PNG and `interactiveElements`. Each entry has a CSS `box`, a `mark` and a `ref`. Pass `locator:"aria-ref=e1"` using the returned ref, a CSS selector or a coordinate pair to `preview_act`. Refresh references after layout changes.
- Background clicks, double clicks, key presses and wheel events use the responder chain. `native:true` also creates a backing window for a detached view. `type`, `select_option`, `right_click` and default `hover` use DOM events. `press_key` accepts Enter, Tab, Space, Escape or ArrowLeft/Right/Up/Down and `modifiers` such as `Shift+Command`.
- `preview_wait_for` takes `condition` of `selector`, `text`, `url` with `value`, or `network_idle` for a 300 ms quiet interval based on the main document, fetch/XHR and resource timing. Use `timeoutMs` from 100 to 60000. `safari:true` sets a desktop Safari UA. `blockAssets:true` blocks images, fonts, media and a small set of ad/tracker URL patterns.
- With `popups:true`, permitted GET links targeting a new window open a separate tab. Read `popup.opened` from `preview_events` on the parent. Pass an absolute `downloadDirectory` to save downloads under generated names. Read `download.finished` for the path. For `upload_file`, configure `uploadRoot` and `lockOrigin:true` or a local root, then provide a file input locator and a single regular filename up to 16 MiB. Close the tab to release staged copies.
- Use a dedicated UUID `profile` for persistent state. `preview_handoff` with `show:true` reveals that tab for the operator. `show:false` returns the same view to the background. Cookie writes accept a `cookies` map of `dormer_test_` preferences on ephemeral 127.0.0.1 fixtures only. Keep authentication in WebKit and restrict access to sensitive tools in the host.

## Scene backend

Linux lists only the 24 web and media tools. It rejects Scene-only options with `unsupported_backend`. Use WebKit with a Wayland or X11 display.

`preview_open` defaults to `backend: "wk"`. Use WebKit for HTTP(S), native views, cookies, uploads, IPC and trusted input. WebKit exposes approximate queries, structural diffs, basic audits and current viewport PNGs with `capability: "wk_approx"`. Check `skippedChecks` before treating an empty audit as a pass. A WebKit audit covers the first 500 visible elements and sets `truncated` when more remain.

Use `backend: "scene"` for **trusted** local content only. Open `about:blank` without a root, or pass an absolute directory `root` for a UTF-8 `kit://app/` document. By default QuickJS runs inline scripts, local scripts and modules in the host process. The engine also loads linked CSS, PNG and JPEG images, and local TTF, OTF and WOFF2 fonts. It has no HTTP loader or full browser API.

The host pins the root directory for the tab and its forks. Each path segment must be local and free of symlinks and percent encoding. A file may contain up to 8 MiB. A document may reference up to 256 assets, 32 MiB of source data and 64 MiB of decoded images and fonts. Distinct imported module sources share a 6 MiB limit, separate from the entry script. Package the page with local paths. Use WebKit for remote dependencies.

Streaming sessions use one dedicated Scene thread. Live waits yield to other tabs. Direct C calls remain synchronous. Manual waits check the current frame immediately. Advance time explicitly before waiting for a timer-driven condition.

`backend: "auto"` chooses WebKit for remote URLs, WebKit options and recognized unsupported content. Read `backend` on the open result and drain `preview_events` for the version 3 `backend.fallback` reason. Detection is heuristic. A manual clock request fails if WebKit would be required.

```jsonl
{"name":"preview_open","arguments":{"backend":"scene","clock":"manual","url":"about:blank"}}
{"name":"preview_evaluate","arguments":{"expression":"setTimeout(() => document.body.textContent = 'Ready', 50)"}}
{"name":"scene_query"}
{"name":"tab_fork","arguments":{"newTabId":"branch"}}
{"name":"clock_step","arguments":{"tabId":"branch","mode":"manual","deltaMs":50}}
{"name":"scene_query","arguments":{"tabId":"branch","text":"Ready"}}
{"name":"preview_close","arguments":{"tabId":"branch"}}
{"name":"preview_close"}
```

- Save the two `sceneId` values and call `scene_diff` with `fromSceneId` and `toSceneId` before closing either tab. Scene keeps a shared history of 128 frames. Each open tab’s current frame also remains addressable after history eviction. Successful navigation or close expires that tab’s older frames. `includePixels` draws both frames without marks.
- Manual time starts at zero. Step by `deltaMs` or by `frames` at 60 Hz. Live clocks catch up on each request. After a long pause with busy timers, catch-up stops at 10,000 callbacks or 2 seconds of work and skips the rest. Scene `Date` uses UTC. If a multi-frame `clock_step` times out, the frames already stepped stay applied and the reply carries `clockMs`, `frameSeq` and `completedFrames`. If an evaluated promise waits on a later timer, `preview_evaluate` returns `{"promise":"pending"}` and keeps the changes made so far. Step the clock, then evaluate again. Transitions cover selected numeric and color properties. Inline wrapping and stacking contexts have limited CSS support. A static `overflow: hidden` ancestor still clips its absolute and fixed descendants.
- Forking replays captured document and asset data, events, edits, resizing, scrolling and clock steps. The runtime checks the resulting frame hash and sequence. System randomness and exhausted logs disable replay. The runtime never records OS random bytes for later reproduction. Check for `replay_failed` before relying on a branch. After a failed mutation, `reloadRequired` signals that only the previous frame is safe to inspect. Reload or navigate before editing again.
- Ordinary QuickJS execution has a 100 ms interrupt budget. Trusted local module startup gets a separate 500 ms thread CPU budget inside a 2 s wall-clock limit for the graph. The heap limit starts at 32 MiB and rises to 64 MiB for rooted modules. These limits do not isolate untrusted content.
- `scene_audit` reports up to 512 issues. Inspect `truncated` and `skippedChecks`. Shift is measured between frames. Occlusion and contrast are estimates based on geometry and sampled backgrounds.
- `scene_render` returns a 2× PNG by default. Pass `format: "iosurface"` to receive a process-local, single-use `iosurfaceId`. Unclaimed handles expire when their tab closes, reloads or navigates, so encode before closing it. The oldest handles expire above 24 frames or 256 MiB. Pass matching handles in order to `media_transcode` as `iosurfaceIds`, with `fps` (1 to 120, default 60), `codec` and a fresh absolute MP4 `output`. Omit `path`. The encoder consumes handles even if encoding later fails. It writes video only. The host wraps each IOSurface in a CVPixelBuffer without copying the pixel data. VideoToolbox can perform internal color conversion.

### Optional Scene worker on macOS

Run this example from the extracted SDK directory. Set the same environment variables before launching an embedded client.

```sh
DORMER_SCENE_WORKER="$PWD/bin/dormer-worker" DORMER_SCENE_JS=jsc bin/dormer session <<'JSONL'
{"name":"preview_open","arguments":{"url":"about:blank","backend":"scene","clock":"manual"}}
{"name":"preview_evaluate","arguments":{"expression":"6 * 7"}}
{"name":"preview_close"}
JSONL
```

Check for `worker: true` and `jsEngine` in the open response. Omit `DORMER_SCENE_JS` for QuickJS. JavaScriptCore supports classic scripts. Use QuickJS for modules and its per-heap limit.

- Each session shares one child across its Scene tabs and replay forks. A failed launch never falls back to in-process execution. A watchdog checks for calls over four seconds or peak resident memory above 768 MiB at 50 ms intervals during a call. This is a sampled limit. If the child exits, `worker_lost` means all its tabs are gone. Reopen them explicitly. Dormer never retries a mutation.
- For local files, set `DORMER_SCENE_ROOT` to the physical absolute site directory and pass that same path as `root`. Without a grant use `about:blank`. The child runs under macOS `sandbox-exec` with a cleared environment. Keep using trusted local pages. Tabs share a process, and WebKit requests, including automatic fallback, run outside this worker.
- Use `backend: "scene"` and inline PNGs. File output, Metal, embedded views, IOSurfaces and direct recording require the default in-process path. Forks still use replay.

### Direct video export

To encode a longer clip, supply `sceneTabId` and `frameCount` instead of a file or an array of handles. The source must be a replayable manual tab. The first frame uses its current time. Subsequent frames sample a private fork at exact offsets of `1000 * index / fps` ms. The source stays unchanged. The encoder accepts 1 to 3600 frames per call and publishes only a completed silent MP4.

```json
{"name":"media_transcode","arguments":{"sceneTabId":"default","frameCount":120,"fps":30,"codec":"h264","output":"/absolute/new-clip.mp4"}}
```

### Embedded Scene view

Open a Scene tab, then call `try DormerRuntime.sceneView(tabID: "demo")` on the main actor or `dormer_scene_view` on the native main thread. The returned NSView displays the committed frame via IOSurface, maps mouse clicks to synthetic Scene input and refreshes after commands. Drive animation with clock steps. Closing the tab detaches the view. Use `BrowserTab` and `dormer_view` for WebKit. The stock SDK uses Core Graphics. A build with `GPU=1` also accepts `DORMER_SCENE_RENDERER=vello` for Metal painting, at the cost of GPU setup on first render. Vello rejects frames that contain color emoji. Use the default renderer for those pages.

## Desktop in Swift

Use **Add Local** in Xcode and select the extracted folder. In SwiftPM, add `.package(path: "../Dormer")` to the app's dependencies and `.product(name: "Dormer", package: "Dormer")` to its target. Use macOS 14 or later. The included static XCFramework links Apple frameworks and system zlib automatically.

See [the desktop example](examples/Desktop/Sources/Desktop) for the AppKit host.

Retain the tab on the window controller. In SwiftUI, create a `BrowserTab` once in your model and use `BrowserView(tab: tab)` in the view body. A tab has one live view. Mount it in one container at a time and call `close()` when retiring the tab.

`try tab.navigate(to:)` changes pages. `try tab.call("preview_snapshot")` binds the tab ID. `try DormerRuntime.call("media_probe", ["path": file.path])` reaches media tools. `try DormerRuntime.tools()` lists the catalog. Catch `DormerError` for runtime errors. Direct calls are synchronous and can pump AppKit events. Send long background jobs to the CLI.

Run `swift run --package-path examples/Desktop Desktop https://example.org/` for a window or pass `--check` in place of the URL for an offline embedding check. The example's local dependency points two directories up to this SDK.

## Terminal UI or Python 3.9+

Add `python` to your import path. Use a worker thread in an interactive terminal loop. The client uses the standard library and locates the sibling executable. Pass `Session(executable=...)` if you copy the module separately.

```sh
PYTHONPATH=python python3 examples/capture.py https://example.org/ ./new.png
```

When you already know the URL, use `kit.open(url)` directly. `prepare()` opens and captures `about:blank` before your first navigation. Local roots and origin locks require a concrete initial URL. Call `kit.call('film_frames', path=movie, seconds=[1.5])` for a single frame. `DormerError` carries `tool`, `code` and `message`. Context managers release tabs and stop the process.

## Agent configuration

Use the absolute path to the extracted executable. The host owns credentials, profile access and authorization.

```json
{"mcpServers":{"dormer":{"command":"/absolute/path/Dormer/bin/dormer","args":["mcp"]}}}
```

For TOML clients use `[mcp_servers.dormer]` with the same `command` and `args`. Initialize the connection and discover tools. Send `tools/call` with `params.name` and `params.arguments`. Check the JSON-RPC `error`, then `result.isError`. Read successful data from `result.structuredContent`. Inline PNGs also appear in MCP image blocks. Prefer a new absolute `output` path when tokens or transport size matter. The host controls which URLs, local roots, profiles, cookies, expressions and files the agent may access.

## Node and TypeScript

Run `node examples/preview.mts` on Node 24 for an offline check that prints `42`. Keep the files in `lib` together. `index.d.mts` describes each tool's arguments. The native binding throws on invalid requests. Use the same `tabId` for all calls on a tab.

For concurrency use `import { Session } from './lib/index.mjs'`, then `const kit = new Session()` and `await kit.call(name, args)`. Always `await kit.close()` in `finally`. Run `node examples/session.mts` for two independent tabs. The optional `examples/effect.mts` uses `acquireUseRelease` with Effect 4 installed by the consuming project. Both clients expose runtime error codes on thrown errors.

## C and Rust

Compile the catalog example with `clang examples/catalog.c -Iinclude -Llib -ldormer -Wl,-rpath,@loader_path/lib -o catalog` and run `./catalog`. On Linux use `-Wl,-rpath,'$ORIGIN/lib'` in place of the macOS rpath. Keep the header and library from the same build. Sign the library with your app for distribution. The Rust example uses the same ABI.

```sh
rustc --edition 2021 examples/embed.rs -L lib -C link-arg=-Wl,-rpath,@loader_path/lib -o embed
./embed https://example.org/
```

Never retry a write to obtain a larger reply. Drain the response with `dormer_read`. Call `blood_thread_enter()` before the first direct call and `blood_thread_leave()` after the last response on the same thread. Call `dormer_call(name, n, json, len, NULL, 0)` once with UTF-8 byte slices. On zero inspect `blood_last_trap_msg()` immediately. Allocate the returned byte count and call `dormer_read(buffer, count)` on the same thread before the next request. Parse exactly those bytes and check `error`. A nonzero `dormer_view(tabId, len)` is a borrowed WKWebView. Detach it before `preview_close`. Keep the AppKit event loop running and serialize direct calls on the idle main thread.

Check `dormer_version() == 2` and use `dormer_request(line, len, out, capacity)` for the tagged session envelope with the same two-step buffer contract. In a GPUI 0.3 macOS project, include `examples/gpui.rs` as a module, open a detached tab, then call `unsafe { gpui_bridge::attach("default", window, cx) }`. Store the returned `NativeView` and render `.child(view.clone())`. Drop all clones before closing the tab.

## Tool results

| Tool | Result fields |
| --- | --- |
| `preview_open`, `preview_navigate`, `preview_resize`, `preview_status` | `tabId`, `url`, `title`, `loading`, `viewport`, `visible`, `backend`, `clockMode`, Scene `reloadRequired` |
| `preview_act`, `preview_evaluate`, `preview_send` | `value` containing the JSON result |
| `preview_snapshot` | Status, `dom`, `accessibilityTree`, `interactiveElements`, `consoleEntries`, `networkEntries`, optional PNG. `save` without `output` writes a temporary PNG and returns `screenshotPath` |
| `preview_capture`, `film_frames` | `text` and `screenshot` with base64 `data`, `mimeType`, `width`, `height`. With `output`, read `screenshotPath`, `width`, `height` |
| `preview_trace`, `preview_cookies`, `preview_receive` | Trace returns `consoleEntries` and `networkEntries`. Cookies returns `cookies`. Receive drains `messages` |
| `preview_wait_for` | `value` set to true on success |
| `preview_set_cookies` | `written` preference count |
| `preview_back`, `preview_forward`, `preview_reload`, `preview_handoff` | Tab status including `offscreen`, `visible` and `handoff` |
| `preview_events` | Drains up to 200 `events` with `v`, `tabId`, `type` and `data`. See `TabEvent` in `lib/index.d.mts` |
| `preview_close` | `closed` with the released ID |
| `media_probe` | `type`, `width`, `height` and image `frames` or video `duration`, `fps`, `codec`, `audioTracks` |
| `media_transcode`, `image_thumbnails` | Transcode returns `output`, `codec`, `hardware` and, for Scene inputs, `frames`. Thumbnails returns `paths` |
| `scene_query` | `sceneId`, `tabId`, `frameSeq`, `clockMs`, `clockMode`, `viewport`, `rasterized`, `capability`, flat `nodes` arena |
| `scene_diff` | `fromSceneId`, `toSceneId`, `capability`, `changed`, `added`, `removed`, `moved`, `resized` (and optional pixel diff on `scene`) |
| `scene_audit` | `sceneId`, `tabId`, `capability`, `issues`, `truncated`, `skippedChecks` |
| `tab_fork` | Cloned tab status with `forkedFrom` (requires `backend='scene'`) |
| `clock_step` | Updated `tabId`, `clockMode`, `clockMs`, `frameSeq` (requires `backend='scene'`) |
| `scene_render` | `capability`, `tabId`, `text` and `screenshot` or `screenshotPath` (or `iosurfaceId` on `backend='scene'`) |

Viewport dimensions and pointer coordinates use CSS pixels. PNG dimensions use backing pixels. For a screenshot click, convert each axis separately, for example `x = pixelX * viewport.width / screenshot.width`.

Use one `tabId` per live tab, up to 32 per process. The default ID is `default`. Refresh snapshot locators after a new snapshot or navigation. Accessibility data comes from DOM and ARIA including open shadow roots and same-origin frames. Detached captures can omit hardware layers. Trusted local assets use `kit://app/` with an absolute directory `root` and an ephemeral store. Only local WebKit pages have native IPC. Media paths must be absolute. Use fresh destination files. Inline PNGs are limited to 24 MiB. For `film_frames` select one of `seconds`, `frames` or `count`. Hardware H.264 and HEVC transcodes require available VideoToolbox encoders.
