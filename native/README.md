# Native CBittorrent

This target is an independent Swift/AppKit application using libtorrent
through a C interface implemented in Objective-C++. No Qt library, qBittorrent
executable, WebView UI, or upstream Qt source is used by this target.

## Requirements

- Apple Silicon Mac running macOS 27 or newer; no Intel or Rosetta build.
- Xcode providing the macOS 27+ SDK and Swift compiler, selected with
  `xcode-select`.
- Python 3.9 or newer (`/usr/bin/python3` is used by the build wrapper).
- `pkg-config` and libtorrent-rasterbar >= 2.1 and < 3; Homebrew supplies the engine,
  Boost headers and OpenSSL libraries.

```sh
brew install libtorrent-rasterbar pkg-config
./native/build.sh
open build/native/CBittorrent.app
```

For a debug build, use `./native/build.sh --configuration debug`. A custom
output folder can be selected with `--output /absolute/path`. Only that
folder's `CBittorrent.app` is replaced after the staged build passes validation.
A failed build leaves the previous app available. The build does not install
into `/Applications` or change Homebrew libraries.

The optional root CMake target runs the same script:

```sh
cmake -S . -B build -G Ninja
cmake --build build
```

Use `-DCBITTORRENT_CONFIGURATION=debug` at configure time for debug builds.
The old Qt-related CMake options are not part of this build.

## Architecture and packaging

- `App/Domain/`: transfer policies, read models and validated preferences.
- `App/Application/`: use cases, transactions, lifecycle ordering and ports.
- `App/Infrastructure/`: C engine, settings storage and notification adapters.
- `App/Composition/`: production dependency wiring.
- `App/main.swift`: process locking and app lifecycle.
- `App/UI/`: native AppKit interface, embedded pages and background filesystem service.
- `Engine/CBTEngine.h`: ownership-explicit C API imported into Swift.
- `Engine/CBTEngine.mm`: C command facade and ownership.
- `Engine/EngineSession.mm`: session aggregate and resume lifecycle.
- `Engine/EngineConfiguration.mm`: settings validation and library mapping.
- `Engine/EngineQueries.mm`: summary/detail projections.
- `Engine/EngineSupport.mm`: identity/state mapping and atomic storage primitives.
- `Resources/Fonts/`: unmodified LXGW WenKai Mono Medium 1.522 and its OFL.
- `scripts/build_native.py`: compilation, dylib relocation, notices, signing.
- `scripts/audit_no_qt.py`: independent Mach-O dependency audit.

The executable and every copied library are arm64. The app requires macOS
27.0. Non-system libraries are copied into `Contents/Frameworks`; load commands
in those copies are rewritten to bundle-relative paths. The build records
library versions and original source checksums in `Resources/build-info.json`.
The runtime does not require Homebrew or Qt. The font is registered for the
app's process and is not installed into the user's Fonts folder.

Build inputs are fingerprinted so unchanged engine objects, Swift compilation
and artwork can be reused. Header, source, compiler, SDK and linked-library
changes invalidate the relevant caches. Dependency bundling and final audits
still run for each bundle. Test engine compilation keeps its own debug flags.

The build signs the app ad hoc and verifies its signature. Developer ID
signing, notarization, App Store sandboxing and a distributable installer are
not provided by this local build route.

See [architecture and upstream integration](ARCHITECTURE.md) for dependency
boundaries, extension rules and use-case consistency.

## Scope

The native implementation covers the essential torrent flow: adding
local torrent files or magnet links, selection and status updates, pause and
resume, removal, file lists and priorities, tracker lists and peer counts,
transfer limits and persisted resume data. The application registers the `.torrent` type and `magnet:` URL scheme.
Settings reuse the main window. The fixed 932 × 650 window cannot be resized,
maximized or made full screen.

This is not full qBittorrent feature parity. RSS, search plugins, the Web UI,
remote control, automatic import of qBittorrent's profile, categories/tags, IP filtering, authenticated proxies and per-tracker editing have
not been migrated. Retained upstream code is a reference for subsequent work,
not evidence that those features exist in the native app. See the
[migration map](MIGRATION.md) for the qBittorrent-to-native responsibility mapping.

CBittorrent uses a separate application support profile. Existing qBittorrent
settings, resume data and torrent files are not overwritten. Removing a task
must be distinguished from deleting its downloaded data in the UI; do not use
real user data for destructive tests.

## Verification

Every successful build runs these checks automatically; they can be repeated:

```sh
python3 native/scripts/audit_no_qt.py build/native/CBittorrent.app
codesign --verify --deep --strict build/native/CBittorrent.app
plutil -lint build/native/CBittorrent.app/Contents/Info.plist
```

The audit visits every Mach-O file, requires arm64-only slices, rejects Qt and
external library references, checks bundled dependency resolution, and verifies
the plist and all binary deployment targets and font/license resources. It does not prove live
Internet transfer performance or interoperability with every tracker.

The engine integration test uses isolated temporary profiles and loopback-only
peers, with DHT, trackers, local discovery and router traffic disabled:

```sh
./native/tests/run.sh
./native/tests/run_application.sh
./native/tests/run_storage.sh
python3 native/tests/architecture_test.py
./native/tests/run_settings.sh
./native/tests/run_ui.sh
python3 native/tests/packaging_test.py
# Or, after CMake configuration:
ctest --test-dir build --output-on-failure
```

It creates a 512 KiB payload and a hybrid torrent, downloads metadata and bytes
through a v1 magnet, verifies exact content, tests stable IDs, pause/resume,
file-priority persistence, duplicate and invalid-magnet rejection, both removal
that preserves files and explicit deletion of test data, restart restoration,
and cumulative session counters after task removal.
It does not access existing user profiles or downloads. Settings tests also
cover selection reconciliation and failed settings transactions. UI tests cover
column geometry, stable detail-list selection and asynchronous filesystem errors.
Packaging tests cover replacement failures, dependency cache invalidation,
loader search paths and minimum OS checks.

Manual acceptance should additionally cover external `.torrent` and magnet
opening and visual inspection of the compact window, alternating task rows and
in-window settings. Real public tracker and Internet transfer checks remain
separate from these local checks.

## GitHub Actions

`Native macOS CI` runs on pushes to `master` and `codex`, pull requests into
`master`, and manual dispatch. It uses GitHub's `xcode-27` arm64 runner, which
runs macOS 27; the environment step rejects older OS/SDK versions and Intel.
The runner label is documented in the
[GitHub runner reference](https://docs.github.com/en/actions/reference/runners/github-hosted-runners)
and the [image inventory](https://github.com/actions/runner-images/blob/main/images/macos/xcode-27-arm64-Readme.md).

The workflow installs only native build dependencies and validation tools,
checks workflows and shell/Python syntax, builds the Release bundle, runs CTest,
and verifies arm64 architecture, deployment target, dependency closure, font
integrity and ad-hoc signing. It then creates a ZIP, extracts it and repeats
signature/dependency checks to verify the archived app.

Successful runs upload `CBittorrent-macOS27-arm64-<commit>` containing the app
ZIP, SHA-256 checksum, dependency provenance and toolchain details. Diagnostics
are uploaded even when a build/test fails. These are ad-hoc-signed CI builds,
not notarized releases. No installation or user profile modification occurs.
All third-party actions are pinned to commit SHAs; the token is read-only and
checkout credentials are not persisted. Older runs for the same branch/PR are
cancelled when superseded.

Run the same build/test/package sequence locally with:

```sh
native/scripts/ci.sh verify
```

The old Qt/Linux/Windows build matrices, Web UI/search-plugin checks, legacy
file-health workflow and upstream stale-PR bot were retired. Their definitions
remain in Git history. Native workflow and source validation now live in the
single macOS workflow, alongside the actual application build and engine test.
Fork owners must enable Actions once before the first run.

## Current interface

The app uses a fixed 932 × 650pt window with a charcoal RealityKit base, matching 28pt floating title and status bars,
and 28pt alternating task rows. Search, status filters, adding tasks, settings,
and task actions share this window. File and directory browsing, confirmation,
errors, file priorities, Tracker diagnostics and peer connections are embedded pages.
A selection bar provides direct Files, Tracker and Connections actions.
Checking and Error filters complement the transfer-state filters. System-owned
permission prompts remain controlled by macOS.

Task selection is limited to visible rows. Changing search/filter criteria or
moving a task out of the selected state clears any now-hidden selection. The
name column uses the space remaining after the numeric columns are allocated.
File details follow the task while open, preserving selection and scroll state.

Settings have seven sections: General, Downloads, Connection, Speed, BitTorrent,
Tracker and Advanced. Switching sections or returning to transfers preserves
unsaved edits. Save applies validated settings explicitly; Restore discards the
draft. Numeric values use a shared 260pt input column. Zero means automatic for
the listen port and unlimited for rate, connection, upload-slot and seeding caps.
Queue counts must be positive. Per-task upload slots use 0 for unlimited and
remain subject to the global slot limit. TCP connection establishment timeout
accepts 1–120 seconds (default 8). Anonymous mode is opt-in and reduces
client-identifying protocol information; it does not conceal the IP address. Preallocation applies only to newly added tasks;
sequential downloading also applies to existing tasks. Manual pauses survive
unrelated settings changes.

In Settings → BitTorrent → Seeding, outgoing peer connections for completed
tasks are off by default, including for profiles saved before 0.8.1.
Saving the switch updates the running session. Downloads can still initiate
connections, and seeds still accept incoming peers and upload. If peers cannot
reach the listening port, enabling the switch may improve upload opportunities.
Tracker announces and DHT settings are independent of this switch.

### Connection recovery and retries (0.8.2)

Connection settings apply to all tasks. Existing saved values, including
an explicit 15-second TCP timeout, survive upgrades. Missing keys use the
defaults below. The global and per-task connection limits remain 200 and 100.

| Setting | Default | Range |
| --- | ---: | --- |
| Outgoing peer attempts per second | 5 | 1–200 |
| TCP connection timeout base | 8 s | 1–120 s |
| BitTorrent handshake timeout | 6 s | 1–120 s |
| Reconnect interval base | 120 s | 1–3600 s |
| Failure threshold | 2 | 1–10 |
| Mutual disinterest timeout | 120 s | 1–3600 s |
| Close redundant connections | On | On / Off |

The session schedules new connections without the extra first-tracker
burst. Libtorrent owns failure counts and retry timing. Protocol fallback
can retry sooner, and rediscovery can make a failed peer eligible again.
When connection slots are scarce, the engine can reclaim peers that have
remained mutually uninterested. A zero payload rate alone does not qualify.
The separate 120-second peer communication timeout remains unchanged.

Tracker lists accept HTTP, HTTPS and UDP URLs, one per line. Saving trims blank
lines and exact duplicates. Automatic appending is opt-in; applying the saved
list to existing tasks is a separate action that preserves their current URLs.
Proxy settings cover unauthenticated SOCKS5/HTTP and do not imply system routing.

Dock/titlebar artwork comes from the packaged AppIcon catalog and ICNS fallback.
The menu-bar item uses the matching template artwork, shows transfer statistics,
and provides window, settings, start/pause-all and graceful quit actions.
The bundled font is registered only for this process.

## Maintenance boundaries

The files under `src/`, `test/` and `cmake/` are retained upstream reference
material. They are not part of this native build. See the [migration map](MIGRATION.md)
for ownership and unimplemented features. Native tests live under `native/tests/`.
The older UI specifications are preserved in [CHANGELOG.md](CHANGELOG.md).

Use the installed app in `/Applications` for normal launch/quit acceptance.
For local deployment, verify the new bundle, quit the installed app gracefully,
and replace it in place. Verify the installed signature and executable before
permanently removing the replaced app, local staging copies and installer archives.
Keep only the installed bundle. Preserve the application support profile and downloaded files.

## Connection diagnostics

Select a task and choose Connections in the selection bar or task menu. The
read-only table shows remote endpoint, client, completion, payload rates,
transport and direction. Selection reveals the local endpoint, encryption,
peer sources, cumulative connection traffic and choking state. IP/client/protocol
filtering keeps selection tied to the same connection, not the same row index.
Established connections sort before pending handshakes. Automatic refresh can
be paused for inspection and manual refresh remains available. Details refresh
every two seconds only while visible; ordinary list snapshots do
not enumerate peers. IPv6 endpoints use brackets. No reverse DNS, geolocation or
third-party lookup service is used. Connection addresses are not persisted.
Tracker details show current announce status and the last available error/warning.

The connection page shows the latest session sample (connected plus half-open)
and task counts before filtering. Transferring peers have a positive payload
rate in either direction. The rolling 60-second disconnect count includes
connect errors and handshake timeouts shown as failures. These counts reflect
received disconnect alerts. The cooldown estimate counts distinct failed
endpoints observed within one base interval, dropping observed reconnects.
Libtorrent does not expose the exact retry queue. The estimate is zero for
paused tasks and passive seeds. Only in-memory hashes are retained, capped at
2,048 per task. Removing a task discards its diagnostic history.

## Settings coverage review (0.7.0)

The existing destination, add-paused, allocation, sequencing, queue, seeding,
rate, discovery, encryption, mapping and proxy controls cover basic transfer
operation. This update fills per-task upload concurrency, TCP connect timeout
and protocol anonymity gaps, with compatible defaults and engine readback tests.
Authenticated proxies need credential/keychain design; network-interface binding
needs missing-interface/recovery handling. These and IP blocklists, scheduled
rates and automatic RSS rules remain separate features, not nonfunctional UI
controls. The app does not claim a VPN kill switch or hidden IP addresses.

Protocol behavior follows the upstream [peer information API](https://www.libtorrent.org/reference-Torrent_Handle.html)
and [settings reference](https://www.libtorrent.org/reference-Settings.html).

## Historical global share ratio (0.7.1)

The footer displays total historical payload uploaded divided by downloaded,
independent of the selected/filter-visible tasks. Hover for both totals. Zero
traffic displays a dash; upload without download displays infinity. The separate
session counters still reset at launch.

`Session/statistics.json` stores history independently of resume files. On first
upgrade, recoverable counters from existing resume files seed the history once;
previously removed tasks cannot be reconstructed. Removing tasks never subtracts
history. Counters are checkpointed with periodic resume saves (30 seconds) and
explicit saves/shutdown. An abrupt crash can lose traffic since the last successful
checkpoint. Corrupt history is preserved and reported instead of silently reset.
Peer diagnostics also show whether the remote peer is interested in our data;
connection count alone does not establish current upload demand.

## Download-before-confirmation metadata check (0.8.0)

All application entry points (Add, dropped `.torrent` files, Finder open and
magnet URL open) lead to metadata review. Review shows the name, total metadata
size, info hash, file paths/sizes and the configured destination. Batches are
reviewed one source at a time; Confirm adds that task, Skip advances, and Back
cancels unconfirmed work. Existing add-paused and queue preferences apply only
after confirmation. Metadata describes content; it does not certify safety,
authenticity or availability of the payload.

Magnet previews contact peers using `upload_mode`, `default_dont_download` and
manual management. They request metadata without requesting payload, use isolated
scratch storage, remain outside normal task snapshots and never write resume
files. Confirmation transfers the inspected metadata into a normal torrent at
the actual destination. Cancellation removes the transient handle; abandoned
scratch directories are cleared at the next launch. Fetching times out after
120 seconds with a retry option. Returning or navigating away cancels the pending
preview. Previously confirmed items remain in the task list.

The lower-level add API remains available for engine tests and internal use; UI
entry points must use the application metadata use cases. This follows
[libtorrent's metadata-only upload-mode contract](https://www.libtorrent.org/reference-Session.html).
