# PLAN — nautilus-utils

> Planning doc for Claude Code. Read this file in full before writing any code.
> Code comments cite it as `PLAN.md §x.y`. Keep section numbers stable; append rather than renumber.

---

## 1. Goal

One native Nautilus (GNOME Files) extension, `libnautilus-utils.so`, that adds features GNOME Files lacks.
Every feature must be **fast** (Nautilus never stutters, even in folders with 10k+ entries), **memory-safe**
(proven by tooling, §4.3), and must **degrade gracefully**: if Nautilus changes underneath us, the feature
switches itself off with one warning and Nautilus keeps working.

Target: Fedora (current release), GNOME / Nautilus as shipped, GTK4, `libnautilus-extension-4`.
Tested: Fedora 45, Nautilus 51.1, GTK 4.24.

---

## 2. Hard constraints & ground truth

- **Not a GNOME Shell extension.** Shell extensions run in `gnome-shell` and cannot reach widgets inside the
  Nautilus window. Nautilus loads only its own extensions, in **C** (`libnautilus-extension-4`) or Python
  (`nautilus-python`). We use **C** for performance; no Python (it also causes main-loop stalls through the
  GIL, measured in §6.5).
- **The public extension API is small:** `NautilusInfoProvider`, `NautilusMenuProvider`,
  `NautilusColumnProvider`, `NautilusPropertiesModelProvider`. None of them draw icons or receive pointer
  events. Prefer these whenever a feature can be built on them.
- Extensions are loaded **in-process**, so we *can* reach Nautilus' GTK4 widget tree
  (`gtk_window_get_toplevels()`). That is **unsupported and private**: class names and structure change
  between releases. Each feature keeps all such code in **one file** (e.g. `folder-preview/view_hook.c`),
  looks types up by name (`g_type_from_name`), reads properties with `g_object_get` (no private headers),
  and disables itself with one warning if the expected widgets aren't there.
- Nautilus only loads extensions from the compiled-in `extensiondir`
  (`/usr/lib64/nautilus/extensions-4`); there is no per-user folder.
- **Never invent an API.** Before calling any `nautilus_*`, `gnome_desktop_*`, `g_*`, `gdk_*` or `gtk_*`
  function, confirm it exists in the installed headers (`/usr/include/nautilus/`,
  `/usr/include/gnome-desktop-4.0/`, `/usr/include/glib-2.0/`, `/usr/include/gtk-4.0/`). Example: GIO has
  no synchronous `g_file_enumerator_next_files()`.

---

## 3. Architecture

```
libnautilus-utils.so
├─ src/extension.c          nautilus_module_initialize / list_types / shutdown
│                           → calls every feature in features[] (init in order, shutdown in reverse)
│                           → concatenates their provider GTypes for Nautilus
├─ src/folder-preview/      feature 1 (§6)
└─ src/<next-feature>/      …
```

Per-feature conventions:

| What | Convention |
|---|---|
| Sources | `src/<feature>/`, own `meson.build` appending to `feature_libs` / `feature_deps` |
| Entry points | `<prefix>_feature_initialize (GTypeModule *)`, `_shutdown (void)`, `_list_types (int *)`, registered in `features[]` in `src/extension.c` |
| Symbols | Static libraries with `gnu_symbol_visibility: 'hidden'`; the module exports only the 3 Nautilus entry points |
| Log domain | `G_LOG_DOMAIN="<feature>"` (module glue uses `nautilus-utils`); debug with `G_MESSAGES_DEBUG="nautilus-utils <feature>"` (space-separated) |
| Cache | `$XDG_CACHE_HOME/nautilus-utils/<feature>/` |
| Tests | `tests/<feature>/`, own `meson.build`, GLib `g_test` (TAP) |
| Prefix | Short, unique C prefix per feature (`fp_` = folder preview) |

Shared infrastructure (e.g. a worker pool) may move to `src/common/` once a second feature needs it — not
before.

---

## 4. Engineering rules (every feature)

### 4.1 Code rules

- C11, GLib/GObject style. `g_autoptr`, `g_autofree`, `g_auto` for every local allocation/reference; manual
  `g_free`/`g_object_unref` only where ownership is transferred, with a comment.
- `g_steal_pointer()` to transfer ownership. Never return a borrowed pointer without saying so.
- `g_clear_object()`, `g_clear_pointer()`, `g_clear_handle_id()`, `g_clear_signal_handler()` when releasing
  struct fields, so pointers are never left dangling.
- No fixed-size buffers, no `strcpy`/`sprintf`/`strcat`; use `GString`, `g_strdup_printf`, `g_build_filename`.
- Every async call carries a `GCancellable`; callbacks check cancellation before touching anything that may
  have been freed, and hold a ref on every object they use.
- Code touching Nautilus' widget tree (highest crash risk, since cells are recycled while scrolling): never
  store raw widget pointers (use `GWeakRef` / `g_signal_connect_object()`); remove timers and handlers when a
  cell is unbound, recycled or destroyed; disconnect everything and free all state on shutdown.
- **Ownership comments:** every function that allocates, returns, stores or frees memory gets a one-line
  plain-English comment; every struct field holding a pointer says who frees it and when.

### 4.2 Testability

- Keep Nautilus types out of the core logic of a feature so it compiles into standalone test binaries
  (where sanitizers work cleanly). Only the entry/hook files may include `nautilus-extension.h`.
- Tests use `g_test`, registered in Meson. Include stress tests (repeat → cancel → redo cycles, caches filled
  past their limits, thousands of create/destroy cycles): leaks show up under repetition.
- Tests keep temporary files under the build dir, not `/tmp` (gnome-desktop's thumbnailer sandbox misbehaves
  there, §6.4), and pin `LC_ALL=en_US.utf8` for deterministic collation.

### 4.3 Safety tooling

`tools/check-safety.sh` runs everything and exits non-zero on **any** finding:

1. **Strict compile:** `-Wall -Wextra -Werror -Wformat=2 -Wnull-dereference -Wshadow -Wmissing-prototypes
   -Wstrict-prototypes`.
2. **GCC `-fanalyzer`** build.
3. **Clang static analyzer** (`scan-build --status-bugs`).
4. **ASan + LSan + UBSan** over `meson test`.
5. **Valgrind memcheck** over `meson test` (GLib's `/usr/share/glib-2.0/valgrind/glib.supp`), definite leaks
   fail.
6. **Coverage** (informational): lines never run by tests. Both static analyzers are weak on GObject code
   (`-fanalyzer` loses track after GObject type checks; Clang gives up around `g_autofree`), so steps 4–5
   are the real safety net and only cover lines the tests execute — keep coverage near 100 %.

Plus `tools/smoke-nautilus.sh`: a real, isolated Nautilus (own D-Bus session) with an ASan build of the
module. It fails on any sanitizer report that mentions our code or `libnautilus-utils.so` and ignores the
~5 MB of third-party exit-time leaks. Suppression files may only contain **third-party** entries, each with a
comment; never suppress a finding in our code.

The project owner doesn't read C: a feature is **not done** until `tools/check-safety.sh` passes with zero
findings and the smoke test is clean.

### 4.4 Performance rules

1. **The main thread only does** cheap lookups, queueing and widget/paintable updates. All I/O, decoding,
   scaling and drawing run in worker threads.
2. Nautilus calls the providers on the main thread: they must never block.
3. Measure before optimising, with the main-loop latency probe (a 16 ms timer that logs when it fires late)
   and per-stage benchmarks. Record numbers in this file (§6.5 is the model).
4. Writes to caches: temp file + rename, **no fsync** (fsync on the development drive — NTFS via `ntfs3` —
   blocked for > 300 s; a damaged cache file is detected, deleted and rebuilt instead).

### 4.5 Workflow

- Each feature is planned as a section in this file (behaviour spec, rules, constants, phases with
  acceptance criteria) **before** code is written, then built phase by phase.
- After each phase: run the tests and `tools/check-safety.sh`, record what was verified/changed and the safety
  summary in the feature's section, then stop for review.
- Design deviations get a numbered entry (`D1`, `D2`, …) in the feature's decision list.

---

## 5. Features & roadmap

| # | Feature | Dir | Status |
|---|---|---|---|
| 1 | Folder preview — Dolphin-style thumbnails on folder icons, cycling on hover; v2: stacked layout, custom folder SVGs, thumbnail style (§11) | `src/folder-preview/` | **v2 done** (2026-11-13), pending the owner's final check |
| 2 | Sidebar drives — usage bars on drive rows, OS drive named after the OS, network shares below a separator | `src/sidebar-drives/` | **v1 done** (2026-11-12), pending the owner's final check |
| 3 | Settings — "Nautilus Utils Settings" window from the main menu (per-feature on/off, bar colours, hide bars/labels, sliding eject), OS drive context menu | `src/settings/`, `src/common/` | **v1 done** (2026-11-12), pending the owner's final check |
| 4 | Folder views — every folder remembers its own view type and icon size, like Windows File Explorer | `src/folder-views/` | **v1 done** (2026-11-12), pending the owner's final check |
| 5 | Folder icons by name — every folder with a given name (e.g. `node_modules`) gets a chosen icon, as Files' own custom icon (§12) | `src/folder-icons/` | **v1 done** (2026-11-14), pending the owner's final check |
| 6 | Details pane — a pane right of the folder view with the selected item's preview and properties (media, image, PDF), toggled from the header bar (§13) | `src/details-pane/` | **v5 merged** (PR #8, 2026-11-15) |
| 7 | Git — status bar (branch, ↑/↓, push/pull/sync, Open in IDE), branches, Git columns, Git view in the details pane, Clone Repository… (§14) | `src/git/` | **v1 done** (2026-11-15), PR pending the owner's review |
| 8 | Copy dialog — Files' Paste / Paste Into Folder / Copy to… / Move to… and Ctrl+V run in our own copy process with a compact Windows-11-style progress window (pause, speed, time left, details, queue, verify, safe eject) (§15) | `src/copy-dialog/`, `src/copier/` | **v1 done** (2026-11-30), pending the owner's review of the look |

Open items:

- Folder preview: list view support; RPM changelog author is a placeholder; `rpmbuild` itself not yet run
  (`rpm-build` not installed — emulated, §6.5 Phase 7).

---

## 6. Feature 1 — Folder preview

Draws the first images / videos / album covers of each folder on its icon in the grid view and cycles
through the next ones while the pointer hovers, like Dolphin. Prefix `fp_`, log domain `folder-preview`.

### 6.1 Behaviour

#### 6.1.1 Which files count, and which are "first"

- Direct children only (no recursion). Skip hidden files (dot files + the folder's `.hidden` list), backup
  files (trailing `~`) and subdirectories.
- Classify by `g_content_type_guess (name)` (no content sniffing, no `stat`):
  `image/*` and `video/*` → eligible; `audio/*` → eligible **only if** a thumbnail can be produced (embedded
  cover art); everything else → excluded.
- Order: natural filename order (`g_utf8_collate_key_for_filename()`, matches Nautilus' "by name").
- "First" = the first `MAX_PREVIEW_FILES` eligible files in that order. No eligible files → plain icon.
- Only native `file://` locations (no network/MTP).

#### 6.1.2 Static display

- Frame 0 (first 4 files) is drawn on the front face of the theme folder icon: a 0.76 × 0.52 rectangle centred
  at (0.50, 0.615) of the icon, at the current zoom size.
- Dolphin-style photos: each thumbnail keeps its aspect ratio, has a white border and soft shadow, and is
  tilted up to ±`FRAME_MAX_TILT_DEG`. The tilt is a hash of the file URI, so it is identical across redraws,
  zoom levels and restarts.
- Layout by count (per frame): 1 → whole face; 2 → left/right halves; 3 → two on top + one centred below;
  4 → quarters. Photos fill up to 96 % of their section, centred; a transparent `FRAME_PAD` margin lets
  tilted corners poke slightly past the face.

#### 6.1.3 Hover

- Pointer enters the icon → every `HOVER_FRAME_MS` show the next frame (files 5–8, 9–12, …), wrapping to
  frame 0. Hover frames load lazily on first hover.
- ≤ 4 eligible files → nothing cycles. Pointer leaves → frame 0 immediately.
- Exactly one hover timer may be active in the whole process.

#### 6.1.4 Invalidation

- Cache key = folder URI + `time::modified` + `time::modified-usec`.
- Folders currently **on screen** are watched with a `GFileMonitor` (created on map, removed on
  unmap/rebind/destroy, events debounced 600 ms) — Nautilus does not re-call the info provider when a
  child is added (D15). Off-screen folders are never monitored.

### 6.2 Performance rules

1. Nothing on the main thread except hash lookups, queueing and setting the icon texture (§4.4).
2. The info provider returns `NAUTILUS_OPERATION_COMPLETE` immediately; it only does bookkeeping (D3).
3. Reuse Nautilus' freedesktop thumbnails first (`thumbnail::path`, `is-valid`, `thumbnailing-failed`),
   queried **only for the ≤ `SCAN_WINDOW` kept files** (D6).
4. Missing thumbnails are generated with `GnomeDesktopThumbnailFactory` into the shared
   `~/.cache/thumbnails/`, so Nautilus benefits too. Failed files get a failure record and are skipped.
5. Enumerate only `standard::name,display-name,type` (no `stat` per entry), synchronously inside a worker,
   checking cancellation every `ENUM_BATCH` entries (D7); keep only the best `SCAN_WINDOW` candidates.
6. Priority: folders whose icon is **mapped** are processed first; requests for icons scrolled out of view
   are cancelled.
7. Decode thumbnails with `gdk_texture_new_from_filename` (thread-safe, ~5× faster than gdk-pixbuf here, D9)
   and draw frames with cairo at device size.
8. Composite once per (folder, frame, size); keep `GdkTexture`s in a memory LRU bounded by `LRU_FOLDERS`
   **and** `CACHE_MAX_BYTES` (D13). Off-screen icons don't pin their textures.
9. Disk cache: `~/.cache/nautilus-utils/folder-preview/<CACHE_DISK_VERSION>/<sha1(uri)>/<sec>.<usec>-<px>-<frames>.png`,
   plus empty `<sec>.<usec>-none` markers for folders with nothing to preview (D11, D12). Frame 0 appears
   instantly on the next launch.
10. Workers: a dedicated pool of `WORKER_THREADS` at nice 19; when the queue empties, `malloc_trim(0)` at most
    every 2 s returns decoder memory.

### 6.3 Constants (`src/folder-preview/config.h`)

| Name | Value | Meaning |
|---|---|---|
| `PREVIEW_SLOTS` | 4 | Thumbnails shown at once (2×2) |
| `MAX_PREVIEW_FILES` | 16 | Max files per folder → up to 4 hover frames |
| `SCAN_WINDOW` | 32 | Candidates a scan returns (room to skip audio without art) |
| `HOVER_FRAME_MS` | 700 | Time each frame is shown while hovering |
| `WORKER_THREADS` | 2 | Max concurrent scan/thumbnail jobs |
| `ENUM_BATCH` | 200 | Entries enumerated between cancellation checks |
| `LRU_FOLDERS` | 256 | Folders kept in memory |
| `CACHE_MAX_BYTES` | 48 MB | Memory budget for frame textures |
| `FRAME_FACE_*` | 0.76 × 0.52 @ (0.50, 0.615) | Front-face rectangle on the folder icon |
| `FRAME_MAX_TILT_DEG` | 8 | Max photo tilt either way |
| `FRAME_PAD` | 0.10 | Transparent margin around the face in the frame texture |
| `CACHE_DISK_VERSION` | `v3` | Bump when the look of frames changes |

### 6.4 Decisions & findings

**Nautilus internals (verified on 51.1 / GTK 4.24.1)** — the grid is
`NautilusWindow > … > NautilusFilesView > … > NautilusGridView > … > GtkGridView`. One cell:
`GtkListItemWidget > NautilusGridCell (NautilusViewCell; props view, item, icon-size, position)` containing
`NautilusImage` (props `source: GFile`, `size`, `fallback: GdkPaintable`) — a custom widget, not a
`GtkPicture`. Cell → file: `NautilusGridCell.item` → `NautilusViewItem.file` (implements
`NautilusFileInfo`) → `nautilus_file_info_get_uri()`. GtkGridView keeps ~640 cells alive in a 5000-item
folder while ~30 are mapped. Zoom sizes 64 / 96 / 168 / 256 px. List view uses `GtkColumnView` (not
targeted).

| # | Decision |
|---|---|
| D1 | The 4.x info-provider method is `update_file_info` (not `update_file_info_full`). |
| D2 | No custom audio thumbnailer: Fedora's `gst-audio-thumbnailer` (`gst-thumbnailers`) extracts embedded cover art and fails without it. |
| D3 | `update_file_info` runs for **every** folder up front, so it is not a visibility signal. Scans are requested by `view_hook.c` for **mapped** cells; `info_provider.c` does bookkeeping only. |
| D4 | Icon override = `NautilusImage` `source = NULL` + `fallback = <frame texture>`, re-applied after `notify::source/fallback/size` (Nautilus resets them on bind, rebind and every zoom). |
| D5 | `NautilusFileInfo` has no mtime getter; the scanner reads the folder mtime itself. |
| D6 | No `thumbnail::*` attributes in the enumeration (10k files: 48–57 ms without vs 156–231 ms with); queried only for kept files. |
| D7 | Sync `g_file_enumerator_next_file()` inside a worker (no sync `next_files` exists; async would run filtering on the main thread). |
| D8 | Scan window (32) > 16, so audio without art can be skipped without rescanning; re-enumerate with a 4× bound if still short. |
| D9 | Decode with GTK texture loaders, not gdk-pixbuf (0.8–0.9 ms vs 3.2–4.6 ms per 256 px thumbnail). |
| D10 | The frame contains only the photos; `folder_paintable.c` draws it over the theme folder icon. |
| D11 | Disk cache: one directory per folder (cheap stale-file cleanup), frame count in the file name. |
| D12 | "Nothing to preview" markers, so folders without media aren't re-enumerated on every launch. |
| D13 | Memory LRU has a byte budget as well as a folder count (a 256 px HiDPI frame is ~1 MB). |
| D14 | No fsync on cache writes (§4.4 rule 4). |
| D15 | `GFileMonitor` on on-screen folders only (Nautilus didn't re-call the provider when an image was added). |
| D16 | After a zoom, the old size is shown scaled until the new frame is built (otherwise ~1–2 s of plain icons). |
| D17 | Dolphin look (owner request): aspect ratio kept, tilted photos, layout by count (§6.1.2). |
| D18 | Scanner computes hidden/backup/content type from the name itself: requesting them made GLib `stat()` every entry (2 000 entries: 2.6 → 9.4 ms). An empty `x.png` becomes a candidate whose thumbnail fails — same end result. |

**Other findings**

- `g_utf8_collate_key_for_filename` follows `LC_COLLATE` only after `setlocale (LC_ALL, "")` (Nautilus/GTK
  call it; tests must too).
- With the thumbnail cache under `/tmp`, gnome-desktop 51.0's bubblewrap sandbox fails to clean up its work
  dir and prints garbage in its warning (its bug, not ours). Real users' cache is `~/.cache`.
- A thumbnailer failure record is honoured by gnome-desktop for both us and Nautilus, so a file is excluded
  until it changes (`is-valid` goes FALSE and it comes back).
- Thread priority: Linux `setpriority (PRIO_PROCESS, 0, …)` affects only the calling thread, so the pool is
  `exclusive` (GLib's shared threads, which Nautilus also uses, are never re-niced).

### 6.5 Phases & results (v1, all done)

| Phase | Acceptance | Result |
|---|---|---|
| 0 Spike | Widget-hook approach proven feasible | ✅ |
| 1 Skeleton | Module loads/unloads cleanly, logs folder URIs, safety script works | ✅ |
| 2 Scanner | Natural order, filtering, top-N; a 10k-file scan never blocks the main loop (16 ms probe) | ✅ |
| 3 Thumbnails | Mixed folder → only images, videos and mp3 with art, in natural order | ✅ |
| 4 Composite & cache | Second launch loads frame 0 from disk without decoding thumbnails | ✅ |
| 5 View hook | Previews, hover cycling, zoom redraw, no mix-ups while scrolling fast; graceful failure | ✅ (`verify`: 0 wrong) |
| 6 Performance | See below | ✅ |
| 7 Packaging | RPM spec, tarball, README | ✅ (build emulated with Fedora optflags + `-Werror`: 0 warnings) |

Phase 6 targets (benchmark tree: 500 folders, ~517 000 files; optimised build; 8 CPUs; thumbnails cached):

| Target | Result |
|---|---|
| No main-loop stall > 16 ms attributable to us | Max callback 0.6 ms; stall rate = Nautilus alone |
| Cold open: frame 0 for visible folders ≤ 1 s | 30 visible: p50 235 ms, max 679 ms |
| Warm reopen instant (disk cache) | p50 27 ms, max 44 ms |
| RSS growth after 1 000 folder previews < 100 MB | 51 MB (Nautilus + Python alone: ~52 MB) |
| No wrong previews | 0 in every run |

nautilus-python extensions, when installed, cause stalls up to ~0.5 s while scrolling large folders with or
without this extension (GIL).

---

## 7. Instructions for Claude Code

- Language: **C11**, GLib/GObject style. Build: Meson + Ninja, `-Werror` in dev builds.
- Follow §2–§4 for every feature. Keep unsupported Nautilus-internals code in one file per feature.
- Never block the main thread. If a function might do I/O, it runs in a worker.
- Verify every API against installed headers; record anything uncertain here instead of guessing.
- Never mark a phase done while `tools/check-safety.sh` reports anything, and never "fix" a finding by
  suppressing it in our own code.
- New feature: add its section to this file (§6 is the template) and its row to §5, get it approved, then
  build it phase by phase (§4.5).

---

## 8. Feature 2 — Sidebar drives

Turns the drive rows of the Nautilus sidebar into Dolphin/GNOME-Disks-style rows with a usage bar and free
space, names the OS drive after the installed OS, and lists connected network shares below a separator.
Prefix `sd_`, log domain `sidebar-drives`, branch `dev-side-bar-drives`.

### 8.1 Behaviour

#### 8.1.1 Layout

```
  …bookmarks (Documents, Music, …, Development)
  ───────────────────────────────────────────────  existing separator (unchanged)
  [icon] Fedora Linux 45 (Workstation Edition)        OS drive (no eject)
         ███░░░░░░░░░░░░░░░░░░
         445.7 GB free of 497.3 GB
  [icon] Personal Drive                          ⏏
         █████████████░░░░░░░
         803.2 GB free of 1.0 TB
  [icon] User Drive                              ⏏
         ░░░░░░░░░░░░░░░░░░░░
         500.0 GB free of 500.1 GB
  ───────────────────────────────────────────────  new separator, same look as the existing one
  [icon] share on nas.local                      ⏏    network shares (only if any are mounted)
         ██████░░░░░░░░░░░░░░
         1.2 TB free of 3.6 TB
```

- **Local drive rows** (every mount the sidebar already lists in its devices section): name on the first
  line, a thin usage bar below it, and `"<free> free of <size>"` as a caption below the bar. Eject button,
  icon, click, right-click menu and drag-and-drop behave exactly as before.
- **OS drive**: the mount holding `/`. Its label is the OS's pretty name
  (`g_get_os_info (G_OS_INFO_KEY_PRETTY_NAME)`, e.g. "Fedora Linux 45 (Workstation Edition)"), falling back
  to "Computer" if unavailable; ellipsised at the end if too long (tooltip shows the full name). It is the
  **first** drive row; clicking opens `/` (S5). No eject button. Nautilus has no row for `/`, so it is our
  own row (§8.6). Nautilus' own "Computer" row (Computer view) stays where it is, untouched.
- Order: OS drive, then the other local drives in Nautilus' order (Personal Drive, User Drive).
- **Network shares**: mounted network locations only (SMB, SFTP, NFS, WebDAV, …; i.e. mounts that are not
  native/local). They appear under a separator styled like the existing one; separator and section are
  hidden when nothing is mounted. Same row layout; usage bar and caption only when the server reports a
  size, otherwise just the name. Unmount button as Nautilus provides it.
- Sizes: `g_format_size()` (one decimal, SI units: "445.7 GB free of 497.3 GB").
- Bar colour: accent colour normally; warning colour at ≥ 90 % full, error colour at ≥ 95 %
  (`GtkLevelBar` offsets, theme colours only).

#### 8.1.2 Updating

- Rows update when Nautilus rebuilds the sidebar (mount/unmount, bookmarks changed) — the hook re-applies
  after every rebuild.
- Free space refreshes: when a window gains focus, after a file operation finishes in Nautilus (if a
  signal is available, Phase 0), and every `SD_REFRESH_S` while a window is visible. Never per keystroke or
  per file.
- Local queries: `g_file_query_filesystem_info_async` (`filesystem::size,free`); never on the main thread.
- Network queries: same call with a `GCancellable` and an `SD_NET_TIMEOUT_MS` timeout; a slow or dead
  server keeps its last known values (or name only) and is retried at the next refresh, never more than one
  query in flight per mount.

#### 8.1.3 Look & accessibility (GNOME HIG, libadwaita)

- Bar: `GtkLevelBar` in continuous mode, 4 px high, rounded, inset under the label (aligned with the text,
  not the icon), as in images 1–3. Caption: `.caption` + `.dim-label`. All colours from libadwaita CSS
  variables (`var(--accent-bg-color)`, `var(--warning-bg-color)`, `var(--error-bg-color)`) so light/dark
  and high-contrast themes work; GTK4 CSS syntax only.
- Rows get taller (two extra lines); the row height must stay consistent between drive rows.
- Accessibility: the row's accessible description is the caption text; the level bar has an accessible
  label ("Disk usage") and value. Keyboard navigation unchanged.

#### 8.1.4 Graceful failure

- All Nautilus-internals code lives in `src/sidebar-drives/sidebar_hook.c`. If `NautilusSidebar` /
  `NautilusSidebarRow` or the properties we rely on aren't found, log one warning and leave the sidebar
  untouched. Folder preview keeps working independently.

### 8.2 Rules

1. Main thread only: widget changes and cheap lookups (§4.4). Filesystem queries are async GIO calls.
2. Never keep raw pointers to sidebar rows (Nautilus destroys and recreates them on every rebuild): use
   `g_signal_connect_object` / `GWeakRef` and per-row data via `g_object_set_data_full`.
3. Never change Nautilus' own row actions; only add children/CSS and reorder/relabel as verified in Phase 0.
4. Size math and text formatting live in a Nautilus-free core (`drive_info.c`) with unit tests.

### 8.3 Constants (`src/sidebar-drives/config.h`)

| Name | Value | Meaning |
|---|---|---|
| `SD_REFRESH_S` | 60 | Periodic free-space refresh while a window is visible |
| `SD_NET_TIMEOUT_MS` | 3000 | Give up on a network size query after this |
| `SD_WARN_FRACTION` | 0.90 | Bar turns warning colour at this fill level |
| `SD_FULL_FRACTION` | 0.95 | Bar turns error colour at this fill level |
| `SD_BAR_HEIGHT_PX` | 4 | Usage bar height |

### 8.4 Decisions (owner, 2026-11-11)

| # | Decision |
|---|---|
| S1 | Network section lists **mounted shares only** (no saved-but-disconnected servers). |
| S2 | Network rows show usage when the server reports it, else name only. |
| S3 | Size text uses `g_format_size` (one decimal), as in image 3. |
| S4 | The OS drive is named after the OS (`PRETTY_NAME`), not "Computer". |
| S6 | Network shares = our own rows in our own list below a separator under the local drives; Nautilus' rows for them hidden. Click opens, eject goes through Nautilus' hidden row. No right-click menu / file drop on these rows (owner accepted, 2026-11-12). |
| S5 | OS drive = our own row directly above Personal Drive; clicking opens `/`. Nautilus' "Computer" row is **never altered** (owner correction 2026-11-11: "Computer" in the request only referred to the OS drive's name in the screenshot). |

### 8.5 Phases

| Phase | Work | Acceptance |
|---|---|---|
| 0 Spike | Throwaway probe (not built by Meson): dump the `NautilusSidebar` widget tree and `NautilusSidebarRow` properties (label, mount/volume/drive, uri, section type, eject button); find how rows map to mounts; whether `/` is listed; how the existing separator is drawn; what triggers rebuilds; whether rows can get extra children and be reordered without breaking activation/DnD/context menus. Record findings + screenshots here. | Every question answered; if the sidebar can't be modified safely, stop and report. |
| 1 Core | `drive_info.c`: OS name, mount classification (OS / local / network), async size query with timeout + cancellation, caption text, fill level → state. Unit tests incl. fake slow mounts. | Tests + `check-safety.sh` pass. |
| 2 Local rows | `sidebar_hook.c`: usage bar + caption on local drive rows, OS row first and renamed, re-apply on rebuild, CSS. | Matches images 1–3 in light and dark; activation, eject, DnD, context menu unchanged; graceful failure. |
| 3 Network | Separator + network section, timeout handling, unmount. | A mounted SMB/SFTP share appears below the separator; a dead server never stalls Nautilus (16 ms probe). |
| 4 Refresh & hardening | Focus/timer refresh, smoke-test coverage (extend `tools/smoke-nautilus.sh`), safety run. | `check-safety.sh` + smoke test PASS; no main-loop stall > 16 ms attributable to us. |
| 5 Docs | README feature section, screenshots. | — |

### 8.6 Phase 0 findings (2026-11-11, Nautilus 51.1 / GTK 4.24.1)

Method: throwaway probe module loaded into an isolated Nautilus (own D-Bus session, own `XDG_CONFIG_HOME`
with a copy of the bookmarks, so rebuilds can be triggered without touching the real ones). Not in the repo.

**Structure.** `NautilusWindow > … > AdwToolbarView > NautilusSidebar (css placessidebar) > GtkScrolledWindow
> GtkViewport > GtkBox.navigation-sidebar` containing:
1. `GtkListBox` #1 — only the **Computer** row (`uri computer:///`, opens Nautilus 51's Computer view, which
   already shows "Fedora Linux 45 (Workstation…)" with a usage bar = the owner's images 2–3).
2. a hidden `GtkSeparator`.
3. `GtkListBox` #2 — Home, Recent, Starred, Network, Trash, (hidden "New bookmark"), bookmarks, mounts.
   It has a **sort function** (by row type/section) and a **header function**: section separators are
   `GtkSeparator` row headers (on the first bookmark and the first mount row).

**Rows** (`NautilusSidebarRow < GtkListBoxRow`): properties `label` (writable, updates the UI),
`tooltip`, `start-icon`, `end-icon`, `ejectable`, `eject-tooltip`, `uri`, `file` (**read-only**),
`drive`/`volume`/`mount` (Personal/User Drive: `GProxyDrive`/`GProxyVolume`/`GProxyMount`),
`section-type` (`NautilusSidebarSectionType`: INVALID, DEFAULT_LOCATIONS, BOOKMARKS, CLOUD, MOUNTS),
`place-type` (`NautilusSidebarRowType`: INVALID, BUILT_IN, EXTERNAL_MOUNT, INTERNAL_MOUNT, NEW_BOOKMARK,
BOOKMARK, BOOKMARK_PLACEHOLDER), `order-index`, `sidebar`. Content: `GtkRevealer > GtkBox.horizontal >
[GtkImage start, GtkLabel, GtkImage end (hidden), GtkButton.sidebar-button eject, AdwSpinner]`.
`/` has **no** row (only the Computer view row). No section exists for network mounts yet (unverified until
a network share is mounted).

**Signals.** `NautilusSidebar`: `mount`, `unmount`, `drag-action-requested`, `drag-action-ask`,
`drag-perform-drop`. Rows: none of their own.

**Modifying rows.**
- Wrapping the row's `GtkLabel` in a vertical box with a `GtkLevelBar` + caption works: the row grows, icon
  and eject button stay aligned. ✅
- **Every rebuild** (e.g. a bookmark change) recreates **all** rows of list #2, so decorations must be
  re-applied after each rebuild (detect: rows without our marker). ✅ (expected, §8.1.2)
- Activation via `row-activated` on a real row works (moved Computer row opened the Computer view). ✅

**Event handling** (`gtk_widget_observe_controllers`): `NautilusSidebar` — `GtkGestureLongPress`;
list #2 — `GtkDropTarget` (formats `NautilusSidebarRow`, `GdkFileList`), `GtkEventControllerKey`,
`GtkGestureClick` (button 1), shortcuts; each Nautilus-created row — `GtkGestureDrag` (button 1, bookmark
reordering) and `GtkGestureClick` (all buttons: activation, middle-click, right-click menu); eject button —
its own click gesture. Controllers are added by Nautilus when it creates a row, so a row created by us has
**none**.

**Sorting & headers.** List #2's sort function orders mount rows by **label** (`order-index` has no effect
on them; values < 0 are rejected). The header function puts the section separator on the first row of the
mounts section, recomputed by `gtk_list_box_invalidate_headers`.

**OS drive row — chosen design (owner, S5; the first version hid the Computer row and opened the Computer
view — that was a misreading of the request and was reverted, see §8.7):**
- Nautilus' Computer row is left alone.
- Insert our own `NautilusSidebarRow` into list #2: `uri file:///`, `section-type MOUNTS`,
  `place-type INTERNAL_MOUNT`, `ejectable FALSE`, **`label ""`** so the sort puts it first among the
  mounts; Nautilus' `GtkLabel` hidden and our own label shows the OS name (tooltip + accessible label too);
  `activatable FALSE` so the list never hands it to Nautilus' activation code.
- Clicks/Enter on our row (our own gesture + key controller, claiming the event) open `/` via Nautilus'
  `slot.open-location` action (string URI; resolved by the window for its active slot). ✅ (Probe note:
  emitting `row-activated` on a row that isn't selected makes Nautilus log
  `g_object_get: assertion 'G_IS_OBJECT (object)' failed`.)
- Result: separator above our row, then Personal Drive, User Drive; survives rebuilds by re-applying. ✅
- Selection highlight: see Phase 2 results (§8.7) — driven by the window's real location.
- Rejected: moving Nautilus' Computer row (Nautilus re-adds it on rebuild); our row with `file` (read-only);
  forwarding clicks to the Computer row (opens the Computer view, not `/`).

**Still to verify** (need real input or a real mount — Phase 2/3 acceptance, manual by the owner):
right-click and drag-and-drop onto our row (our row's gesture claims clicks; a refusing `GtkDropTarget` on
it), and how mounted **network shares** appear (section/place type, separator) — requires a mounted share;
**deferred to Phase 3** by the owner (tested with a share the owner mounts).

**Phase 0 status: done** (2026-11-11), network-share item deferred to Phase 3.

### 8.7 Phase results

**Phase 1 — Core (done 2026-11-11).** `src/sidebar-drives/drive_info.c` (Nautilus- and GTK-free):
`sd_os_name` (`g_get_os_info` PRETTY_NAME, fallback "Computer"), `sd_classify` (network = not native **or**
`filesystem::remote`, which also covers kernel NFS/CIFS mounts), `sd_fill_fraction`/`sd_fill_state`
(thresholds §8.3), `sd_usage_text` (`g_format_size`: no-break space before "GB"/"TB", plain space before
"bytes"), and `sd_query_usage_async` (`filesystem::size,free,type,remote`). The timeout returns
`G_IO_ERROR_TIMED_OUT` on time **even if the backend ignores cancellation** (a dead server); the late result is
dropped; the caller's cancellable gives `G_IO_ERROR_CANCELLED`.
Tests: `tests/sidebar-drives/test-drive-info.c`, 12 tests, incl. a fake slow `GFile` (honouring or ignoring
cancellation) and a 300-round stress test. Safety: strict, `-fanalyzer`, scan-build, ASan+UBSan, valgrind
all PASS; coverage 95.9 % (never run: the "Computer" fallback, and a defensive timer cleanup).
Lesson: tests that run under valgrind must not depend on tight wall-clock limits (first run timed out a real
query under valgrind load; the real-query test now has no timeout and timing checks have wide margins).

**Phase 2 — Local rows (done 2026-11-11, pending the owner's manual checks).** `sidebar_hook.c` +
`sidebar_drives.c`, registered in `src/extension.c`. Discovery: emission hook on `GtkWidget::map` (sees the
sidebar and every row Nautilus recreates), `apply()` coalesced in a high-priority idle and idempotent.
Drive rows: Nautilus' label moved into a vertical box with a `GtkLevelBar` (GTK's low/high/full offsets
removed; our `.sd-warning`/`.sd-full` classes) and a `.caption.dim-label`; size queried with
`sd_query_usage_async`. OS row as designed in §8.6 (own click/key controllers opening `/` via `slot.open-location`,
refusing drop target). CSS via one `GtkCssProvider` per display, libadwaita variables only.

Findings while building it (Nautilus 51.1):
- Nautilus keeps **one selected row across all its lists**: selecting our row makes it unselect the Computer
  row, so the highlight can't be mirrored from that row's selection.
- `NautilusSidebar:location` is only set by Nautilus when it activates a row and becomes NULL after a
  rebuild; while it is NULL Nautilus **unselects any row we select**. The window's real location is
  `NautilusWindow:active-slot` → `NautilusWindowSlot:location` (notifies on change).
- Design: our row is highlighted exactly while the active slot's location is `/`; after a rebuild we
  first give the sidebar its location back, then select; plus one re-check 150 ms after a rebuild
  (Nautilus clears the selection in several steps).
- The debug screenshot only works while a folder grid is shown (Nautilus 51's Home is not a grid).

Verified in an isolated Nautilus with the debug driver (`sd-dump`, `sd-click-os`, `sd-open-home`):
layout and separator; Computer row visible and untouched; click → `/` + highlight; Home → highlight cleared; highlight kept across
rebuilds; no wrong navigation; light and dark theme with accent colour; `SD_DEBUG_BREAK=types|props` → one
warning, stock sidebar, folder preview unaffected. Safety: all `check-safety.sh` steps PASS; unit-test
coverage of `sidebar_hook.c` is low (5.8 %) as it only runs inside Nautilus — covered by the smoke test.
Still manual (owner): right-click and drag-and-drop on the OS row, clicking/ejecting the drives.

Owner review (2026-11-11): layout, bars and behaviour confirmed ("looks amazing"), but the Computer row must
never be altered and the OS row must open `/` — the first version hid Computer and opened the Computer view
(misread request). Fixed: Computer row untouched, OS row opens `/` through `slot.open-location`, highlight
follows the window location `/`. Re-verified with the debug driver; tests and `check-safety.sh` re-run.

### 8.8 Phase 3 — Network shares

Findings (Nautilus 51.1, owner's `smb://media-server.local/mediadrive/` mounted):
- Mounted shares **are** in Nautilus' sidebar, as mount rows (`section MOUNTS`, `place EXTERNAL_MOUNT`).
  Shares that aren't mounted are not listed (S1 keeps it that way).
- Measured sort order within the mounts section: **place type first** (EXTERNAL 2 before INTERNAL 3), then
  `g_utf8_collate` on the label. So shares (and USB sticks) always sort above internal drives.
- `section-type` is construct-only (setting it later logs a GLib warning); the header (separator) function
  only separates sections. Nautilus' own rows can therefore not be re-sorted or separated → S6.

Design (S6): Nautilus' row of every network share is hidden (`sd-net-hidden`, restored on detach); our own
`GtkListBox` (CSS classes copied from Nautilus' list) and a `GtkSeparator` (margins/classes copied from
Nautilus' row-header separators) are inserted into the sidebar's box right after Nautilus' list. Our rows
mimic Nautilus' (`row > revealer.sidebar-revealer > box`, spacing and per-widget margins copied) with name,
usage bar, caption and an eject button. Network = not native, or `filesystem::remote` (kernel NFS/CIFS:
detected when its size query returns, then moved). Reconciled after every rebuild (mount/unmount). Click →
`slot.open-location`; eject → `clicked` on the hidden Nautilus row's eject button (Nautilus' own unmount
path). Highlight follows the window location like the OS row. The list is hidden when no share is mounted.

Spacing (owner review): our separator sits between two lists, so Nautilus' list bottom padding, the box
spacing and our list's top padding added up (12 px above and below, vs 8 px / 6 px for Nautilus' own
separators, measured). Fixed with CSS on our widgets only: `list.sd-net-list { padding-top: 0 }` and
`separator.sd-net-separator { margin-top: 2px }` (a CSS margin replaces the theme's, it doesn't add) →
8 px / 6 px, identical to the native separators.

Oddity: a themed `GIcon` with drive names (e.g. `drive-harddisk-symbolic`, from Nautilus' row or from
`g_mount_get_symbolic_icon`) rendered **blank** in our row, while `folder-remote-symbolic` renders; network
rows therefore always use `folder-remote-symbolic`. Root cause not found (only reproducible with a faked
local disk; real shares use that icon anyway).

Test aid (debug builds only): `SD_DEBUG_FAKE_NETWORK=<label>` treats that local drive as a share;
debug commands `sd-click-net`, `sd-dump` (network section). Never test eject with a faked share (it would
unmount the real disk). Verified: separator + list below the local drives, bar/caption, click opens it and
highlights, highlight moves to the OS row on `/`, kept across rebuilds, no warnings; light/dark.
Still manual (owner, real share): appearance, click, eject/unmount, unmount from elsewhere removes the row,
a slow/unreachable server never freezes Files.

### 8.9 Phase 4 — Refresh & hardening, Phase 5 — Docs (2026-11-12)

- Free-space refresh: on `notify::is-active` of the window (focus) and every `SD_REFRESH_S` (60 s) while the
  sidebar is mapped; refreshes closer than 2 s are skipped; a row never has more than one query in flight.
  Verified: a 2 GB file on `/` → OS row 445.7 → 443.5 GB free after a refresh (btrfs releases deleted space
  with a delay; the value always matches `statvfs`).
- Slow/dead servers: every query is async with a 3 s timeout that returns even if the backend ignores
  cancellation (Phase 1 tests); a failed refresh keeps the last known values instead of hiding the bar.
  Clicking a share hands navigation to Nautilus (its behaviour for unreachable servers is its own).
- Smoke test: `tools/smoke-nautilus.sh` now also drives the sidebar under ASan (`sidebar_round`: OS row,
  Home, network row, refresh, back to the test folder, plus random rounds), fails on `sidebar-drives`
  warnings and if the OS row never appears; `SMOKE_FAKE_NETWORK=<label>` exercises the network list.
  Debug commands added: `sd-refresh`, `sd-open <uri>`.
  Result (120 s, `SMOKE_FAKE_NETWORK="User Drive"`): PASS — 45 sidebar steps, 15 sidebar self-dumps,
  0 wrong previews, no sanitizer report mentioning our code.
- Final `check-safety.sh`: strict, `-fanalyzer`, scan-build, ASan+UBSan, valgrind all PASS; 9/9 test suites.
  Unit-test coverage: `drive_info.c` 95.9 %, `sidebar_hook.c` 3.8 % (runs only inside Nautilus → smoke test).
- Docs: README "Sidebar drives" section (behaviour, limitations, debug/smoke usage, layout table) and the
  RPM description.

---

## 9. Feature 3 — Settings (and sidebar-drives v2)

A "Nautilus Utils Settings" window, opened from Nautilus' main menu, with one tab per feature. Every tab
can switch its feature on or off; the Sidebar drives tab also controls the bar colour, what the drive rows
show and a sliding eject button. Also adds a right-click menu to the OS drive row. Prefix `nu_` (shared
settings core) / `st_` (window + menu hook), log domain `settings`, branch `dev-settings`.

### 9.1 Behaviour

#### 9.1.1 Menu entry

Nautilus' main (hamburger) menu gets one entry, **"Nautilus Utils Settings"**, directly above
"Preferences", in its own section so a separator sits below it (and the existing separator above it):

```
  Undo Trash / Redo
  ─────────────────────────
  Nautilus Utils Settings      ← new
  ─────────────────────────    ← new
  Preferences
  Keyboard Shortcuts / Help / About Files
```

No other menu item is changed, moved or hidden. If the menu can't be found, log one warning and skip the
entry (the features keep working with their stored settings).

#### 9.1.2 Settings window (GNOME HIG, libadwaita)

An `AdwDialog` presented over the Nautilus window it was opened from: an `AdwNavigationSplitView` with an
`AdwViewSwitcherSidebar` (one row per feature) beside the selected feature's `AdwPreferencesPage` (titled
after it), and an **Apply** button (`.suggested-action`) at the end of the page's header bar (owner, 2026-11-14;
was a header-bar view switcher beside Apply). Below 600 sp the
split view collapses: the sidebar becomes a list page and picking a row opens that feature's page. Controls only change a pending copy of the
settings (GSettings in delay-apply mode, `g_settings_delay`); **Apply** writes them
(`g_settings_apply`) and every open Nautilus window then updates live (no restart). Apply is insensitive
until something has changed (`has-unapplied`). Closing the dialog with unapplied changes discards them
(`g_settings_revert`). One dialog at a time per window (N5).

**Tab "Folder Preview"**
- Group "Folder Preview": switch row **"Show previews on folder icons"** (feature on/off).

**Tab "Sidebar Drives"**
- Group "Sidebar Drives": switch row **"Enhanced drive rows"** (feature on/off). Off = the stock Nautilus
  sidebar (no OS row, no bars, network shares back in Nautilus' own list). All other rows on this tab are
  insensitive while it is off.
- Group "Usage Bar":
  - Combo row **"Bar Colour"**: *Accent Colour* (follows the GNOME accent colour, live) / *Custom Colour* /
    *Gradient*.
  - **"Colour"** (`GtkColorDialogButton`), visible only for *Custom Colour*.
  - **"Start Colour"** and **"End Colour"**, visible only for *Gradient*: a two-point linear gradient,
    left → right, stretched across the **filled part** of the bar (N2).
  - Switch **"Show Usage Bars"**, switch **"Show Size Labels"** (the "x free of y" caption). Both off →
    drive rows go back to one line (name only), still in our order with the OS row.
- Group "Eject Button": switch **"Slide In on Hover"** (§9.1.4).

Every row has an accessible label; the dialog is fully keyboard-usable; light/dark/high-contrast follow the
system.

#### 9.1.3 OS drive context menu

Right-click (and long-press / Menu key) on the OS drive row opens a popover menu styled like Nautilus'
drive menu, without Unmount/Format and their separator:

```
  Open
  Open in New Tab
  Open in New Window
  ─────────────────
  Properties
```

All act on `/`. Network share rows keep no menu (S6 unchanged). Implementation: Nautilus' own menu (N6, §9.6).

#### 9.1.4 Sliding eject button (when "Slide In on Hover" is on)

- The eject button of every ejectable drive row (local and network) is hidden; the row's text, bar and
  caption take the **full width of the row**, exactly like the OS row.
- When the pointer is over the row **or the row has keyboard focus**, the button slides in from the right
  edge, over the content (no reflow). Under it, the row content fades out through a **gradient mask** whose
  width equals the button plus its padding (as planned), widened by the owner by 32 px
  (`SD_EJECT_FADE_EXTRA_PX`): full opacity at the mask's left edge, transparent from its middle to the
  right edge (§9.7 Phase 6). Pointer leaves / focus lost → slides out, mask goes away. Animation ~200 ms, ease-out; disabled when
  GTK's "enable-animations" is off (instant show/hide).
- The mask fades the content itself (not a painted colour), so it works on every row background (normal,
  hover, selected, light, dark).
- Off → today's layout (button always visible, bars end before it).

#### 9.1.5 Bar colours

- *Accent Colour*: `var(--accent-bg-color)`, follows accent changes live.
- *Custom Colour* / *Gradient*: the chosen colours; stored as `#rrggbb`.
- Warning (≥ 90 %) / error (≥ 95 %) colours apply **only with Accent Colour**; a custom colour or gradient
  is always shown as chosen (N3).

### 9.2 Rules

1. All §4 rules. The settings window and menu entry only exist on the main thread; no I/O in them except
   GSettings (dconf, async by design).
2. Nautilus-internals code stays in one file per feature: menu injection in `src/settings/menu_hook.c`,
   everything sidebar-related in `src/sidebar-drives/sidebar_hook.c`, folder preview in `view_hook.c`.
3. Settings live in **GSettings**, schema `io.github.zyrotec.NautilusUtils` (installed by Meson/RPM).
   If the schema isn't installed, log one warning and run with the built-in defaults (= today's behaviour).
   A shared, Nautilus-free wrapper `src/common/nu_settings.c` (first shared code, §3) gives typed getters +
   change notifications and is unit-tested.
4. Turning a feature off must fully undo its changes on open windows (folder icons back to stock, sidebar
   rows restored, our rows/CSS removed) and stop its timers/monitors; turning it on re-applies. Repeated
   toggling must not leak (stress test + smoke test).
5. Never alter Nautilus' existing UI beyond what is listed here (menu: one added section).

### 9.3 Settings keys (defaults = current behaviour)

| Key | Type | Default |
|---|---|---|
| `folder-preview-enabled` | b | true |
| `sidebar-drives-enabled` | b | true |
| `bar-colour-mode` | enum accent / custom / gradient | accent |
| `bar-colour` | s `#rrggbb` | `#3584e4` |
| `bar-gradient-start` / `bar-gradient-end` | s `#rrggbb` | `#3584e4` / `#9141ac` |
| `show-usage-bars` | b | true |
| `show-size-labels` | b | true |
| `eject-slide` | b | false |

Constants: `SD_EJECT_SLIDE_MS` 200, `SD_EJECT_FADE_EXTRA_PX` 32 (fade = button + padding + 32 px, owner
2026-11-12).

### 9.4 Decisions (owner, 2026-11-12)

| # | Decision |
|---|---|
| N1 | Eject button slides in on **hover or keyboard focus**. |
| N2 | Gradient spans the **filled part** of the bar (every bar shows the whole gradient). |
| N3 | Warning/error colours are **dropped** for Custom/Gradient, **kept** for Accent Colour (owner confirmed). |
| N5 | The dialog has an **Apply** button; controls change nothing until it is pressed; closing without Apply discards. |
| N6 | OS drive menu = **Nautilus' own row menu**, opened for our row via the sidebar's long-press gesture (§9.6); no menu code of our own. |
| N4 | OS drive menu: Open / Open in New Tab / Open in New Window / — / Properties. Network rows: no menu. |

### 9.5 Phases

| Phase | Work | Acceptance |
|---|---|---|
| 0 Spike | Probe (not built): how Nautilus builds its main menu (`GtkMenuButton` → `GMenuModel`, mutable?), insert a section above Preferences + our own action group; how Nautilus opens a location in a new tab / window and shows Properties (window/slot actions, else the public `org.freedesktop.FileManager1.ShowItemProperties` D-Bus call); right-click popover on our OS row; eject button moved into a `GtkOverlay` over the row content while keeping Nautilus' click handling; content mask via `gtk_snapshot_push_mask` in a small container widget; live undo of folder preview and sidebar drives. | Every question answered and recorded here; anything infeasible reported before building. |
| 1 Settings core | Schema + Meson install, `nu_settings.c` (typed getters, colour parsing/validation, change signals), unit tests. | Tests + `check-safety.sh` pass. |
| 2 Window + menu | Dialog with both tabs bound to a delayed GSettings, Apply button; menu entry + separator. | Entry above Preferences with separator below; nothing changes before Apply; Apply persists across restarts; close discards; light/dark. |
| 3 Feature toggles | Live on/off for folder preview and sidebar drives, full undo. | Toggle 50× in the smoke test without leaks/warnings; stock UI restored when off. |
| 4 OS row menu | Popover menu, actions on `/`. | All four items work; Computer row and other rows unchanged. |
| 5 Bar options | Colour modes (accent/custom/gradient), hide bars/labels. | Matches spec in light/dark; changes live. |
| 6 Eject slide | Hidden eject button, slide + gradient mask, full-width bars, focus support, reduced motion. | Works on local and network rows; eject still unmounts; no reflow; 16 ms probe clean. |
| 7 Hardening & docs | Smoke-test coverage for settings changes, `check-safety.sh`, README section + RPM (schema install). | All PASS. |

### 9.6 Phase 0 findings (2026-11-12, Nautilus 51.1 / GTK 4.24.1 / libadwaita 1.10)

Method: Nautilus 51.1 source read for reference (not vendored); throwaway probe `LD_PRELOAD`ed into an
isolated Nautilus (own D-Bus session) alongside the real module, rendering widgets to PNG. No eject was
ever pressed. Not in the repo.

**Main menu.** Defined in `nautilus-window.blp` as `menu app_menu` (template child, so **one `GMenu` per
window**), set on the header bar's `GtkMenuButton` (`icon-name open-menu-symbolic`). Three sections:
New Window/Tab/Show All Tabs · Undo/Redo · Preferences/Keyboard Shortcuts/Help/About. Nautilus only
rewrites the *contents* of the Undo section (`nautilus_gmenu_set_from_model`), never the top-level list.
- `g_menu_insert_section (menu, <index of the section whose first item is app.preferences>, NULL, ours)`
  gives exactly the requested layout (separator above and below our entry). ✅ (rendered)
- Our action: `gtk_widget_insert_action_group (window, "nautilus-utils", group)`; the menu's popover
  resolves `nautilus-utils.settings` through the window. ✅
- Inject per window when it maps; find the section by action name (not index) and mark the window so it
  happens once.

**Settings dialog.** `AdwDialog` + `AdwToolbarView` + `AdwHeaderBar` (title widget `AdwViewSwitcher`,
policy wide) + `AdwViewStack` of `AdwPreferencesPage`s + Apply button (`.suggested-action`, pack end)
presents over the Nautilus window with the usual dimmed backdrop; `GtkColorDialogButton` works. ✅
libadwaita 1.10 is already in Nautilus' process; we link `libadwaita-1` (same library).

**GSettings.** The default schema source finds a compiled schema in `$XDG_DATA_HOME/glib-2.0/schemas`
(✅ with a test schema) and not otherwise, so: RPM/`meson install` → `/usr/share/glib-2.0/schemas`;
development → install the schema into `~/.local/share/glib-2.0/schemas` (README). Missing schema →
defaults + one warning (§9.2.3), never a crash (`g_settings_new` aborts on an unknown schema, so we look
it up with `g_settings_schema_source_lookup` first).

**OS drive menu — use Nautilus' own menu (better than building our own).** Nautilus' row menu
(`create_row_popover`) builds its items from the row's properties; for our OS row (`uri file:///`, no
mount/volume/drive) that is exactly **Open / Open in New Tab / Open in New Window / — / Properties**
(no Unmount/Format; the bookmark section is hidden-when-disabled). It is reached from the row's own click
gesture (which our row lacks), the Menu key / Shift+F10 on the selected row (already works for our row),
and the sidebar's touch long-press gesture, whose handler takes `gtk_list_box_get_row_at_y (list, y)`.
- Right-click on our row → emit `pressed (x, y)` on the sidebar's `GtkGestureLongPress` with our row's
  centre in list coordinates → Nautilus shows its native popover for our row. ✅ (rendered: identical to
  the owner's screenshot minus Unmount/Format)
- Actions go through Nautilus' `row.*` group with our row as context row: `open_row()` and
  `properties_cb()` only read the row's `uri`. Verified: *Open in New Tab* added a background tab
  (1 → 2 tabs), *Properties* opened Nautilus' properties dialog for `/`; no warnings. ✅
- Difference to native rows: the popover points at the row, not the click position (long-press path).
- Fallback: no long-press gesture found → no menu, one debug message (row still works).

**Sliding eject.** Row box children: `[GtkImage, our .sd-drive-info box, GtkImage (end, hidden),
GtkButton.sidebar-button (eject, natural width 30 px, margin-start 4 px), AdwSpinner]`.
- Moving Nautilus' eject button into a `GtkOverlay` (child: a small container that holds our info box,
  overlay: `GtkRevealer` slide-left, `halign END`) keeps its 3 controllers; Nautilus keeps its pointer to
  the button. ✅
- Hidden → the bar spans the full row width (like the OS row) ✅. Revealed → the button sits over the
  right end and the content under it fades out through `gtk_snapshot_push_mask` (alpha mask, linear
  gradient over the last *button width + margins* = 34 px) ✅ (rendered).
- The fade width follows the revealer's animated width each frame (tick callback while animating).
- `on_net_eject` looks Nautilus' eject button up inside its (hidden) row, so the lookup must search
  descendants, not only direct children of the row box (Phase 6).

**Live on/off.** Both hooks already have a full "disable" path (graceful failure): folder preview gives
every image back to Nautilus (`detach_all`), sidebar drives removes our rows/network list and unhides
Nautilus' rows. Missing for a clean live toggle: sidebar drives must also **undecorate** Nautilus' drive
rows (move the label back, remove the info box, restore the eject button), and both hooks need a "re-enable"
that re-scans already-mapped widgets (the map emission hook only sees widgets mapped later). Phase 3.

**Phase 0 status: done** (2026-11-12). Design change → N6.

### 9.7 Phase results

**Phase 1 — Settings core (done 2026-11-12).** `data/io.github.zyrotec.NautilusUtils.gschema.xml` (keys
§9.3, enum `BarColourMode`), compiled into the build dir for tests and installed to
`$datadir/glib-2.0/schemas` with `glib-compile-schemas` as post-install. `src/common/nu_settings.c` (first
shared code, §3; GLib/GIO only): typed `NuConfig` snapshot, `#rrggbb` parse/format (an invalid stored colour
falls back to the default), schema looked up before `g_settings_new_full` (missing schema → defaults + one
warning), `nu_settings_new_delayed()` for the dialog (delay-apply), and listeners notified **once per batch**
from an idle with the changed groups (`NuChanged`), safe against listeners removing listeners or shutting
the service down mid-dispatch. Not wired into the module yet (Phase 2).
Tests: `tests/common/test-settings.c`, 12 tests (C defaults = schema defaults, stored values, invalid
colours, delayed apply → one notification, revert, every key group, missing schema, use without init,
re-entrancy, 300-cycle init/apply/shutdown stress). Safety: strict, `-fanalyzer`, scan-build, ASan+UBSan,
valgrind all PASS (10/10 suites under ASan); coverage of `nu_settings.c` 99.2 % (never run: the guard for a
schema key missing from the key→group table).

**Phase 2 — Window + menu (done 2026-11-12).** `src/settings/`: `settings.c` (feature entry, initialized
**first** in `features[]` so the other features can read settings; starts `nu_settings`),
`menu_hook.c` (the only file using Nautilus internals: finds new `NautilusWindow`s through GTK's toplevel
list → idle scan, inserts our section before the `app.preferences` section + action group
`nautilus-utils`; removed again on shutdown; one warning if the menu isn't found), `settings_dialog.c`
(`AdwDialog`, tabs via `AdwViewSwitcher`, `AdwViewSwitcherBar` + breakpoint below 500 sp, Apply button
bound to `has-unapplied`, controls bound to the delayed GSettings with mappings for the enum and
`#rrggbb` ↔ `GdkRGBA`, colour rows only visible in their mode, feature options insensitive while the
feature switch is off — following the pending value; without schema: an "Settings Unavailable" status
page and no Apply). Links `libadwaita-1` (≥ 1.5).
Verified in an isolated Nautilus (memory GSettings backend, so the owner's settings are never touched):
menu sections exactly as §9.1.1; edits leave the stored values unchanged and enable Apply; Apply stores
them and disables Apply; a pending edit is discarded on close; reopening shows the applied values;
narrow layout (bottom sheet, tabs at the bottom); no-schema path (one warning, entry still shown, status
page); no warnings. Packaging: schema in `%files`, `libadwaita-1` BuildRequires; README: Settings section,
dev schema install into `~/.local/share/glib-2.0/schemas`.
Finding: the module-load test failed under ASan on a clean machine (fatal "schema not installed" warning) —
the folder-preview tests now get `GSETTINGS_SCHEMA_DIR` = the build's compiled schema; all suites verified
with the home schema hidden (`XDG_DATA_HOME=/nonexistent`).
Safety: strict, `-fanalyzer`, scan-build, ASan+UBSan, valgrind all PASS (10/10 suites). Unit coverage of
the dialog/menu is low (dialog 0 %, menu 13 %: they need a Nautilus window) → smoke test (Phase 7).

**Phase 3 — Feature toggles (done 2026-11-12).** Both features follow their on/off switch live (one
notification per Apply):
- Folder preview: `fp_view_hook_set_enabled`. Off → every icon given back to Nautilus (`detach_all`),
  map events and folder-change notifications ignored (the map emission hook stays, so switching back on
  needs no restart). On → the mapped widget trees of all toplevels are walked and visible icons hooked
  again (they are not mapped a second time).
- Sidebar drives: `sd_sidebar_hook_set_enabled`. Off → `detach_all`, which now also **undecorates**
  Nautilus' drive rows (label moved back to its place, our bar/caption box removed, size query cancelled,
  accessible description reset) on top of removing our OS row/network list and unhiding hidden rows — the
  graceful-failure path benefits too. On → types resolved/validated if needed, mapped sidebars re-hooked.
- Initial state comes from the settings in each feature's initialize (settings feature runs first).
Debug driver (debug builds only): `st-set <key> <GVariant>` (as Apply would), `st-open`, `st-close`,
`st-dump`; `fp-state` (hooks + icons still showing our paintable); `sd-dump` while off reports our
leftovers anywhere in the windows. The smoke test now runs Nautilus with an **in-memory GSettings backend**
and the build's schema (never touches the owner's settings) and toggles both features `SMOKE_TOGGLES`
(25) times, failing on any leftover while off or preview shown while off.
Smoke (`smoke-20261112-184138`, ASan, ~/Pictures, 60 s + 25 toggle rounds): PASS — 25/25 sidebar off-dumps with
0 leftovers and OS row + bars back after every switch-on; 25/25 preview off-states with 0 icons showing
previews and icons re-hooked after every switch-on; 38 verifies, 0 wrong previews; no warnings; no sanitizer
report mentioning our code. Safety: strict, `-fanalyzer`, scan-build, ASan+UBSan, valgrind all PASS
(home schema hidden).

**Phase 4 — OS row menu (done 2026-11-12).** Right-click (secondary button) and Menu / Shift+F10 on our OS
row open **Nautilus' own drive menu** for it (N6): `show_os_menu` emits `pressed` on the sidebar's
`GtkGestureLongPress` at the row's centre in places-list coordinates, after checking that
`gtk_list_box_get_row_at_y` returns our row there. Items (from Nautilus, for a row without mount):
Open / Open in New Tab / Open in New Window / — / Properties; the hidden bookmark/unmount sections don't
show. No gesture found → no menu, one debug message, the row keeps working. Primary click still opens `/`.
Safety: Nautilus keeps a raw pointer to the menu's row (`context_row`), so before our OS row is removed
(switch-off, graceful failure, shutdown) an open row menu is closed first.
Verified in an isolated Nautilus (debug commands `sd-os-menu`, `sd-os-menu-dump`,
`sd-os-menu-activate <action> [int]`, `sd-os-menu-close`): items as above, *Open in New Tab* and
*Properties* run, switching the feature off with the menu open leaves 0 leftovers and no crash, menu works
again after switching back on. Smoke (`smoke-20261112-185718`, ASan, 5 toggle rounds + 60 s): PASS, menu checked for
Properties and for the absence of Unmount/Format/Eject. Safety: strict, `-fanalyzer`, scan-build,
ASan+UBSan, valgrind all PASS. Still manual (owner): a real right-click, Menu key, and the popover's position.

**Phase 5 — Bar options (done 2026-11-12).** `src/sidebar-drives/bar_style.c` (GLib only, in the core
library): `sd_bar_colour_css` turns the colour settings into one CSS rule for every filled block incl. the
warning/full states — accent: empty (built-in accent/warning/error rules apply), custom: the colour,
gradient: `linear-gradient(to right, start, end)` on the filled block, which is exactly as wide as the used
part (N2). Loaded into a second `GtkCssProvider` at APPLICATION + 1 and reloaded on every colour change.
Rows remember whether a size is known; bar and caption visibility = known ∧ show-usage-bars /
show-size-labels, re-synced on every row (Nautilus drive rows, OS row, network rows) when those settings
change; both off → one-line rows. Tests: `tests/sidebar-drives/test-bar-style.c` (4 tests, incl. GTK parses
every generated rule without errors); `bar_style.c` 100 % covered.
Verified in an isolated Nautilus with rendered PNGs (debug commands `sd-png <path>`, `sd-resize W H`):
accent, custom red, green→red gradient across the filled part, labels hidden, both hidden (one line), bars
hidden, back to accent — all live, no warnings. Smoke (`smoke-20261112-191813`, ASan): PASS with a style round (colour
modes × all four show/hide combinations) and a check that visibility always matches the settings
(19 style dumps). Safety: strict, `-fanalyzer`, scan-build, ASan+UBSan, valgrind all PASS.
Still manual (owner): light theme and high-contrast look of custom/gradient bars.

**Phase 6 — Sliding eject (done 2026-11-12).** `src/sidebar-drives/fade_bin.c` (plain GTK, own library
`sd-ui`): `SdFadeBin`, a one-child container whose snapshot pushes an alpha mask (`gtk_snapshot_push_mask`)
— a linear gradient over the button's width, opaque at the button's outer edge and **transparent from its
middle on** (owner-visible refinement: with a plain linear ramp the text showed half-transparent right under
the icon); mirrored for RTL. The mask width is read **at draw time** from the followed revealer's allocated
width (button + margins), so it matches the slide on every frame; a tick callback only redraws while the
revealer animates; 0 when Nautilus hides the button. Weak in both directions.
Hook (`eject_slide_attach/detach`, `sync_eject_mode`): with eject-slide on, every decorated row with an
eject button (Nautilus' drive rows, our network rows; not the OS row) gets `[overlay(fade bin(info),
revealer(eject)), …]` instead of `[info, …, eject]`: info takes the full width like the OS row, the revealer
(`halign END`, slide-left/right, `SD_EJECT_SLIDE_MS` 200 ms, GTK's enable-animations respected) shows the
button while the row `contains-pointer` (motion controller) or `contains-focus` (focus controller, N1).
Off → button and info go back to their exact places (previous sibling remembered); undecorate detaches first.
Nautilus' eject keeps working: its handler is on the button's own `clicked` (verified in the source and in
every smoke dump: `clicked-handler=1`, button inside our revealer).
Tests: `tests/sidebar-drives/test-fade-bin.c` (mask geometry incl. RTL/clamping and the stops, child
handling, 300-cycle follow lifecycle with either side destroyed first). They deliberately don't map a
window: mapped rendering loads fontconfig/pango/GPU caches that LSan reports and that hang under valgrind
(first attempt) — on-screen behaviour is covered by renders and the smoke test. Coverage `fade_bin.c`
84.7 % (rest = the mapped animation path).
Verified in an isolated Nautilus with renders (`sd-eject-reveal 0|1` simulates hover): hidden → full-width
bars on local and network rows; mid-slide; shown with content faded out before the icon; slid out; labels
hidden; option off → identical to before. Smoke (`smoke-20261112-200421`, ASan, fake network share, eject round incl.
feature off/on while sliding): PASS. Safety: strict, `-fanalyzer`, scan-build, ASan+UBSan, valgrind all PASS.
Still manual (owner): real hover/focus, real eject from a slid-in button, the animation's feel, light theme.
Owner change (2026-11-12): fade **16 px wider** than the button (`SD_EJECT_FADE_EXTRA_PX`). The extra grows
in with the slide (`sd_fade_follow_width`: revealer width + 16 × slide progress, progress = revealer width /
the button's natural width incl. margins), so a hidden button still means no fade and nothing jumps on the
first frame; the stops are unchanged (transparent from the middle of the now 50 px mask). Test added; render
checked; strict, `-fanalyzer`, scan-build, ASan+UBSan, valgrind PASS.
Owner change (2026-11-12, second): another 16 px → `SD_EJECT_FADE_EXTRA_PX` 32 (mask 66 px with a 34 px
button, transparent from 33 px in).

**Phase 7 — Hardening & docs (done 2026-11-12).** Final smoke (`smoke-20261112-202452`, ASan, fake network share, 150 s
random browsing + every settings round: 25 on/off toggle rounds, colour modes × show/hide, sliding eject
incl. feature off/on while sliding, OS drive menu): PASS — 26 sidebar off-dumps with 0 leftovers, 25 preview
off-states with 0 previews shown and 25 re-hooks, 64 style dumps with visibility always matching the
settings, 38 verifies with 0 wrong previews, no warnings, no sanitizer report mentioning our code. Final
`check-safety.sh` (home schema hidden): strict, `-fanalyzer`, scan-build, ASan+UBSan (12/12 suites),
valgrind all PASS. Coverage: `nu_settings.c` 99.2 %, `bar_style.c` 100 %, `fade_bin.c` 84.4 %; the
Nautilus-internals files (`menu_hook.c`, `sidebar_hook.c`, `settings_dialog.c`) run only inside Nautilus →
smoke test + isolated-Nautilus checks.
Packaging (emulated, `rpm-build` not installed): release build with Fedora's `%{optflags}` and
`-Dwerror=false` warning-free; staged `DESTDIR` install contains exactly the two `%files` entries (module +
schema; `glib-compile-schemas` post-install correctly skipped under `DESTDIR`, Fedora's file trigger compiles
it); schema valid (`glib-compile-schemas --strict`); `%check` set (`--no-suite thumbnailers --no-suite
latency`) 9/9 with no home schema; module still exports only the 3 Nautilus entry points.
Docs: README (Settings section, dev schema install/uninstall, sidebar section, smoke options, layout table),
RPM description.

Still manual (owner): real right-click / Menu key on the OS row and the menu's position; hover/focus feel of
the sliding eject and a real eject from a slid-in button (on a removable drive or share); custom/gradient bars
in the light and high-contrast themes; the settings dialog with a real mouse and keyboard.

---

## 10. Feature 4 — Folder views (per-folder view type and icon size)

Every folder remembers its **own view type** (grid / list) and **icon size**, like Windows File Explorer.
Files itself keeps one global view type and one global icon size per view type, so changing them in one
folder changes them everywhere. With this feature, a change only applies to the folder it was made in.
Prefix `fv_`, log domain `folder-views`, dir `src/folder-views/`, branch `dev-path-view-size`.

### 10.1 Behaviour

- **Opening a folder** (any window, tab, back/forward, typed path, sidebar, bookmark): if the folder has a
  saved view, show it with that view type and that view type's icon size; otherwise use **our default**
  (§10.1.1). This happens before the folder's files are shown: they are never drawn in the wrong view
  (verified in Phase 0, §10.7).
- **Changing the view in a folder** (the grid/list toggle, Ctrl+1 / Ctrl+2, zoom in/out/reset in the view
  menu, Ctrl +/−/0, Ctrl+scroll): saved for **that folder only**. A folder stores its view type plus one icon
  size per view type (switching a folder from grid to list and back keeps its grid size).
- **Other open windows and tabs** are not changed by a change in another folder; each tab follows the
  folder it shows.
- **Not saved, always our default:** locations that can't store metadata (§10.1.2), and Files' global search.
  The Network view keeps Files' own Network view.
- Sort order is not part of this feature: Files already saves it per folder.

#### 10.1.1 Our default (owner: "Files default", F1)

Files writes its global keys (`org.gnome.nautilus.preferences default-folder-viewer`,
`org.gnome.nautilus.icon-view default-zoom-level`, `org.gnome.nautilus.list-view default-zoom-level`) every
time the view or size is changed anywhere, and its Preferences window doesn't show them. So the default
would drift with every per-folder change. Instead the feature keeps **its own copy of the default**,
captured once from Files' keys the first time the feature runs, and unchanged by per-folder changes.
Turning the feature off writes that default back into Files' keys, so Files behaves exactly as before the
feature was used.

#### 10.1.2 Storage (owner: GIO metadata, F2)

- One GIO metadata attribute per folder, `metadata::nautilus-utils-folder-view` (Files stores its per-folder
  sort order the same way), value `1;<generation>;<view>;<grid-zoom>;<list-zoom>` (format version 1).
  It follows folders renamed or moved inside Files (gvfs metadata).
- Reads and writes are asynchronous (`g_file_query_info_async`, `g_file_set_attributes_async`) with a
  `GCancellable`; nothing blocks the main thread.
- Locations whose filesystem can't store metadata (checked in Phase 0: Trash, Recent, Starred, search,
  `other-locations`, some network shares) use our default and save nothing.
- Malformed, unknown-version or out-of-range values are ignored (= our default).

#### 10.1.3 Reset all (owner, F3)

"Reset All Folder Views" on the settings tab forgets every saved folder view: it increments the
`folder-views-generation` key, and saved values with an older generation are ignored (no need to find every
folder that was ever saved). Open windows switch to our default immediately. Asks for confirmation first
(`AdwAlertDialog`, destructive style), because it can't be undone.

### 10.2 Settings tab "Folder Views" (in the existing Nautilus Utils Settings dialog, §9.1.2)

- Group "Folder Views": switch row **"Remember View per Folder"** (feature on/off), subtitle "Each folder
  keeps its own view type and icon size".
- Group "Saved Views": button row **"Reset All Folder Views…"** (`AdwButtonRow`, libadwaita ≥ 1.6,
  `.destructive-action`), insensitive while the feature is off. Unlike the other controls it acts immediately after confirmation (it is not a pending
  setting, so the Apply button doesn't apply to it).
- On/off still waits for **Apply** like every other setting (N5).

### 10.3 Rules

1. All §4 and §9.2 rules. Nautilus-internals code (slots, view switching, zoom actions) only in
   `src/folder-views/view_mode_hook.c`; the encoding/decoding, generation and default logic in a
   Nautilus-free, unit-tested `fv_state.c`.
2. Only Nautilus' **own actions** change the view: `slot.files-view-mode` (u: grid/list) and
   `view.zoom-in` / `view.zoom-out` / `view.zoom-standard`. No private structs, no private headers.
3. Our own view/zoom changes must never be mistaken for user changes (no save loops), and a save never
   writes the same value twice.
4. Turning the feature off stops applying and saving, restores Files' global keys to our default and leaves
   saved metadata in place (turning it back on brings the folders' views back). Repeated toggling must not
   leak (smoke test).
5. If an expected action or widget is missing: one warning, the feature switches itself off, Files keeps
   working with its normal global behaviour.

### 10.4 Settings keys (added to `io.github.zyrotec.NautilusUtils`)

| Key | Type | Default |
|---|---|---|
| `folder-views-enabled` | b | true |
| `folder-views-generation` | u | 0 |
| `folder-views-default-view` | enum grid / list | grid |
| `folder-views-default-grid-zoom` | enum small / small-plus / medium / large / extra-large | medium |
| `folder-views-default-list-zoom` | enum small / medium / large | medium |
| `folder-views-defaults-captured` | b | false (set true after the one-time capture, §10.1.1) |

### 10.5 Decisions (owner, 2026-11-12)

| # | Decision |
|---|---|
| F1 | A folder with no saved view uses **Files' default**; changing one folder never changes that default (§10.1.1). |
| F2 | Saved in **GIO metadata**, like Files' per-folder sort order (§10.1.2). |
| F3 | Settings tab: **on/off** and a **Reset All** button (§10.2). |
| D1 | Files' global keys are put back to our default **2 s after the last change** (`FV_RESTORE_KEYS_DELAY_MS`), not after every switch: a burst of navigation costs one dconf write. Nothing in Files reads them in between except a new tab/window, which then starts from the last folder's view and is switched like any other navigation. Also restored on shutdown. |
| D2 | A **search inside a folder** keeps that folder's view and saves nothing; only Files' **global** search (slot `search-global`) uses our default. |
| D3 | Tabs are found with an emission hook on `AdwTabView::page-attached` (public libadwaita signal; Nautilus adds the page before the tab loads, §10.7) plus a sweep of existing windows. Nautilus' view types are registered only when the first view is built; a tab can report its location before that (seen in Phase 3, intermittently), and Nautilus doesn't notify the same location again. So a miss is not an error: the tab is caught up at its first `notify::loading` (the view exists then); only if the types are still missing 5 s later (`FV_TYPES_TIMEOUT_MS`) does the feature switch itself off. |

### 10.6 Phases

| Phase | Work | Acceptance |
|---|---|---|
| 0 Spike | Probe (not built): the earliest point a slot's new location is known (slot `notify::location`, `notify::loading`, view `notify::...`) and whether switching `slot.files-view-mode` there shows no flash of the old view; how to read a view's current zoom level and step it with `view.zoom-*` (also for background tabs, whose `view` action group isn't on the window); detecting user changes (action state changes, view `icon-size` notify) vs ours; metadata read latency on the owner's drives (ext4/btrfs, NTFS `ntfs3`, SMB/SFTP) and which locations can store metadata. | Every question answered and recorded here; anything infeasible reported before building. |
| 1 Core | Schema keys, `fv_state.c` (encode/decode, validation, generation, defaults capture), unit tests. | Tests + `check-safety.sh` pass. |
| 2 Apply & save | `view_mode_hook.c`: apply on navigation in every slot, save on user change, async metadata, global keys kept at our default. | Folders keep their own view type and size across navigation, tabs, windows and restarts; no flash; no save loops; 16 ms probe clean. |
| 3 Settings tab | "Folder Views" tab, live on/off with full undo, Reset All with confirmation. | Off = stock Files behaviour with our default restored; Reset All resets every folder; toggling 50× in the smoke test without leaks/warnings. |
| 4 Hardening & docs | Smoke-test rounds (navigate, change views, reopen, reset, toggle), `check-safety.sh`, README + RPM. | All PASS. |

### 10.7 Phase 0 findings (2026-11-12, Nautilus 51.1 / GTK 4.24.1)

Method: Nautilus 51.1 source read for reference (not vendored); throwaway probe `LD_PRELOAD`ed into an
isolated Nautilus (own D-Bus session, in-memory GSettings, own `XDG_DATA_HOME` so the owner's real gvfs
metadata was never touched), logging every painted frame (view type, icon size, which folder's files are
drawn). Test folders on tmpfs, btrfs (`/home`) and NTFS (`ntfs3`, Personal Drive), 150 files each plus one
with 10 000 files; all removed afterwards. Not in the repo.

**How Files picks the view.** Each slot (tab) reads `default-folder-viewer` once when it is created and keeps
its own copy; on every navigation it switches to that copy (`nautilus_window_slot_get_view_id_for_location`).
`slot.files-view-mode` (u: 1 = list, 2 = grid) switches the view and updates the slot's copy **and** the
global key. Zoom lives in the inner view (`NautilusGridView` / `NautilusListView`, both `NautilusListBase`),
read from the global key only when an inner view is created; `view.zoom-in/out/standard` change it and write
the global key. **Nothing in Files listens to those global keys**, so writing or restoring them never
changes an open tab (§10.1.1 is safe).

**Hook point: slot `notify::location`.** Order inside Files' navigation callback: view switch to the slot's
default → view gets the new location (starts loading) → slot `notify::location`, all synchronously. At that
moment the **old folder's files are still on screen**; the new folder's files arrive 200 ms – 1 s later (also
for Back to a folder visited before). Measured in every case (tmpfs, btrfs, NTFS, 10 k files, Back):

- Switch synchronously at `notify::location` (value already in memory): no frame in between.
- Switch after an async metadata read: read took 0.3–18 ms; at most one frame painted before the switch,
  and that frame still shows the **old** folder.
- So the new folder's files are **never** drawn in the wrong view. What is visible: after the click, the
  old folder's files are re-laid out in the new folder's view type until the new files arrive (a list view
  usually shows empty instead). Files already keeps the old files on screen while loading; we only change
  their layout.

**Cost.** Switching view type is Files' own switch, the same as pressing Ctrl+1/Ctrl+2: 100–190 ms on the
main thread with 150 files, **295 ms when leaving a 10 000-file folder** (the old files are re-laid out
once). Only paid when two folders in a row differ in view type; same type = no switch. A zoom step costs
~10 ms.

**Detecting user changes.** View type: slot `notify::icon-name` fires on every view switch (Files' own,
ours, the user's). A switch followed by `notify::location` in the same main-loop iteration is navigation;
one that isn't (checked in an idle) is the user → save. Ours are marked by a guard flag around our action
call. Icon size: `NautilusListBase` `notify::icon-size` outside our guard → save (reconnected when the inner
view is replaced).

**Background tabs.** `slot.files-view-mode` is on the slot widget and `view.zoom-*` on the
`NautilusFilesView` widget itself (the window only gets a copy for the active tab), so
`gtk_widget_activate_action` on those widgets works for tabs that aren't selected (verified: background tab
zoomed and switched, the selected tab unchanged).

**Metadata support** (`metadata::nautilus-utils-folder-view`, write + read back):

| Location | Result |
|---|---|
| tmpfs, btrfs, NTFS `ntfs3`, read-only folders (`/`, `/usr`) | stored (write 1–7 ms, read 0.2–4 ms) |
| `trash:///`, `recent:///`, `network:///` | stored |
| `starred:///`, `other-locations:///` | write "succeeds" but nothing is stored → our default |
| SMB / SFTP shares | **not tested** (no real share here); async, so a slow share can't block |

**Design consequences (for Phase 2).**
1. Apply at slot `notify::location`; keep an in-memory cache (URI → value) of folders read or saved this
   session so revisits apply synchronously; first visits read async and apply on arrival.
2. Never switch for `network:///` (Files' Network view) or global search.
3. The switch cost above is Files' own and only happens when the view type changes between folders; no
   way around it through public behaviour. Recorded as expected cost, measured again in Phase 2 with the
   16 ms latency probe.

### 10.8 Phase results

**Phase 1 — Core (done 2026-11-12).** Schema: three enums (`FolderView` list=1/grid=2, `GridZoom` 0–4,
`ListZoom` 0–2, same values as Nautilus' own) and the six keys of §10.4. `nu_settings` (shared): `NuViewType`,
`NuFolderView`, the new keys in `NuConfig`, change groups `NU_CHANGED_FOLDER_VIEWS` / `_FV_GENERATION` /
`_FV_DEFAULT`, `nu_folder_view_valid`, `nu_settings_capture_folder_view_default` (one batch through a
delayed copy, only once, invalid input → built-in default) and `nu_settings_reset_folder_views` (generation
+ 1 right away, wraps at 2^32). `src/folder-views/fv_state.c` (GLib only): `fv_encode` / `fv_decode`
(`1;<generation>;<view>;<grid-zoom>;<list-zoom>`, digits only, every field range-checked, other generation
or format version rejected), `fv_location_kind` (save / default only: starred, other-locations, search /
ignore: `network:///` root, no scheme), zoom level ↔ Nautilus 51.1 icon size, and `FvCache`, an LRU of
URI → saved view or "has none" (`FV_CACHE_MAX` 4096). `fv-core` is not linked into the module until Phase 2.
Tests: `test-fv-state` 10 (round trip of every view × generation, 29 rejected values, generation reset,
location kinds, zoom tables, LRU order, 5 × 12 288-entry fill with clears + 1000 create/free cycles);
`test-settings` 15 (+3: validity, capture, reset; defaults-match-schema and each-group cover the new keys).
Safety: strict, `-fanalyzer`, scan-build, ASan+UBSan, valgrind all PASS. Coverage: `fv_state.c` 100 %,
`nu_settings.c` 99.3 % (the one line is from Feature 3).
The dev schema in `~/.local/share/glib-2.0/schemas` was updated (the module in `build/` reads the new keys;
GSettings aborts on unknown keys).

**Phase 2 — Apply & save (done 2026-11-12).** `src/folder-views/view_mode_hook.c` (all Nautilus internals of
the feature) and `folder_views.c` (entry, registered after the other features in `src/extension.c`; reads the
on/off switch once at start until Phase 3). Per tab (`NautilusWindowSlot`, qdata-owned `SlotHook`, weak refs
only): at `notify::location` the folder's view comes from the cache (synchronous) or an async metadata read;
the view is switched with `slot.files-view-mode` and zoomed step by step with `view.zoom-in/out` on the tab's
own `NautilusFilesView` (works for background tabs). User changes: `notify::icon-name` not followed by a
location change (idle) and `NautilusListBase` `notify::icon-size` outside our guard → saved with
`g_file_set_attributes_async`, skipped when unchanged. Files' global keys restored per D1. Debug driver
(`-Ddebug_driver=true`): `fv-open`, `fv-tab-open`, `fv-new-tab`, `fv-view`, `fv-zoom`, `fv-dump`, `fv-keys`.

Checked in an isolated Nautilus (own D-Bus session, own `XDG_DATA_HOME` so the gvfs metadata was the test's
own, in-memory GSettings), ASan + UBSan build, two sessions on the same metadata: 33 tab dumps, **0
mismatches** between what a tab shows and what its folder should show. Covered: user list/grid switch and
zoom saved per folder; a never-visited folder gets our default; revisit from the cache; new tab; a
**background tab** navigated and switched while another tab is selected; NTFS (`ntfs3`) and tmpfs folders;
a 10 000-file folder; Trash (saved); Starred (default only, the user's change is not saved); Files' global
keys back at our default 2 s later; **session 2 (fresh process): every folder came back with its saved
view** from metadata, a never-visited folder with the default. No warnings from our log domains.
Our apply time (normal build, `G_MESSAGES_DEBUG`): 33–89 ms when the view type changes (Files' own switch,
§10.7), 1–9 ms for a zoom-only change, 0 ms when the folder already matches. The 16 ms probe's larger
stalls in the same runs (up to 323 ms) are Files loading the folders (the 10 000-file folder) and appear
with or without a switch.
ASan: no report in our code. One leak report has our `restore_global_keys` → `g_settings_set_enum` in its
stack: a **third-party** leak in `pygi` (`pygi_method_cache_new`), from a Python Nautilus extension on this
system reacting to the settings change. Phase 4 must teach the smoke test's matcher to skip leaks
allocated in third-party code even when our frames are further down the stack. The smoke test must also
isolate `XDG_DATA_HOME` (exported before `dbus-run-session`, so `gvfsd-metadata` gets it too); otherwise
it would write test metadata into the owner's real gvfs metadata.
Safety: strict, `-fanalyzer`, scan-build, ASan+UBSan, valgrind all PASS; the module still exports only the 3
Nautilus entry points. Coverage: `fv_state.c` 100 %, `folder_views.c` 100 %; `view_mode_hook.c` 18 % (runs
only inside Nautilus → the isolated-Nautilus checks above, and the smoke test from Phase 4).

**Phase 3 — Settings tab (done 2026-11-12).** Settings dialog: third tab **Folder Views** (icon
`view-grid-symbolic`): switch row "Remember View per Folder" (pending until Apply, like every setting) and
group "Saved Views" with the button row "Reset All Folder Views…" (destructive style, insensitive while the
pending switch is off). It opens an `AdwAlertDialog` ("Reset All Folder Views?", Cancel default, Reset
destructive); only Reset calls `nu_settings_reset_folder_views()`, right away. libadwaita requirement raised
to 1.6 (`AdwButtonRow`) in Meson and the RPM. Feature: settings listener in `folder_views.c`. On → the hook
starts and attaches to every open tab, applying each folder's saved view. Off → it detaches everything and
puts Files' keys back to our default (tabs keep what they show; Files' stock behaviour from then on).
Reset All / our default changing → `fv_view_mode_hook_refresh` re-applies every open tab (Reset also drops
the in-memory cache so folders are read again and older-generation values are ignored). The debug driver
now lives as long as the module, with `fv-reset` (same call as the button) and an off-dump (tabs still
hooked, Files' keys at our default).
Found and fixed: a tab could report its first location before Nautilus' view types existed, which switched
the feature off at start (D3). It now catches up at `notify::loading`, with a 5 s watchdog.
Checked in the isolated ASan Nautilus (two runs): the first folder of the first window applied; saved views
in two tabs; **off** → 0 tabs still hooked, Files' keys at our default; a change made while off is not
saved; **on** → both tabs back to their folders' saved views; **Reset All** → both tabs at the default at
once, the old value ignored on revisit, saving works again with the new generation; **25 off/on rounds**:
26 off-dumps with 0 leftovers, 70 tab checks with 0 mismatches, no warnings. Dialog (probe on the real
dialog, rendered): tab layout; Reset insensitive while the switch is pending off (stored value unchanged
until Apply); confirmation shown; Cancel → generation unchanged; Reset → generation + 1; narrow layout
moves the three tabs to the bottom bar.
Safety: strict, `-fanalyzer`, scan-build, ASan+UBSan, valgrind all PASS (coverage of the Nautilus-side
files is from the isolated-Nautilus checks above, not the unit tests).

**Phase 4 — Hardening & docs (done 2026-11-12).** Smoke test (`tools/smoke-nautilus.sh`): the test Nautilus
gets its own `XDG_DATA_HOME` (exported before `dbus-run-session`, so `gvfsd-metadata` uses it too) and the
`folder-views` log domain; a **folder-views round** on a test tree under the log dir (NTFS, path with a space):
user list + zoom, default for an unchanged folder, zoom saved, revisit, new tab + background tab, off (change
while off not saved) / on, Reset All, old value ignored; folder views on/off added to every toggle round;
random browsing also switches view types. New checks: every `fv dump: tab=` line `ok=1`, every
`fv expect: ok=1` (new debug command: what the selected tab must show), no `FAILED`, off-dumps with 0
tabs still hooked and Files' keys at our default, at least one checked tab. The sanitizer matcher now skips a
**leak allocated by another extension's Python runtime** (first frame below the allocator and
GLib/GObject/GIO in pygi/libpython) even when our frames are further down (the Phase 2 pygi case). Verified
on sample reports: that block skipped, our own leaks (also one allocated inside a GTK call made by us) still
reported. Docs: README (Folder views section, Settings tab, smoke isolation, layout table), RPM description
(and libadwaita ≥ 1.6 from Phase 3).
Final smoke (`smoke-20261112-231322`, ASan, fake network share, 150 s random browsing + every settings
round): **PASS**. Folder views: 57 tab checks and 9 named checks, 0 wrong, 26 off-dumps without leftovers;
the other features unchanged (38 verifies, 0 wrong previews; 26 sidebar off-dumps; 25 preview off-states
and re-hooks; 64 style dumps; sliding eject; OS menu). No warnings, no sanitizer report mentioning our code.
The owner's real gvfs metadata was not touched (unchanged since before the tests).
Final `check-safety.sh`: strict, `-fanalyzer`, scan-build, ASan+UBSan, valgrind all PASS; coverage `fv_state.c` 100 %,
`nu_settings.c` 99.3 %.

Still manual (owner): real mouse and keyboard (Ctrl+1/2, Ctrl +/−, Ctrl + scroll, the view menu) in a few
of your own folders; restart Files and check they come back; a real SMB/SFTP share (untested, §10.7);
the Folder Views tab and the Reset confirmation with a real mouse.

### 10.9 Smooth transitions (owner, 2026-11-12: "The transition between folders needs to be more smooth")

What was rough (§10.7): when a folder needs another view type or icon size than the one before it, Files
re-lays out the **old** folder's files in the new layout (they jump), then the new files pop in; the switch
also blocks the main loop for 30–300 ms.

Now (`view_mode_hook.c`, "Smooth transitions"), only when something actually changes:
1. **Cover:** before switching, a static picture of the current view (`gtk_widget_paintable_new` →
   `gdk_paintable_get_current_image`, a render-node copy, no pixel readback) goes on top of it. It sits in a
   box with the `view` style, so nothing shows through, as an extra child of the files view's `GtkOverlay`,
   just above the view and below Files' floating "Loading…" bar. It is not a target for clicks or focus and
   is hidden from accessibility.
2. **Switch:** view type and zoom change underneath. The old files' jump and the main-loop block happen
   behind an unchanged picture.
3. **Fade:** when the tab stops loading (`notify::loading` false, i.e. the new files are in), or after
   `FV_COVER_MAX_MS` (1 s) for slow folders, the cover fades out over `FV_FADE_MS` (180 ms, ease-out cubic,
   `AdwTimedAnimation`, so it is instant with GTK animations off) and is removed. Another folder change during
   the cover keeps the same picture and restarts the wait.
4. Background tabs (not mapped) and folders that already match get no cover. Feature off or tab closed →
   the cover is removed with the hook.

Measured (isolated Nautilus, normal debug build, 180-file folders and a 10 000-file folder): the cover is up
from the click until 210–950 ms (= when Files has loaded the folder, the same moment stock Files would show
it), then fades in 180 ms. Whole-window renders during list → grid and grid → list: the old view stays
still, then crossfades into the new layout, with no jump or flash and the same background. The switch
underneath still costs 105–325 ms of main loop (Files' own view rebuild), but the screen doesn't change
during it.
Smoke (ASan, fake network share, 150 s + every round): `smoke-20261112-234613` **PASS**. Folder views: 57 tab
checks, 9 named checks, 0 wrong; 26 off-dumps without leftovers; 6 transitions completed (cover up →
fade → removed). The run before it (`smoke-20261112-234043`) failed only the sidebar's OS-drive-menu check
("row not in the places list" right after the network-row click, `sidebar_hook.c`, Feature 3). That code is
not touched by this change, and it passed in the re-run and in the Phase 4 run: an intermittent timing issue
in that check, recorded here for Feature 3's follow-up.
Safety: strict, `-fanalyzer`, scan-build, ASan+UBSan, valgrind all PASS.

### 10.10 Instant feel: read-ahead, switch after the click's frame, no fade (owner, 2026-11-13: "I want the transition to feel instant, can't we read the next dir pref and load it beforehand?")

Measured before this change (§10.9 build): the click itself wasn't drawn for 100–300 ms (the switch ran
inside Nautilus' location notification, before the next frame), then the cover waited for loading and
faded for 180 ms. Reading a folder's view takes 0.3–18 ms, so it was never the main delay, but it is
removed too.

1. **Read-ahead** (the owner's idea): when a local folder has finished loading, the saved views of its
   **subfolders**, its **siblings** (the parent's subfolders) and its **parent** are read in the background
   (`g_file_enumerate_children_async` + `next_files_async`, `G_PRIORITY_LOW`, GIO worker threads, up to
   `FV_PREFETCH_MAX` 2000 entries per folder, batches of 64) into the cache (`FV_CACHE_MAX` raised to 8192).
   Only folders the cache doesn't know are stored, so a value the user just saved is never replaced by an
   older one. It is cancelled when the tab moves on, and skipped on network shares (no second enumeration
   over the network).
2. **Switch after the click's frame:** at the location change only the still picture goes up (cheap); the
   switch runs in an idle right after the next frame has been drawn (`after-paint` on the slot's frame
   clock, with a `FV_SWITCH_FALLBACK_MS` 100 ms fallback). The path bar and loading state show at once, and
   Files' 0.1–0.3 s view rebuild happens behind an unchanged picture. Background tabs switch right away.
3. **No fade:** `FV_FADE_MS` 0. The picture is removed the moment the new folder's files are in, a cut
   like stock Files (the fade code stays for a non-zero value).

Measured (isolated Nautilus, normal build, 180-file folders A/B/C and a 10 000-file folder, same
navigation, frame logger probe), from the location change to the first drawn frame / to the first frame
showing the new folder's files uncovered:

| | first frame | new folder shown |
|---|---|---|
| stock Files (feature off) | 10–16 ms | 335–458 ms (10 000 files: 840 ms) |
| folder views, §10.9 build | 100–300 ms | ~390–980 ms (load + switch + 180 ms fade) |
| folder views, this build | 13–31 ms | 279–697 ms (10 000 files: 887 ms) |

Every folder's view was known at the click (read-ahead/cache) except the very first one. The one first-frame
outlier (417 ms, first visit to B) matches stock's first-visit stall (335 ms on its first folder).
**Remaining gap:** on list ↔ grid changes the new folder appears on average ~0.13 s later than stock. That
is Files' own view rebuild (the same as Ctrl+1/Ctrl+2), which the main thread has to run, and it can't be
skipped through Files' public behaviour. Folder changes with the same view type, or that only zoom, are as
fast as stock (zoom ~10 ms).
Smoke (ASan, 150 s + every round): `smoke-20261113-001117` **PASS** (57 tab checks, 9 named checks, 0 wrong; 26 off-dumps clean; 6 transitions). Safety: strict, `-fanalyzer`, scan-build, ASan+UBSan, valgrind all PASS.

---

## 11. Feature 1 v2 — Folder preview: stacked layout, custom folder icons, thumbnail style

Owner request (2026-11-13): a second **Stacked** layout beside the existing **Grid** (2×2) layout, the
option to replace the folder icon with your own SVGs in that layout, style options for the thumbnails, and
an on/off switch for hover cycling. Branch `folder-thumbnail-preview-extended`. Mock-ups: the owner's
`Asset-1` (back of the folder), `Asset-2` (the card stack), `g1` (front overlay), `Asset-3` (result).

### 11.1 Behaviour

- **Which folders get previews (both layouts):** only folders whose icon is the theme's plain folder icon
  (icon file `folder.*` or `inode-directory.*`, V6). Every `folder-*` icon (Pictures, Documents, Downloads, Music,
  Videos, Templates, Public, remote, …) and any custom icon keeps its normal icon, with no preview.
- **Layout** (setting): **Grid** = the v1 look (§6.1.2), **Stacked** = up to 3 rounded "cards" stacked
  like the mock: the front card full width, each card behind it inset on both sides and raised by
  4 % of the stack width and dimmed a little. The front card shows the first photo, the cards behind show
  the next photos (only their top edges are visible). Each photo fills its card (cropped, not letterboxed).
  A folder with 1 or 2 photos shows 1 or 2 cards.
- **Thumbnail style (both layouts):** border on/off, border colour, shadow on/off, random rotation on/off.
  Defaults = the v1 look (white border, shadow, rotation on). Stacked cards tilt at most ±4°.
- **Cycle on hover** (both layouts, on/off). Stacked layout: **photos per step** = *One* (each step brings
  the next photo to the front: 1-2-3, 2-3-4, …, every photo once, up to 16) or *Three* (fresh set of 3 per
  step like Grid). The stack wraps around at the end so it never shrinks.
- **Custom folder icon (Stacked only):** an SVG that replaces the folder icon (the back of the folder),
  drawn centred in the icon square, aspect ratio kept. **Front overlay (Stacked only):** an SVG drawn on
  top of the cards at the **same size and place** as the folder icon; the user positions the overlay inside
  its SVG (same canvas as the folder SVG). Either one may be set alone.
- Folders with nothing to preview (or not loaded yet) keep the **theme icon** (owner); the custom SVGs are
  drawn only together with the cards.
- Card stack placement (Stacked): measured from the folder's visible body (its opaque bounding box): stack
  width 0.969 × body width, centred, top at 0.204 × body height below the body top (= the mock).

### 11.2 Rules

1. All §4 and §6.2 rules. Frames are still composited in workers; the frame cache (memory and disk) is
   keyed by the style, so changing a style setting never shows a frame of the old style.
2. Custom SVGs are rendered with GTK's own SVG renderer (`GtkSvg`, GTK ≥ 4.22; external resources and
   animations off) into textures at the exact device size, once per zoom level (decision V3).
3. A missing or invalid SVG = not set (logged at debug level); Files keeps working.

### 11.3 Settings keys (added to `io.github.zyrotec.NautilusUtils`)

| Key | Type | Default |
|---|---|---|
| `folder-preview-layout` | enum grid / stacked | grid |
| `folder-preview-cycle` | b | true |
| `folder-preview-stack-step` | enum one / three | one |
| `folder-preview-border` | b | true |
| `folder-preview-border-colour` | s `#rrggbb` | `#ffffff` |
| `folder-preview-border-width` | d 0.5–6 (px at 64 × 64) | 1.0 |
| `folder-preview-shadow` | b | true |
| `folder-preview-rotation` | b | true |
| `folder-preview-keep-aspect` | b | true |
| `folder-preview-depth-effect` | enum none / blur / transparency / darken | blur (stacked only) |
| `folder-preview-corner-radius` | i 0–16 (px at 64 × 64) | 2 |
| `folder-preview-fade` | i 0–100 (% of the stack height) | 0 (stacked only) |
| `folder-preview-view-top-radius` | i 0–16 (px at 64 × 64) | 0 (stacked only) |
| `folder-preview-view-bottom-radius` | i 0–16 (px at 64 × 64) | 0 (stacked only) |
| `folder-preview-stack-padding` | i 0–20 (px at 64 × 64) | 8 (stacked only) |
| `folder-preview-stack-position` | enum top / centre / bottom | centre (stacked only) |
| `folder-preview-stack-offset` | d −16–16 (px at 64 × 64, steps of 0.5) | 0.0 (stacked only) |
| `folder-preview-folder-icon` | s (path, empty = theme) | '' |
| `folder-preview-overlay-icon` | s (path, empty = none) | '' |

Settings tab "Folder Preview": group *Layout* (layout, cycle on hover, photos per step — Stacked only),
group *Thumbnails* (border, border colour, shadow, random rotation), group *Folder Icon* (Stacked only:
folder icon and front overlay, each with Choose…/Clear). Everything waits for **Apply** (N5).

### 11.4 Decisions (owner, 2026-11-13)

| # | Decision |
|---|---|
| V1 | Style options apply to **both** layouts. |
| V2 | Stacked cycling step is a **user option** (one / three photos per step). |
| V3 | Folders without previews keep the **theme icon**, even with custom SVGs set. |
| V4 | ~~Same scale, anchored at the body's bottom centre~~ → (owner, 2026-11-13 follow-up) the overlay SVG is drawn at **the same size and place as the folder SVG** (the whole icon square); the SVG itself positions the overlay. |
| V5 | SVG rasterising runs on the main thread (GtkSvg is not thread-safe), once per (zoom, scale) per settings change; textures are cached and shared by all icons. |
| V6 | Nautilus 51.1 looks a plain folder's icon up as `inode-directory` before `folder` (verified: Adwaita and the owner's Hatter-Orange both resolve to `mimetypes/inode-directory.svg`), so both icon file names count as "the plain folder icon". |
| V7 | The disk cache keeps one directory per folder **per look** (style key in the hashed name, `CACHE_DISK_VERSION` v4), so switching back to a look is a disk hit. Directories of older versions (v3) are deleted by a low-priority worker job at start-up. |

### 11.5 Phases

| Phase | Work | Acceptance |
|---|---|---|
| 1 Core | Schema keys + `nu_settings`; `FpStyle` in `composite.c` (stacked cards, border/shadow/rotation); cache keyed by style (memory generation + disk path); stacked frame stepping; tests. | Tests + `check-safety.sh` pass. |
| 2 Icons & hook | `icon_art.c` (GtkSvg → textures, opaque bounds); paintable decor (back, frame, overlay); view hook: plain-`folder` filter, decor, live restyle, cycle off; tests. | Isolated Nautilus shows both layouts and the custom SVGs; `folder-*` folders untouched. |
| 3 Settings tab | Groups and rows of §11.3. | Every option applies live on Apply. |
| 4 Hardening & docs | Smoke rounds switching layouts/styles, `check-safety.sh`, README. | All PASS. |

### 11.5a Follow-up (owner, 2026-11-13)

1. Folder SVG and overlay SVG are drawn at the same size (V4 updated).
2. **Depth effect** (stacked, `folder-preview-depth`, default on): card *n* behind the front is darkened by
   `n·STACK_DEPTH_DIM` (0.16) and blurred with radius `n·STACK_DEPTH_BLUR` (0.6 % of the card width).
3. **Drop shadow** instead of a box shadow (both layouts): each photo/card is drawn into its own surface; its
   shadow is that surface's alpha, blurred (3 × box blur ≈ Gaussian) and offset down, so a transparent
   picture (an SVG logo) casts the shadow of its shape. Dimming uses `ATOP`, so transparent parts stay
   transparent.
4. **Keep Aspect Ratio** (`folder-preview-keep-aspect`, default on, both layouts): grid on = v1 fit, off =
   fill the section (cropped); stacked on = the card takes the picture's shape (fitted in the card rectangle,
   centred, top-aligned so the stack's top edges stay in order), off = the picture fills the card (cropped).

`CACHE_DISK_VERSION` v5 (v4 is purged at start-up). Tests: keep-aspect (grid fill, stacked card shape),
depth (darker, soft edge, sharp front), drop-shadow shape (no shadow under a transparent half).

### 11.5b Second follow-up (owner, 2026-11-13)

Sizes the owner gives "at 64 × 64" are fractions of the icon (`REF_ICON_PX` 64), so they scale with every
zoom level; the compositor converts them with `fp_composite_icon_px` (each layout's frame covers a fixed
part of the icon).

1. **Depth presets** (replace the depth switch): *None* (STACK_DIM per card), *Blur* (the previous effect),
   *Transparency* (opacity −30 % per card further back, at least 10 %), *Darken* (−22 % brightness per
   card, no blur). The front card is always fully visible.
2. **Bottom fade** (0–100 % of the stack height): the stack's cards are drawn into a group and painted
   through a linear alpha mask (opaque above the fade, transparent at the stack's bottom edge), like the
   sliding eject button's fade.
3. **Stack 8 px from the sides** at 64 × 64 (`STACK_SIDE`): the stack width is now 0.75 of the icon, no
   longer measured from the folder body.
4. **Position** *Top* / *Bottom* (8 px from the icon's top / bottom edge) / *Centre* (the previous
   placement inside the folder body), plus a **vertical offset** slider (±16 px). Placement only moves the
   frame (its size is the same everywhere), so it never rebuilds pictures (the "icons" settings group).
5. **Corner radius** of each picture (both layouts, default 2 px ≈ the previous stacked rounding; the grid's
   photos were square before).
6. **View top / bottom radius:** the stack area (the cards' untilted bounding box) clips all pictures, with
   separate top and bottom corner radii; both 0 = no clipping (tilted corners and shadows may then poke out).

`CACHE_DISK_VERSION` v6. Tests: depth presets, fade profile, clipping (nothing outside the area, rounded vs
square bottom corners), corner radius, 8 px sides, placement (top / bottom / offset, frame size unchanged).

### 11.5c Third follow-up (owner, 2026-11-14)

1. The 8 px side padding is a setting (**Side Padding** slider, 0–20 px at 64 × 64, default 8): stack width =
   1 − 2 × padding / 64 of the icon (`fp_style_stack_width`). It changes the frame's shape relative to the
   icon, so it is part of the style (cache key). Top / bottom positions stay 8 px from the icon's edge.
2. The front card is never tilted; with Random Rotation the cards behind it still are.

`CACHE_DISK_VERSION` v7. Tests: upright front card (identical with rotation on/off), the card behind tilts,
padding widths and clamping, placement with padding 0 / 16.

### 11.5d Border width (owner, 2026-11-14)

**Border Width** slider (both layouts, active while Border is on): 0.5–6 px at 64 × 64 in 0.5 steps (a whole
pixel at 64 × 64 is 4 px at the largest zoom, too coarse), default 1. Drawn in whole device pixels, at least
1; it replaces the previous widths (4.5 % of a grid section, 2.2 % of a card), which were about 1 px at
64 × 64. Stored in `FpStyle.border_width` as tenths (integer key/equality). `CACHE_DISK_VERSION` v8.

### 11.6 Phase results (2026-11-13)

- **Phase 1:** schema keys + `nu_settings` (two new change groups: style, icons/cycle); `FpStyle` in
  `composite.c` (stacked cards measured from the mock, border/colour/shadow/rotation for both layouts);
  cache keyed by style (memory generation drops results of older looks; disk directory per look, v4);
  stacked stepping with wrap-around. Tests: style helpers, grid options, stacked cards (order, insets,
  dimming, blank cards, determinism), cache styles and few-photo stacks.
- **Phase 2:** `icon_art.c` (GtkSvg, parse errors rejected — GtkSvg reports "not XML" as
  `GTK_SVG_ERROR_INVALID_SYNTAX`; Illustrator's `data-name` attributes are harmless notices); paintable
  decor (back → frame → overlay, custom SVGs only with a frame); view hook: plain-folder filter (V6), decor,
  live restyle, cycle off. Verified in an isolated Nautilus with the owner's SVGs: result matches
  `Asset-3`; Pictures (`folder-pictures`) and folders without media keep their icons.
- **Phase 3:** settings tab groups Layout / Thumbnails / Folder Icon (stacked only), Choose…/Clear rows with
  a GtkFileDialog (SVG filter); everything pending until Apply.
- **Phase 4:** smoke `look_round` (every option while browsing, an invalid SVG, off/on, reset) plus random
  layout switches. Smoke harness fixes: the isolated `XDG_DATA_HOME` hid the user's icon themes (GTK then
  used its built-in `folder-symbolic`, which gets no previews), so `~/.local/share/icons` is linked in; the
  smoke now fails if no self-check ever sees a drawn preview; `SMOKE_XDG_CACHE` is quoted (paths with
  spaces). New thumbnails can't be generated under the ASan preload (thumbnailer children inherit it), so
  the smoke tree's thumbnails are made first by a normal build and passed with `SMOKE_XDG_CACHE`.
  Old v3 disk cache directories are removed by a start-up worker job (V7).
- Smoke (ASan, 150 s + every round, 46 photo folders): `smoke-20261113-211922` **PASS** — previews drawn in 53/54
  self-checks, 0 wrong, 27 off/on toggles, 8 hovers.
Safety: strict, `-fanalyzer`, scan-build, ASan+UBSan, valgrind all PASS.

Follow-up (§11.5a) results: smoke `smoke-20261113-223428` **PASS** — previews drawn in 58/58 self-checks, 0 wrong (look round
now also switches keep-aspect and depth). scan-build flagged reading the blur line buffer as possibly
uninitialised (a false positive: every read index is below the filled length); fixed by zero-initialising
the buffer, not suppressed. Safety: strict, `-fanalyzer`, scan-build, ASan+UBSan, valgrind all PASS.

Second follow-up (§11.5b) results: smoke `smoke-20261113-234528` **PASS** — previews drawn in 66/66 self-checks, 0 wrong
(look round now also cycles the depth presets, fade, view radii, corner radius, positions and offsets).
Safety: strict, `-fanalyzer`, scan-build, ASan+UBSan, valgrind all PASS.

Third follow-up (§11.5c) results: smoke `smoke-20261114-001626` **PASS** — previews drawn in 68/68 self-checks, 0 wrong.
Safety: strict, `-fanalyzer`, scan-build, ASan+UBSan, valgrind all PASS.

Border width (§11.5d) results: smoke `smoke-20261114-005830` **PASS** — previews drawn in 70/70 self-checks, 0 wrong.
Safety: strict, `-fanalyzer`, scan-build, ASan+UBSan, valgrind all PASS.

Smoke harness (2026-11-14): the test session now gets a private `XDG_RUNTIME_DIR` (a temp dir under the real
one, Wayland reached by its absolute socket path). With the shared runtime dir, the private session's
xdg-document-portal unmounted the user's `/run/user/1000/doc` on exit, and every Flatpak app then failed to
start ("bwrap: Can't find source path /run/user/1000/doc/by-app/…"; fixed for the user by restarting
`xdg-document-portal.service`). Verified: after a smoke run the user's portal mount is intact and Flatpak
apps start.


---

## 12. Feature 5 — Folder icons by name

The owner (a web developer) has many `node_modules` folders and a custom icon for them; setting it on each
folder by hand (Properties → custom icon) is a hassle. With this feature the user adds **rules**: a folder
name and an icon. Every folder **everywhere** whose name matches a rule exactly gets that icon, applied
**natively**: Files' own custom-icon setting is written on the folder, exactly as Properties does. Prefix
`fi_`, log domain `folder-icons`, dir `src/folder-icons/`, branch `dev-path-icon`.

### 12.1 Behaviour

- **Matching:** the folder's name equals the rule's name exactly (case-sensitive, whole name):
  `node_modules` matches `node_modules`, not `Node_Modules` or `node_modules_old`. Folders only, never files.
  Any location Files lists (local disks, network shares, …); where a location can't store metadata (some
  network shares, §10.7) the folder simply keeps its normal icon.
- **Applying (native, owner I2):** Files calls our info provider for every file it lists. For a folder whose
  name matches a rule, we read its custom icon and our marker in the background and, if needed, write
  Files' custom icon (`metadata::custom-icon`, the attribute Properties writes; Phase 0 confirms the name
  and format) plus our marker `metadata::nautilus-utils-icon-rule` (which rule and icon we set). Files then
  shows the icon everywhere it shows custom icons (grid, list, path bar, Properties). It stays if the
  extension is removed, like any custom icon.
- **The user's own custom icons are never touched:** a folder with a custom icon but no marker of ours is
  left alone. Only folders carrying our marker are ever updated or cleared.
- **Changing rules:** when a rule's icon changes, is removed, or the feature is switched off, a folder we
  marked is updated (new icon) or restored (custom icon and marker removed) the next time Files lists it.
  Folders that are never listed again keep the last icon (they can't be found without scanning the disk).
  If the user changed such a folder's icon by hand afterwards, only our marker is removed.
- **Icons:** SVG or PNG files (owner I1), picked with a file chooser. The chosen file is **copied** into
  `$XDG_DATA_HOME/nautilus-utils/folder-icons/` (content-hash name), so moving or deleting the original
  doesn't break the folders; the custom icon points at the copy.
- **Folder previews:** a folder with a custom icon gets no preview (§11.1 already), so rule folders show
  only their icon.

### 12.2 Settings tab "Folder Icons"

- Switch row **"Icons by Folder Name"** (feature on/off).
- Group "Rules": one row per rule — the folder name (editable entry), the icon (a preview; click to choose
  another file), and a remove button — plus an **"Add Rule…"** button row. Duplicate names: the first rule
  wins; the row shows a warning. Empty names are ignored.
- Like every setting, changes wait for **Apply** (N5).

### 12.3 Rules

1. All §4 rules. Never block the main thread: metadata reads/writes are async (`g_file_query_info_async`,
   `g_file_set_attributes_async`) with a `GCancellable`; the info provider only checks the name (a string
   compare against a hash set) and queues work.
2. Never write to a folder that doesn't match a rule or carry our marker. Never overwrite a custom icon
   without our marker. Each folder is checked at most once per rule change (an in-memory set of handled
   URIs, bounded) so listing a folder repeatedly costs nothing.
3. Bounded concurrency for metadata I/O (a big tree with thousands of `node_modules` entries must not flood
   gvfsd-metadata).
4. Nautilus-free core (`fi_rules.c`: parsing, matching, the decide-what-to-do logic) with unit tests; the
   GIO glue in `fi_apply.c`; the info provider in `fi_provider.c`.

### 12.4 Settings keys (added to `io.github.zyrotec.NautilusUtils`)

| Key | Type | Default |
|---|---|---|
| `folder-icons-enabled` | b | true |
| `folder-icon-rules` | a(ss) — (folder name, stored icon file path) | [] |
| `folder-icon-rule-history` | as — names of removed rules (restore only), max 100 | [] |

### 12.5 Decisions (owner, 2026-11-14)

| # | Decision |
|---|---|
| I1 | Icons are SVG or PNG files chosen with a file chooser. |
| I2 | Applied **natively**: Files' own custom-icon metadata on each matching folder (not a display-time swap). |
| I3 | Matches folders in every location Files lists (where metadata can be stored). |
| I4 | Shown wherever Files shows custom icons (the owner asked for grid and list view; native icons also show in the path bar and Properties). |
| I5 | Live update of folders on screen by a no-op access-time nudge (§12.7 item 3). |

### 12.6 Phases

| Phase | Work | Acceptance |
|---|---|---|
| 0 Spike | Which attribute and value format Files 51.1 reads for a folder's custom icon; whether Files picks up a custom icon written by another process while the folder is shown (or what makes it refresh); that the info provider is called for every listed folder (grid, list, search results) and how often; metadata read/write latency on ext4/btrfs, NTFS (`ntfs3`) and a network share. | Every question answered here; anything infeasible reported before building. |
| 1 Core | Schema keys, `fi_rules.c` (parse, match, decide), icon copy store, unit tests. | Tests + `check-safety.sh` pass. |
| 2 Apply | Info provider + async apply/restore with markers, bounded I/O, live rule changes. | Every matching folder gets the icon in grid and list view; own custom icons untouched; rule removal restores; smoke clean. |
| 3 Settings tab | "Folder Icons" tab (§12.2). | Rules editable; Apply applies. |
| 4 Hardening & docs | Smoke round (rules added/changed/removed while browsing a tree of many `node_modules`), `check-safety.sh`, README. | All PASS. |

### 12.7 Phase 0 findings (2026-11-14, Nautilus 51.1 / GTK 4.24.1)

Isolated Nautilus (own D-Bus session, private `XDG_RUNTIME_DIR`, own data/config/cache), test trees on ntfs3
(the project drive) and tmpfs.

1. **Attribute:** Files 51.1 reads `metadata::custom-icon` (a URI, e.g. `file:///…/icon.svg`; SVG works) and
   `metadata::custom-icon-name` (a theme icon name). Writing `metadata::custom-icon` from another process
   shows the icon natively the next time Files reads the folder's info.
2. **No live pick-up on its own:** a folder already on screen keeps its old icon after an external metadata
   write (gvfs metadata changes raise no file monitor event).
3. **Refresh nudge (decision I5):** an inotify `IN_ATTRIB` event on the folder makes Files' directory
   monitor re-read its info and show the new icon at once (verified on tmpfs and ntfs3). Measured which no-op
   changes raise it (Phase 2, `inotifywait`): `utimensat` of **atime only** (same value, or +1 µs, with
   `UTIME_OMIT` for mtime) raises **no** `IN_ATTRIB` (the kernel reports atime-only changes as `IN_ACCESS`,
   which GIO ignores — the first Phase 0 run's success came from setting both times); setting atime **and**
   mtime to their current values does, but races with concurrent writes (`npm install` filling
   `node_modules` could see its new mtime reverted). **Chosen: `chmod` to the folder's current mode** — raises
   `IN_ATTRIB`, changes neither times nor mode (only the inode's ctime, as with any metadata change), and is
   only racy against a concurrent chmod. Folders we may not chmod (not ours) and non-local folders get no
   nudge: their icon appears the next time Files lists them.
4. **Revisiting** a folder re-reads metadata: an icon written while the folder was off screen shows on the
   next visit.
5. **Calls:** the info provider is called for every file Files lists (D3), so matching folders are seen in
   grid, list and search results; `nautilus_file_info_invalidate_extension_info()` (public) makes Files call
   it again for a file, which is how a rule change reaches folders already listed (they are tracked by weak
   reference, bounded).
6. The inotify nudge needs no Nautilus internals: the whole feature uses only public API
   (`NautilusInfoProvider`, `NautilusFileInfo`, GIO metadata) — no view hook.

Design refinements from the spike:

- **Which folders are checked:** names in the current rules **plus** names of removed rules (kept in a
  bounded `folder-icon-rule-history` key, max 100), so a folder we marked under a since-removed rule is
  still found and restored. Other folder names cost one hash lookup and no I/O.
- **Decision** (pure function, `fi_rules.c`): rule R matches the name (and the feature is on) · marker M
  (`1;<icon uri>`) · current custom icon C / icon name N:
  - M present, C ≠ M's icon → the user changed it: remove only M.
  - M present, C = M's icon: R with the same icon → nothing; R with another icon → set R's icon + M;
    no R → remove C and M (restore).
  - No M: R and no C and no N → set R's icon + M; otherwise nothing (no rule, or the user's own icon).
- After a write, the nudge (3) runs in a worker thread; at most `FI_MAX_INFLIGHT` (4) folders are processed
  at once, duplicates are merged.
- Stored icons are never deleted automatically: folders not visited since may still point at them.

### 12.8 Phase results (2026-11-14)

- **Phase 1:** schema keys + `nu_settings` (rules as `a(ss)`, bounded history written right away),
  `fi_rules.c` (snapshot, markers, decision table), `nu_icon_store.c` (content-hash copies). Tests: rules,
  markers, every row of the decision table, store (copy, dedupe, refused types/sizes, async), settings.
  scan-build flagged the test's 4 MiB buffer as a possible leak on an assertion path; the test now writes a
  sparse file (no buffer) instead of suppressing it. Safety: all PASS.
- **Phase 2:** `fi_apply.c` (bounded queue, worker-thread jobs, generation per rule set, backend table with
  the GIO implementation), `fi_provider.c`, `folder_icons.c` (settings, removed names → history, re-check of
  recently listed folders via `nautilus_file_info_invalidate_extension_info`). The nudge was corrected to a
  same-mode `chmod` (§12.7 item 3). Tests with an in-memory backend: apply, user icons untouched, rule icon
  change, removal restore, feature off, hand-changed icons (marker only), errors, bounded concurrency (≤ 3
  of 3), rule change and free while jobs run; the GIO backend without gvfs. Verified in an isolated Nautilus:
  adding a rule turns the on-screen `node_modules` into the custom icon within ~0.1 s (grid and list view),
  removing it restores the plain folder and leaves no metadata behind.
- **Phase 3:** "Folder Icons" tab (§12.2): on/off, rule rows (icon preview, editable name, Choose Icon…,
  Remove), Add Rule in the group header, invalid / duplicate names marked red; chosen icons are copied into
  the store in a worker thread. The dialog is 720 px wide so the four tab titles fit (600 px truncated
  them). Debug driver `st-tab <name>`.
- **Phase 4:** smoke `icons_round` (rules added, icon changed, a second rule, feature off/on, rules removed,
  on a tree of nested `node_modules` folders); the smoke fails unless icons were set and restored without
  errors and **no folder keeps a custom icon or our marker** afterwards (read from the test session's own
  gvfs metadata). `folder-icons` added to the smoke's warning check. README section.
- Smoke (ASan, every round): `smoke-20261114-025331` **PASS** — folder icons set 7 / restored 6 (an icon change re-sets),
  0 errors, nothing left behind; previews 70/70, 0 wrong. Safety: strict, `-fanalyzer`, scan-build,
  ASan+UBSan, valgrind all PASS (Phase 2 fixes: a GCC -O2 null-dereference false positive in the fake
  backend, an -fanalyzer NULL check in a test — both fixed in code, not suppressed).

---

## 13. Feature 6 — Details pane

Like Windows File Explorer's details pane (owner, 2026-11-14, with two Explorer screenshots as reference): a
pane on the **right of the folder view** that shows a large preview of the selected file or folder and its
properties. A toggle button **next to the View Options button** in the header bar shows and hides it. Prefix
`dp_`, log domain `details-pane`, dir `src/details-pane/`, branch `dev-details-pane`.

### 13.1 Behaviour

#### 13.1.1 Toggle and placement

- A `GtkToggleButton` (icon `sidebar-show-right-symbolic`, tooltip "Details Pane", accessible label the
  same) placed directly **right of** Nautilus' view controls (`NautilusViewControls`) in the header bar (v1; since
  2026-11-15 directly **left of** View Options ⋮, see §13.14 "button"). The
  owner's View Options button (⋮) lives inside those view controls (another extension replaces the stock
  split button with grid / list / columns / ⋮), so our button ends up right of ⋮; with stock Files it sits
  right of the split button. It follows the view controls' visibility (hidden when Files moves them to the
  bottom bar in a narrow window).
- Keyboard shortcut **Alt+Shift+P** (Explorer's own details-pane shortcut; free in Files 51 — Ctrl+I, Alt+Return
  are Properties, F9 the sidebar: §13.7 item 6).
- The pane sits between the folder view and the window's right edge, below the header bar (and the tab bar),
  across all tabs of the window (it shows the active tab's selection). Default width 320 px, resizable by
  dragging its left edge (260 – 480 px); the width is remembered.
- Open/closed is **one global state** (P8), remembered across windows and restarts: opening it in
  one window opens it in every window, like Explorer.
- Narrow windows (Files' 682 sp breakpoint, sidebar collapsed): the pane is hidden while narrow and comes
  back when the window is wide again.

#### 13.1.2 What it shows

Top to bottom (Explorer layout, GNOME look: libadwaita colours, no hard-coded colours, dim labels):

1. **Preview** (fills the pane's width, max 260 px high, aspect kept, rounded corners):
   - Images, videos, PDFs, documents, audio with cover art: the freedesktop thumbnail at **x-large
     (512 px)** from the shared `~/.cache/thumbnails` (made in a worker by `GnomeDesktopThumbnailFactory` if
     missing, so Files benefits too); while it loads, and if none can be made, the file's themed icon.
   - **Folders:** when folder previews are on and the folder qualifies (§6.1.1, §11.1), the **same folder
     preview rendering** (layout, style, custom folder SVGs) drawn large — never just the plain icon.
     Otherwise the folder's icon (custom icons included).
   - **Videos:** a round **play button** over the thumbnail. Clicking it plays the video inline in the
     preview area (GTK's own `GtkVideo`/`GtkMediaFile`, GStreamer — Phase 0 confirmed GTK 4.24 links it),
     **muted, looping**, with a small overlay: pause/play and a sound toggle. Changing the selection,
     closing the pane or the window stops and frees it. Nothing plays until clicked.
2. **Name** (title, wraps, selectable) with the small type icon, and the type description below it.
3. **Details** group — label left (dim), value right, like Explorer:

| Kind | Rows (only rows with a value are shown) |
|---|---|
| All | Type (description + MIME type), Size (human, plus exact bytes in the tooltip), Location (path; click opens the folder), Modified, Created, Accessed, Owner, Group, Permissions (§13.1.3), Link target (symlinks) |
| Folder | **Items** (count of direct children, hidden files counted separately: "12 items, 3 hidden"), **Total size** (computed in the background, bounded — §13.3.4; "Calculating…" meanwhile) |
| Image | **Dimensions** (W × H px), **Width**, **Height**, **Format** (e.g. "JPEG"), Colour depth / alpha, Camera (make + model), Date taken, Exposure, Aperture, ISO, Focal length, Orientation |
| Video | **Duration**, **Width**, **Height**, Frame rate, **Video codec**, Video bitrate, **Audio codec**, Channels, Sample rate, Audio bitrate, **Container format**, Title (if tagged) |
| Audio | **Duration**, Title, Artist, Album, Track, Year, Genre, **Codec**, Bitrate, **Sample rate**, **Channels**, **Format** |
| PDF | **Pages**, Page size (e.g. "A4, 210 × 297 mm"), Title, Author, Subject, Keywords, Creator, Producer, PDF version, Document created/modified, Encrypted / Linearized |

   Media/image/PDF rows appear as they are read (async); the general rows show at once.
4. **Multiple selection:** preview = up to 3 stacked thumbnails; title "N items selected"; rows: total size,
   counts by kind (e.g. "3 images, 1 folder"), common location (P7).
5. **Nothing selected:** the **current folder's** details (as if it were selected) (P6).

#### 13.1.3 Permissions as chips (owner: human readable, never `drwxr-xr-x`)

Three rows — **Owner** (*name*), **Group** (*name*), **Others** — each with libadwaita-style pill chips
(rounded, `card`-coloured background, dim text; screenshot 3 style) for what that class may do:

| | read | write | execute |
|---|---|---|---|
| File | **Read** | **Write** | **Run** |
| Folder | **List files** | **Create & delete** | **Open** |

No rights → one chip **No access**. Extra bits as chips on their own row "Special" when set: **Set user ID**,
**Set group ID**, **Sticky**. A "**You can:** Read · Write" summary row comes first (from
`access::can-read/can-write/can-execute`, which also covers ACLs and read-only mounts). Locations without
Unix modes (e.g. some network shares) show only the summary row. Each chip has an accessible label
("Owner can read").

### 13.2 Data sources (no new runtime processes)

| What | Source (all in worker threads) |
|---|---|
| General | `g_file_query_info` (standard, time, unix, owner, access, thumbnail attributes) |
| Folder items / total size | `GFileEnumerator` in a worker, bounded (§13.3.4) |
| Image | **gexiv2** (width, height, MIME type and EXIF in one read, ~0.2 ms); `gdk_pixbuf_get_file_info` only for formats exiv2 can't read (SVG, …): it goes through glycin's sandboxed loaders, 7–130 ms (§13.7 item 8) |
| Video / audio | **GStreamer `GstDiscoverer`** (gstreamer-pbutils): duration, streams, caps → codec names via `gst_pb_utils_get_codec_description`, tags |
| PDF | **poppler-glib** (`poppler_document_new_from_file`: pages, info dictionary, page size) |
| Thumbnail | `GnomeDesktopThumbnailFactory` (x-large), shared cache |
| Folder preview | the folder-preview feature's scan/thumb/cache pipeline, rendered at the pane size |
| Video playback | `GtkMediaFile` (GTK's GStreamer backend, in process) |

New build dependencies: `gstreamer-pbutils-1.0` (devel installed), `poppler-glib` and `gexiv2`
(`sudo dnf install poppler-glib-devel libgexiv2-devel`; both runtime libraries are already installed on Fedora
Workstation). Each is optional at build time: a missing one only hides its rows (meson `required: false`).

### 13.3 Rules

1. All §4 rules. The main thread only builds widgets; every read (file info, folder counting, EXIF, discoverer,
   poppler, thumbnails) runs in a worker with a `GCancellable`; a new selection cancels the previous reads.
2. **Debounce:** selection changes are applied after 80 ms of quiet, so dragging a rubber band or holding an
   arrow key through 10k files reads nothing until it stops. At most one read set in flight per window.
3. **Hard limits:** discoverer timeout 3 s; poppler only for files ≤ 200 MB; EXIF only for images ≤ 200 MB;
   network/FUSE (non-native) files get general rows only plus the thumbnail if it already exists (never
   generated over the network).
4. Folder totals: stop after 100 000 entries or 5 s ("more than 120 GB" / "at least …"), no symlink following,
   no crossing mount points; cached per URI + mtime for the session (bounded LRU, 256 entries).
5. Nautilus internals only in `dp_hook.c` (window tree, header bar, selection); widgets in `dp_pane.c`
   (plain GTK/libadwaita); readers and formatting (`dp_meta.c`, `dp_format.c`) Nautilus-free and
   unit-tested. If the hook doesn't find what it expects: one warning ("details pane disabled: …"), no
   button, Files unchanged.
6. Video playback never starts by itself; at most one player per process; stopped and freed on selection
   change, pane close, tab switch, window close and feature shutdown.
7. Never alter existing Nautilus UI: we only add the button and the pane; nothing of Files' is hidden,
   moved (except reparenting the tab view into our paned, Phase 0) or repurposed.

### 13.4 Settings keys (added to `io.github.zyrotec.NautilusUtils`)

| Key | Type | Default |
|---|---|---|
| `details-pane-enabled` | b | true (feature on: the button exists) |
| `details-pane-visible` | b | false (the pane itself starts closed) |
| `details-pane-width` | i | 320 |

Settings tab **"Details Pane"**: on/off switch (§9 style, Apply). Visible/width are UI state, written live.

### 13.5 Decisions (owner, 2026-11-14)

| # | Decision |
|---|---|
| P1 | Pane on the right of the folder view; toggle button next to View Options (screenshot 4). |
| P2 | Video thumbnails play a small preview on a play-button click (if possible — it is: §13.2). |
| P3 | Permissions human-readable, several rights shown as chips (screenshot 3). |
| P4 | Folders with a folder preview show that rendering, not the plain icon. |
| P5 | Must show: item count, modified, created, width, height, audio, media codec, file format, and video / image / PDF / audio properties. |
| P6 | Nothing selected → the current folder's details. |
| P7 | Several selected → a summary (count, stacked thumbnails, total size, counts by kind). |
| P8 | Open/closed is global and remembered across windows and restarts. |
| P9 | Add poppler-glib and gexiv2 as (optional) build dependencies; the owner installs the -devel packages. |

### 13.6 Phases

| Phase | Work | Acceptance |
|---|---|---|
| 0 Spike | Where the pane goes (reparent `AdwTabView` into a `GtkPaned` inside the content `AdwToolbarView`, or an alternative that keeps Files' tab view untouched); inserting the button after `NautilusViewControls` (stock and with the owner's View Options extension); **selection source** (slot/files-view property or signal, else the menu-provider trick); narrow breakpoint; Ctrl+I free; `GtkVideo` in process (codecs, teardown, no leaks under ASan); timings of discoverer / gexiv2 / poppler on the NTFS drive; rendering the folder preview at pane size. | Every question answered here; anything infeasible reported before building. |
| 1 Core | Schema keys; `dp_format.c` (sizes, dates, durations, permission chips, codec/format names, page sizes); `dp_meta.c` readers (general, folder count/total, image, media, PDF) with cancellation and limits; fixtures (tiny JPEG with EXIF, PNG, WebM/MP4, OGG/MP3, PDF made by script); unit tests. | Tests + `check-safety.sh` pass. |
| 2 Pane widget | `dp_pane.c`: preview, title, details groups, chips, multi/none states, video player overlay; a standalone demo binary (`tests/details-pane/demo-pane`) for the owner to look at without Files. | Owner reviews the look; ASan clean on create/destroy stress. |
| 3 Hook | Button, pane per window, selection tracking with debounce, global visible/width state, tab switches, narrow windows, feature on/off; folder-preview rendering for folders; debug driver (`dp-toggle`, `dp-select`, `dp-dump`). | Works in an isolated Nautilus on grid + list views, many tabs/windows; smoke clean. |
| 4 Settings tab | "Details Pane" tab (§13.4). | On/off via Apply. |
| 5 Hardening & docs | Smoke round (toggle, select through a 10k-file folder, play/stop videos, close windows mid-read); latency probe while arrow-keying through 10k files (no frame > 16 ms late from us); `check-safety.sh`; README section + screenshot. | All PASS. |

### 13.7 Phase 0 findings (2026-11-14, Nautilus 51.1 / GTK 4.24.1 / libadwaita 1.10)

Throwaway spike module run in an isolated Nautilus (own D-Bus session, private `XDG_RUNTIME_DIR`, own
data/config, memory GSettings; the owner's nautilus-python extensions loaded as usual), plus a standalone
timing program on the project drive (NTFS via `ntfs3`).

1. **Header bar:** the header's `NautilusViewControls` (inside `NautilusToolbar` → `AdwHeaderBar`) sits in a
   plain `GtkBox` (the header bar's end box). `gtk_widget_insert_after (button, box, view_controls)` puts our
   button directly right of it (x 810 vs. view controls 658–804 at 890 px). The owner's View Options (⋮) is
   inside the view controls (the other extension adds `MyComputerToggleButton` + a ⋮ `GtkMenuButton` and
   hides the stock `AdwSplitButton`), so the button lands right of ⋮ as asked. A second
   `NautilusViewControls` lives in the bottom `GtkActionBar` (narrow mode): we only use the one inside
   `NautilusToolbar`.
2. **Narrow windows:** binding the button's `visible` to the header view controls' `visible` hides it at
   560 px and shows it again at 1200 px (Files' breakpoint toggles `show-view-controls`). The pane follows the
   same flag.
3. **Pane placement:** the window's content `AdwToolbarView` has the `AdwTabView` as its content. Moving the tab
   view into a `GtkPaned` [tab view | pane] (ref, `adw_toolbar_view_set_content (NULL)`, set the paned) works:
   the tab bar and header stay full width above, the pane starts below them (y 46 = header height), new tab /
   switch / close tabs, view-mode switch and selection keep working, no warnings. Moving it back (feature off)
   also works. Files' views get `notify::root` during the move, so it is done **once per window** (and undone
   once on feature off); showing/hiding the pane only hides the paned's end child.
4. **Selection source:** `NautilusWindowSlot` has a `selection` property (`gpointer`, a list of unknown
   ownership — not read) that notifies on every change, once per change (select one, select all, unselect,
   tab close). We use that notification as the **trigger** and read the selection from the files view's
   `GtkSelectionModel` (public GTK API): `NautilusListBase:model` (a `NautilusViewModel`, the same object
   across grid ↔ list switches) → selected `GtkTreeListRow` → `NautilusViewItem:file` → a `NautilusFile`,
   which implements the public `NautilusFileInfo`. Active tab: `NautilusWindow:active-slot` (notify).
5. **Owner's Column View:** the other extension's Miller columns are its own widgets inside the slot
   (`MillerCanvas`, `MyComputerColumn` list views), not Nautilus' model. While it is shown, the pane shows what
   Files' own selection reports (that extension mirrors some of it, `native_selection.py`); anything else is
   that extension's view and out of scope.
6. **Shortcut:** Ctrl+I is taken (`view.properties`, like Alt+Return), F9 is the sidebar, Shift+Ctrl+I invert
   selection. **Alt+Shift+P** is free (no app accelerator, no shortcut controller in the window) → chosen.
7. **Video:** `GtkMediaFile` + `GtkPicture` in the pane, muted + looping: prepared and playing after 2 s at the
   real 1920 × 1080 (H.264 + AAC, MP4), no errors; pausing and removing it is clean. GTK links GStreamer
   directly, so nothing extra is needed. Leak check under ASan follows in the Phase 5 smoke.
8. **Readers (NTFS, second run, worker thread):**

| Reader | File | Time | Result |
|---|---|---|---|
| gexiv2 | 4000 × 3000 JPEG with EXIF | 0.2 ms | size, MIME, Canon EOS R6, 1/250 s, F2.8, ISO 400 |
| gexiv2 | 800 × 600 PNG | 0.1 ms | size, MIME |
| gexiv2 | SVG | — | not supported → pixbuf |
| gdk-pixbuf `get_file_info` | JPEG / PNG / SVG | 80–130 / 7 / 86 ms | glycin's sandboxed loaders: fallback only |
| poppler | 1-page PDF | 1.2 ms | pages, 595 × 842 pt (A4), producer, PDF-1.4 |
| GstDiscoverer | 5 s WebM (VP8 + Vorbis) | 32–89 ms | WebM, VP8 1280 × 720 30 fps, Vorbis 1 ch 44.1 kHz 80 kb/s |
| GstDiscoverer | 6 s MP4 (H.264 + AAC) | 221–333 ms | Quicktime, H.264 (Constrained Baseline) 1920 × 1080 25 fps 7.06 Mb/s, AAC |
| GstDiscoverer | 7 s OGG Vorbis | 6–8 ms | Ogg, Vorbis |

   Codec names come straight from `gst_pb_utils_get_codec_description` ("H.264 (Constrained Baseline
   Profile)", "MPEG-4 AAC"); the container "Quicktime" is shown as the file's format from the MIME type
   ("MP4 video") instead. VP8 in WebM reports bitrate 0 → the row is hidden (or estimated from size ÷
   duration, marked "≈"). All well inside the 3 s discoverer limit; one discoverer per worker, reused.
9. **Folder preview at pane size:** `fp_cache_get_frame_async` takes any `frame_px`, and the decor/eligibility
   code is in folder-preview's view hook; the pane needs one new folder-preview entry point
   (`fp_view_hook_render_folder (GFile *, GtkIconPaintable *, int size, int scale)` → an `FpFolderPaintable`
   that fills itself) so it uses exactly the grid's look. Source thumbnails are 256 px ("large"), so a
   single photo at the pane's ~256 px logical size on a 2× screen is slightly soft; acceptable (folder
   thumbnails stay small in Explorer too). Verified visually in Phase 3.

Nothing infeasible. Plan changes from the spike: shortcut Alt+Shift+P (item 6), gexiv2 for image size (item
8), selection trigger + model (item 4), reparent once per window (item 3).

### 13.8 Decisions during the build (deviations from §13.1–§13.4)

| # | Decision |
|---|---|
| D1 | **Location is plain (selectable) text**, not a link: opening a folder from the pane would need more of Files' internals than the one hook file; copy works. |
| D2 | **No colour depth / alpha row** for images: neither gexiv2 nor a header read reports it without decoding the image. |
| D3 | **The video preview loops by hand** (seek to 0 on "ended"): `gtk_media_stream_set_loop()` leaks a GstStructure in GTK 4.24's GStreamer backend on every call (`gtk_gst_media_file_update_loop` → `gst_play_get_config`), found by the ASan stress run. |
| D4 | **Format row = the file type's description** ("MPEG-4 video", "WebM video"); GStreamer's container name says "Quicktime" for MP4. Codecs come from `gst_pb_utils_get_codec_description`. |
| D5 | **Several selected: stacked previews use existing thumbnails only** (no thumbnailer runs for a multi-selection); icons otherwise. |
| D6 | Folder totals are cached per URI + mtime for the session (256 entries, cleared when full); a direct-children count is capped by the same 100 000 limit ("more than …"). |
| D7 | **Smoke filter: fontconfig allocations count as third-party** (like Python's, §10.8): Pango caches one FcPattern per font style for the process, created by whichever label first uses it — one block per run before this feature (Files' own labels), the pane's title now. |
| D8 | Thumbnails can't be generated inside the smoke session (the thumbnailer children inherit the ASan `LD_PRELOAD` and exit with code 1, which also writes "failed" records for the smoke's test files). The thumbnail path is verified with the demo instead (§13.9 Phase 2). |
| D9 | `details-pane-visible` / `-width` are written right away by `nu_settings_set_details_pane_state()` (UI state, not a pending dialog setting); the dialog only has the on/off switch. |
| D11 | **Smoke filter: Mesa's EGL allocations count as third-party**: GTK initialises EGL for the display once, the first time something needs GL — in the smoke that is the pane's first video sink (`gtk_gst_paintable_video_renderer_create_video_sink` → `eglInitialize`) — and never terminates it at exit. |
| D12 | **Main-thread budget:** a selection's rows are built in steps — details when the info arrives, permissions one main-loop turn later, media/PDF rows and folder totals each touching only their own group — instead of rebuilding everything per read; the MIME type is looked up in the worker (GIO's MIME database lock is held by other workers while they sniff content). |
| D13 | **Value labels aren't selectable** (only the name is): every selectable label adds focus and gesture handling, which made building the rows slow; values stay readable in tooltips where exact (sizes). |
| D10 | Nautilus registers `NautilusFilesView` / `NautilusListBase` when it builds its first view, after the window exists: the hook looks them up when it reads a selection, not when it scans windows (found by the smoke: "no selection model" until the feature was switched off and on). |

### 13.9 Phase results (2026-11-14)

- **Phase 1 (core):** schema keys + `nu_settings_set_details_pane_state`; `dp_format.c` (100 % covered) and
  `dp_meta.c` (92 %) with committed fixtures (`tests/details-pane/data/make-fixtures.sh`: JPEG with EXIF, PNG,
  SVG, WebM, MP4, tagged OGG, 2-page PDF, broken PDF). Safety: scan-build flagged an early return holding the
  summary (restructured); under valgrind the 3 s discoverer limit ran out (tests now set 120 s; a timed-out
  discovery still uses the streams it found). First `tools/valgrind.supp`, third-party only (GStreamer VA
  probing the GPU, glibc `dlopen`, GLib's quark table).
- **Phase 2 (widget):** `dp_thumb.c`, `dp_pane.c`, `fp_view_hook_render_folder` (folder preview at pane size,
  same look). `demo-pane` shows the pane alone, renders it to PNG (`--png`) and stress-tests it (`--stress`).
  ASan stress (8 rounds × 10 files, show / play / destroy): no errors; one leak attributable to us found and
  fixed (D3, GTK's `set_loop`); everything left is fontconfig/Mesa process caches.
- **Phase 3 (hook):** `dp_hook.c`, `details_pane.c`. Found by the smoke: Nautilus' view types are registered
  after the window exists (D10). Smoke round `dp_round` (26 checks): every file kind, play/stop/auto-stop,
  folder preview in the pane, several / nothing selected, list view, a second tab and back, width, feature
  off/on (nothing left), the settings tab, 150 selection changes 20 ms apart in a 10 000-file folder.
- **Phase 4 (settings):** "Details Pane" tab with the on/off switch (D9).
- **Phase 5 (hardening):** smoke filter refined for third-party allocations (fontconfig D7, Mesa EGL D11,
  libc/libgirepository frames under the owner's Python extension); the round no longer closes a tab (closing
  one makes that extension keep GTK objects alive at exit). `SMOKE_PERF=1` runs the smoke on an optimised
  build without sanitizers for timings. README section, build dependencies (Fedora/Debian/Arch, RPM spec).
- **Main-thread timings** (`SMOKE_PERF=1`, debug log "slow main-thread step", 4 runs): a selection update takes
  ≤ 14 ms wall; building rows ≤ 7 ms of main-thread **CPU** per step. 0–3 steps per run (of ~60) took 17–21 ms
  **wall** time while using only 4–7 ms of CPU — the main thread was waiting, also with thumbnail generation
  switched off; the cause is not identified (not our CPU work; candidates: allocator or other library locks
  shared with the worker threads). **Open item.**
- **Final:** `tools/check-safety.sh` all PASS (strict, `-fanalyzer`, scan-build, ASan+UBSan, valgrind,
  coverage); full smoke `smoke-20261114-201555` **PASS** (all features; details pane 26/26).
- **Owner's first run (2026-11-14):** Files aborted at start ("schema … does not contain a key named
  'details-pane-enabled'"): the home-folder schema (README: Development) was older than the module. Fixed for
  everyone: `nu_settings` now checks that the installed schema has every key it reads and otherwise behaves like a
  missing schema (defaults + one warning) — test `settings-outdated-schema` with a schema missing one key.
  Safety: all PASS.
- Not covered by unit tests (needs a display / Files): `dp_pane.c`, `dp_hook.c`, `dp_thumb.c` — exercised by the
  smoke round and the ASan demo stress instead.

### 13.10 v2 — look options, bottom position (owner, 2026-11-14)

Owner: "lets perfect it and add some settings" + screenshot of the preview box. Decisions (asked):

| # | Decision |
|---|---|
| P10 | **Multi-selection stack = the folder-preview stacked look** (same renderer, `fp_composite_frame`), with the pane's **own copies** of its options: depth effect, shadow, rotation, keep aspect ratio, bottom fade. Not copied: border (off) and corner radius (fixed default). |
| P11 | The translucent **card behind each stacked item** (icons of files without a thumbnail) is optional. |
| P12 | **Preview box:** corner radius and **margin = space around the box**. |
| P13 | "Sidebar" = **the details pane**: border on/off; margin (space around the pane, which then floats as a card), padding (inside), corner radius. |
| P14 | **Position: right or bottom**; bottom = Windows 7 style: a wide strip, preview left, name/type next to it, the groups as columns (permissions as chips), height draggable and remembered. |
| P15 | Optional **line under Files' header bar while the pane is shown**, only under the content header (not the navigation sidebar's). |

Settings keys (pending + Apply, except the height, which is UI state like the width):

| Key | Type | Default |
|---|---|---|
| `details-pane-position` | enum right / bottom | right |
| `details-pane-height` | i 120–600 | 220 (UI state) |
| `details-pane-border` | b | true |
| `details-pane-margin` | i 0–24 | 0 |
| `details-pane-padding` | i 6–36 | 18 |
| `details-pane-radius` | i 0–24 | 0 |
| `details-pane-header-border` | b | false |
| `details-pane-preview-radius` | i 0–32 | 12 |
| `details-pane-preview-margin` | i 0–32 | 0 |
| `details-pane-stack-depth-effect` | enum (folder preview's) | blur |
| `details-pane-stack-shadow` / `-rotation` / `-keep-aspect` | b | true / true / true |
| `details-pane-stack-fade` | i 0–100 | 0 |
| `details-pane-stack-card` | b | true |

Implementation: `FpCompositeItem` gets an optional borrowed texture (used instead of a path), so icons go through
the same renderer; the stack is rendered in a worker. The pane's look is CSS generated from the settings (one
provider); its border replaces the paned's separator line (the paned is ours). The header line is a CSS class
on Nautilus' content `AdwHeaderBar` (inside `NautilusToolbar`), added only while the pane is shown and removed on
hide / feature off. Bottom: our paned turns vertical; DpPane switches to a horizontal layout.

Phases: 1 settings + compositor textures + stack renderer (tests); 2 pane look + bottom layout (demo renders);
3 hook (position, height, header line, border); 4 settings tab; 5 smoke round, safety, docs.

### 13.11 v2 results (2026-11-15)

- **Phase 1:** 15 schema keys (+ `nu_settings_set_details_pane_height`); `FpCompositeItem.texture` (test: a
  texture draws exactly like its file); `dp_stack.c` renders the pane's stack with `fp_composite_frame` in a
  worker (existing thumbnails, else the icon card made on the main thread). Settings tests pass.
- **Phase 2:** `DpPaneStyle` (one CSS provider generated from the options; the pane draws the border that
  replaces our paned's own line), right/bottom layouts (`dp_pane_set_layout`), demo `DP_DEMO_STYLE` /
  `DP_DEMO_BOTTOM` renders.
- **Phase 3:** hook: paned orientation per position, height saved, `dp-header-line` CSS class on Nautilus' content
  `AdwHeaderBar` only while the pane is shown and the option is on (removed on hide / off / uninstall); driver
  `dp-png` renders the test window (reviewed: floating card, bottom strip, stack).
- **Phase 4:** Details Pane tab: groups Pane, Preview, Several Selected.
- **Phase 5, found by the smoke:**
  - A video stopped right after selecting another one: once a SEGV inside GstPlay's own thread, once a
    **hang** (main thread in `gst_play_dispose` → `g_thread_join`; GstPlay's thread waiting for playsink's lock,
    held by a thread opening ALSA's PipeWire device, which never returns in the private test session without a
    sound server; stacks taken with `eu-stack`). The smoke session now uses GStreamer's `fakeaudiosink`
    (`GST_PLUGIN_FEATURE_RANK`): 5 of 5 rounds clean afterwards. The pane also releases a stopped player 1.5 s
    later instead of at once (and at once on feature shutdown). **Real-world note:** if the audio system
    hangs, GTK's video player can freeze Files when a preview is stopped; the preview starts muted, but GTK
    still opens the audio output.
  - `-fanalyzer`: stack bounds made explicit; valgrind: a glycin (rayon/crossbeam) thread-local at exit,
    suppressed as third-party.
  - The sidebar-drives OS-menu popover leak (`gdk_popup_layout_new` under `show_os_menu`) appeared in 1 of 3 full
    runs (also once in v1): intermittent, GTK-owned, from that feature's test step — not changed here.
- **Final:** `check-safety.sh` all PASS; full smoke `smoke-20261115-002449` **PASS** (details pane 29/29).

### 13.12 v3 — icon size, snug media, a real stack, Windows 7 summary (owner, 2026-11-15)

Owner (with 4 screenshots): icons and folders have different sizes → an **icon size** option (slider 16–256 px,
steps of 16); **media fit snug** in the preview box (no inner padding); in the stack, **icons get smaller towards
the back like media**, scaling with the icon size; **the front item sits at the bottom** (a tall picture behind
hung below it); the **bottom position must be a short summary** like Windows 7 (small thumbnail, name, type, a
few properties) instead of the full columns. The owner was away; Claude decided the details below (marked C).

| # | Decision |
|---|---|
| P16 | `details-pane-icon-size` (i, 16–256, steps of 16, default 128) sizes every icon in the preview box: file icons, plain folders and folder previews, and icons in the stack (the front one; the 2nd and 3rd scale with it). |
| P17 (C) | "Media" = anything with a thumbnail (pictures, videos, audio covers, PDFs, documents): the **box takes the thumbnail's shape** and the thumbnail fills it edge to edge (rounded by the box's radius), up to the box's maximum height; icons keep the fixed-height box. |
| P18 | Stack: pictures sit on their card's **bottom edge** (`FpStyle.bottom_align`, pane only — folder previews and their cache keys unchanged); icon items are drawn smaller per step back (× 0.85, like the cards' inset), so they look stacked too. |
| P19 (C) | Bottom position = **Windows 7 summary**: thumbnail box as tall as the strip, name (bold) and type next to it, then the key properties as "Label  value" pairs in columns (rows = what fits the height); no group headings, no chips (your access as one "You can" pair). Default strip height 112 px (range 72–400). Pairs by kind: size / contents, modified; image: dimensions, taken, camera; video: duration, dimensions, codec; audio: duration, artist, album; PDF: pages, title, author; several: size, contains, location. |

#### 13.12 results (2026-11-15)

- **Settings:** `details-pane-icon-size` (rounded to steps of 16 when read; the slider snaps); the bottom strip's
  height range is now 72–400 px, default 112 (a summary strip, not the full columns).
- **Compositor:** `FpStyle.bottom_align` (stacked + keep aspect: pictures sit on their card's bottom edge); test
  `/composite/bottom-align` (front on the bottom edge, nothing below it; off = old look; separate cache key only
  when set).
- **Pane:** `dp_box.c` (media in their own shape, icons in a fixed box of icon size + 48 px); no inner padding
  around media; icons, plain folders and folder previews at the icon size. Stack: front icon at the icon size,
  each one behind ×0.85 and lifted so its top peeks out ~7 % of a card above the one in front (the folder-preview
  cards behind are only raised 4 %, which hid smaller icons completely — seen in the first render); icon textures
  have their card's own shape, so they aren't stretched with "Keep Aspect Ratio" off; a stack of only icons
  (no pictures, videos, PDFs) gets a frame sized from the icon size and a box of its own height instead of being
  stretched to the pane's width (it looked blurry). Bottom: the Windows 7 summary (`render_pairs`).
- **Bug found in Files:** switching right → bottom stored a width as the strip's height (the paned's position
  changed while it was still laid out the old way and counted as a drag) → ~300 px tall strip. Position changes
  are ignored from the switch until the stored size is applied.
- Demo renders reviewed (icon sizes 64/128/256, mixed stacks, snug photo and PDF, the strip); Files renders
  `dp-stack.png`, `dp-bottom.png` from the smoke. The smoke's snug-media check needs thumbnails, which can't be
  made in that session (D8): covered by the demo.
- **Final:** `check-safety.sh` all PASS; full smoke `smoke-20261115-012226` **PASS** (details pane 35/35).

### 13.13 v4 — header options, media in a fixed box, folder-preview look for stacks (owner, 2026-11-15)

| # | Decision |
|---|---|
| P20 | `details-pane-media-fit` (shape / box, default shape): **box** = one fixed box for everything (220 px, or icon size + 48 if larger); a picture touches its edges on one side and is centred on the other (no padding), the rest of the translucent box shows. |
| P21 | `details-pane-title-centered` (b, false): name and type centred (right layout); `details-pane-show-icon` (b, true): the small icon next to the name. |
| P22 | `details-pane-stack-folder-look` (b, false): the stack uses **the folder previews' own look** (border, colour, width, corners, shadow, depth, fade… read live from folder-preview, `fp_view_hook_get_style`), still front-at-the-bottom; the pane's own stack options then don't apply. Icons are drawn as same-size squares so the border frames them like photos. |
| P23 | (C) In a stack, a folder that gets a folder preview is drawn **with its pictures** (the same renderer as the single-folder preview), redrawn once its frame arrives; always on when folder previews apply, no extra option. |

#### 13.13 results (2026-11-15)

- Settings keys + tests; `fp_view_hook_get_style`; pane: fixed-box mode (`CONTENT_FIT_CONTAIN`, box 220 px or icon
  size + 48), centred name / hidden icon, stack in the folder previews' look (live: folder-preview style changes
  redraw it), folder art in stacks (redrawn once a folder's frame arrives; 60 ms coalescing, handlers dropped on
  every redraw / reset). Settings tab: the pane's own stack options grey out while the folder-preview look is on.
- Verified: demo renders (centred, fixed box with a wide photo and a portrait PDF, folder-preview look with
  pictures and with icons); in Files (smoke): `dp-centred.png`, `dp-folder-look.png`, and the owner's own
  Pictures folders stacked with their previews (`dp-folder-art2.png`: Screenshots in front with its pictures).
  Driver: `dp-select add NAME`.
- Fixed on the way: `test-dp-meta` expected the fixtures' modified date to read "Today" (true only on the day they
  were generated).
- **Final:** `check-safety.sh` all PASS; full smoke `smoke-20261115-084600` **PASS** (details pane 39/39).

### 13.14 v5 — a live stack, own media-card options, blurred background, the stalls (owner, 2026-11-15)

Owner's feedback on v4: the folder-preview look was applied to folders and icons (image 16: two folders with white
borders and the fade); it should only apply to media. "Same look" meant having the options to make it look like
that, not reading the folder previews' settings. Plus: why is the stack rasterised; squares for media; adding to a
selection flickers; a blurred background behind pictures; and look into the 17–21 ms stalls.

| # | Decision |
|---|---|
| P24 | The stack is a widget (`DpStackView`) drawn every frame from live layers — theme icons (vector), folder previews, thumbnails — with GSK nodes for tilt, border, corners, shadow (`GskShadowNode` for icons: the shadow of their shape; outset shadow for cards), depth (blur / colour matrix / opacity) and the fade (mask). No worker, no rasterised frame (`dp_stack.c` removed). |
| P25 | Border (on/off, colour, width in px), corner radius: **media cards only**; icons and folders are always plain. `details-pane-stack-folder-look` is removed; a **Copy the Folder Previews' Look** button copies the Folder Preview page's border, colour, width, corners, shadow, rotation, aspect ratio, depth and fade into the pane's own keys (pending until Apply; sizes at 64 px × 4). |
| P26 | `details-pane-stack-media-square` (b, false): media as squares the size of the icons (picture cropped to fill), the icon stack's shape. |
| P27 | Smooth changes: items are matched by URI; ones that stay move to their new place, new ones fade in, removed ones fade out, a thumbnail cross-fades over its icon (220 ms, ease-out; off with GTK's animations setting). While several items stay selected, the stack, the subtitle and the summary stay on screen until the new summary replaces them. The box keeps one shape for 2 or 3 items (no resize when adding one). |
| P28 | `details-pane-preview-backdrop` (b, false): with the fixed box (P20), a picture's or video poster's copy fills the box behind it, scaled to cover, blurred (8 % of the box) and darkened (30 % black). The Settings row is only active with *Inside a Fixed Box*. |
| P29 | (owner, after v5: "this distance on the stack differs") `details-pane-stack-spacing` (i, 0–48 px, default 12), a slider: the distance between neighbouring items' **visible** tops. Icons are measured once (rendered at 64 px, first/last row with alpha > 40/255), so a folder (drawn low in its square) and a document (filling it) are spaced alike; picture cards use their edges. Each one's bottom is also at least the spacing above the one in front's. The visible part is then fitted (shrunk around the front's bottom if needed) and centred. Replaces the fixed 10 % icon peek and the card step. |
| S1 | Stalls: main-thread steps record wall time, CPU time, voluntary / involuntary context switches and page faults (`dp_timing.h`); `DP_STALL_SAMPLER=1` samples the main thread's stack every ms during a step that runs long and logs where a slow step was (`dp_stall.c`, diagnostics only). |

#### 13.14 results (2026-11-15)

- **P24–P27:** `dp_stack_view.c` (layers matched by URI, one animation clock, targets recomputed on resize
  mid-animation), `dp_backdrop.c`; `dp_stack.c` and the pane's icon-card rasterising removed. Card stacks: each
  item behind steps up at its top *and* bottom, icons peek out further than a card's step, and the whole stack
  shrinks towards its bottom centre if a peeking icon would leave the box. Found with the demo: GTK draws a blur
  pushed under a rotation in the wrong place (layers jumped sideways) — effects are now pushed under a plain
  translation with the tilt inside them. Demo: `DP_DEMO_GL=1` (GL renderer, as in Files), `DP_DEMO_GROW=1`
  (adding to a selection: the stack, subtitle and summary stay on screen in between).
- **S1, the 17–21 ms stalls — cause found and fixed.** The new counters showed the slow steps were all
  "render (info)" and *off*-CPU (17–22 ms wall, 5–6 ms CPU, 2–25 voluntary waits, no preemption). The stall
  sampler's stacks: 9 of 17 samples in `__lll_lock_wait_private` under `malloc`/`g_malloc0` while the pane built
  its labels (`gtk_label_new` → controllers), the rest in malloc internals — **glibc malloc lock contention** with
  the worker threads started at the same moment: GStreamer's discoverer (clip.mp4) and poppler (doc.pdf), plus the
  thumbnail load. Fix: a single item's workers (thumbnail, media/PDF readers, folder count) start in an idle after
  the rows and permissions are built. Result, 3 × `SMOKE_PERF=1` dp rounds: no slow "render" step (before: 1–3
  per run, every run); the one slow step left (21 ms, 9 ms CPU, 1 major fault) is FreeType loading a font's
  glyphs the first time a size is used (`FT_Load_Glyph` under `pango_layout_get_size`), once per run.
- Smoke (dp round, 50 checks in perf runs): live stack, adding without reset, square media, media borders, folders
  with their pictures stacked plain (`dp-folder-art.png`), Wallpapers as cards with thumbnails
  (`dp-stack-media.png`), squares (`dp-stack-square.png`), blurred background (`dp-backdrop.png`). Thumbnail
  checks run in perf runs only (D8: the image loader's child processes inherit the ASan preload).
- `check-safety.sh` all PASS. Full ASan smoke: details pane all checks except the two thumbnail ones (now
  perf-only, see above); one leak flagged = the known intermittent GTK popover leak from the sidebar OS-menu test
  (`gdk_popup_layout_new` under Nautilus' `show_row_popover`), unrelated.
- **P29 (spacing):** the uneven gaps came from spacing the icons' *squares*: a folder icon is drawn in the lower
  part of its square, a document fills it, so a document behind folders showed twice the gap. Now the visible tops
  are spaced; demo renders at 4, 12 and 30 px with folders + a document and with picture cards are even.
- **P15 fix (owner: the header line didn't meet the pane's border):** Files' header bar sits 3 px inside the toolbar
  view's top bar (header y 3–43, top bar 0–46, content from 46; measured with the new driver command `dp-geom`), so
  the line drawn on the header bar ended 3 px above the pane. It is now drawn on the top bar (libadwaita's
  `top-bar` box), which ends where the content starts — also below the tab bar when several tabs are open.
- **Button placement (owner, 2026-11-15: "on the left side of the View Options button", confirmed: directly left of
  ⋮):** the button goes directly before the last `GtkMenuButton` in a `GtkBox` inside the view controls (the owner's
  other extension: grid / list / columns, then ⋮); never inside an `AdwSplitButton` (stock Files), where it stays
  left of the view controls. That extension adds ⋮ after Files builds the header, so placing is retried every
  250 ms for up to 10 s after a window is hooked. Verified in Files (`dp-geom`: prev=MyComputerToggleButton
  next=GtkMenuButton; `dp-header-line.png`).

---

## 14. Feature 7 — Git

Owner's request (2026-11-15), modelled on the Files app's Git integration (pasted docs): information about the
current branch and commits, creating and switching branches, push / pull / sync with progress and git's message on
failure, Git columns in the list view, the repository and branch in the details pane, Open in IDE, plus a
**Clone Repository…** item in the context menu (a dialog: paste the link, press **Clone**) and an **AdwToggleGroup**
in the details pane (right position only) switching between the current details and the Git details.
Prefix `gt_`, log domain `git`, dir `src/git/`, branch `dev-git`.

### 14.1 Decisions (owner, 2026-11-15)

| # | Decision |
|---|---|
| G1 | **Status bar:** a slim bar along the bottom of the folder view, only inside a Git repository (above the details pane's bottom strip when that is used; not under the details pane at the right). Adds UI only. |
| G2 | **Engine: the installed `git` command**, run in the background (`GSubprocess`), so SSH keys, credential helpers and `gh` logins work exactly like in the terminal. No new build dependency. |
| G3 | **Authorization:** when git needs credentials it doesn't have, a **username / token dialog**; what is entered is handed to git for that one run and saved by the user's credential helper if one is configured (never written by us). |
| G4 | **Progress:** our own progress indicator on the status bar; clicking it lists running and finished operations (push, pull, sync, fetch, checkout, clone) with progress and, on failure, git's full message. |

### 14.2 Behaviour

1. **Repository detection** (native folders only, PLAN rule: never block on network paths): `git rev-parse
   --show-toplevel --absolute-git-dir` for the slot's folder, async, cached per folder; a file monitor on the repo's
   `HEAD`, `index` and `refs/` (and `packed-refs`) refreshes the bar, columns and pane. Reads run with
   `GIT_OPTIONAL_LOCKS=0` (never take `index.lock` from the user's own git), `LC_ALL=C`, a timeout, and are
   cancelled when the folder changes.
2. **Status bar** (G1), left to right:
   - **Branch button** (branch icon + name; detached HEAD: short hash) → **Branches** popover: search entry, local
     branches (current one ticked) and remote branches; selecting one checks it out (a remote one: a tracking local
     branch); a **Create** button (name entry, from the current commit, switch to it).
   - **Commit counts** `↑2 ↓1` (ahead / behind the upstream; "no upstream" otherwise) → popover with **Push**,
     **Pull** and **Sync** (fetch: updates the counts without changing anything else), and the last commit (short
     hash, subject, author, relative date).
   - **Progress** (G4): a spinner with the number of running operations, or the last result; its popover lists
     operations with their progress (git's `--progress` lines) and, on failure, git's message (selectable text,
     copy button).
   - **Open in IDE** (`code`, `zed`, GNOME Builder… detected from installed apps; chosen in Settings).
3. **Git columns** (Files' public column + info providers): **Git Status** (Modified, Added, Deleted, Renamed,
   Untracked, Ignored, Conflict; folders: "Contains changes"), **Last Commit** (subject and date), **Commit Hash**
   (short), **Commit Author**. Shown and hidden with Files' own *Visible Columns* (right-click the column headers).
   Per folder, one `git status --porcelain=v2 -z` and one bounded `git log --name-only -z` walk fill the values for
   all files at once (cached per folder + HEAD; unknown values stay empty rather than blocking).
4. **Details pane** (right position only): an **AdwToggleGroup** *Details | Git* at the top, shown only inside a
   repository. *Git*: repository name and path, current branch and upstream (↑/↓), last commit, the selected item's
   Git status and last commit (hash, author, date, subject). The choice is remembered. At the bottom position no
   toggle (the strip stays the short summary).
5. **Clone Repository…** in the folder background context menu (writable native folders): a dialog with the URL
   (pasted; HTTPS or SSH, validated), the new folder's name (from the URL, editable; must not exist) and a **Clone**
   button. Progress in the status bar's progress list (also outside a repository while a clone runs); when done the
   new folder is selected.
6. **Authorization** (G3): every network operation runs with `GIT_TERMINAL_PROMPT=0` (git never waits for a
   terminal). If it fails for want of credentials (HTTPS), the dialog asks for username and token (password field;
   GitHub: a personal access token, with a link to create one) and the operation is retried once with them passed
   through a one-shot credential helper reading them from the child's environment (not its command line, so
   they never show in process lists); git then asks the user's configured credential helper to store them. SSH
   failures show git's message with instructions (add the key to the agent / to GitHub).
7. **Never** changes a repository except on an explicit click (checkout, create branch, push, pull, clone); no
   automatic fetch. Checkout with conflicting local changes: git refuses, its message is shown.

### 14.3 Settings keys

`git-enabled` (b, true), `git-status-bar` (b, true), `git-ide` (s, desktop ID or "" = first detected),
`git-pane-view` (enum details | git: last choice in the pane).

### 14.4 Phases

| Phase | Work | Acceptance |
|---|---|---|
| 0 Spike | Bar placement (in our paned's start side under the tab view, or Files' toolbar view; Files' own narrow bottom bar; the details pane's bottom strip); column + async info provider in Nautilus 51 (columns appear in *Visible Columns*, async `update_file_info` with a handle); background menu item; the one-shot credential helper and the "needs credentials" detection against a local HTTP git server (`git http-backend`) with basic auth; `AdwToggleGroup` in the pane; timings of status / log on a big repository on the NTFS drive. | Every question answered; anything infeasible reported before building. |
| 1 Core | `gt_repo.c` (detection, cache, monitors), `gt_run.c` (async git runner: env, timeout, cancel, progress lines, error text), parsers (porcelain v2, branch list, ahead/behind, log records); unit tests on temporary repositories. | Tests + `check-safety.sh` pass. |
| 2 Status bar | Bar, Branches popover (switch, create), push / pull / sync, progress popover, Open in IDE; debug driver (`gt-dump`, `gt-branch`, `gt-op`). | Works in an isolated Nautilus on a test repo with a local remote; smoke clean. |
| 3 Columns | Column + info providers, per-folder batch reads, refresh on change. | Columns correct in a test repo (every status kind); no stall browsing a big repository. |
| 4 Details pane | Toggle group + Git view (needs a small hook from the details pane: an optional "Git" page). | Owner reviews the look. |
| 5 Clone + auth | Context-menu item, clone dialog, credentials dialog + retry. | Clone from a local server with and without credentials; wrong token → git's message. |
| 6 Settings, hardening, docs | Settings tab "Git"; smoke round; `check-safety.sh`; README. | All PASS. |

### 14.5 Phase 0 findings (2026-11-15, Nautilus 51.1 / GTK 4.24 / libadwaita 1.10 / git 2.56)

Spike: `src/git/git.c`, **inert unless `NU_GT_SPIKE=1` and `GSETTINGS_BACKEND=memory`** (the module is the
owner's live extension through the symlink); smoke `NU_GT_SPIKE=1 SMOKE_ONLY=gt` with a test repository (committed,
modified, added, untracked, ignored, a folder with changes).

1. **Columns (public API): work.** `get_columns` is asked when the list view is shown; four columns with our
   attributes appear and can be made visible (`org.gnome.nautilus.list-view default-visible-columns`, i.e. Files'
   *Visible Columns*). The async info path works: `update_file_info` returns `IN_PROGRESS`, one `git status` per
   folder fills every waiting file, `nautilus_info_provider_update_complete_invoke` → values shown (Ignored /
   Modified / Added / Untracked; a folder with changes inside: Modified). Note: with all four on, a narrow list view
   squeezes the Name column (Files' own behaviour); ours stay off by default.
2. **Background menu (public API): works.** `get_background_items` is called for every folder Files opens (also
   outside repositories), so *Clone Repository…* is a plain menu item. (Popovers aren't in window snapshots: the
   menu itself is checked by hand in Phase 5.)
3. **Status bar placement.** The slot is not a box: `NautilusWindowSlot` → `GtkStack` with pages for the normal view
   (a vertical box with `NautilusFilesView`), an empty/error `AdwStatusPage`, and the owner's other extension's
   Miller-columns view (`MillerCanvas`). A bar inside one page would vanish on the others. **Under the tab view**
   works: a vertical box `[AdwTabView][bar]` as the details pane's paned start child — the bar spans the folder view
   only (not the pane), follows the active tab, sits under every page kind, and Files' floating "selected" label
   stays above it (`gt-bar-grid.png`). → Phase 2: one shared helper wraps the tab view once (`src/common`), used by
   both the details pane (its paned) and the Git bar, so either works without the other.
4. **AdwToggleGroup**: available (libadwaita 1.10), toggles by name.
5. **Authorization** (local smart-HTTP server with basic auth): with `GIT_TERMINAL_PROMPT=0` git fails at once —
   no credentials: `fatal: could not read Username for '…': terminal prompts disabled`; wrong ones: `fatal:
   Authentication failed for '…'`. The one-shot helper `-c credential.helper='!f() { test "$1" = get && printf
   "username=%s\npassword=%s\n" "$NU_GIT_USER" "$NU_GIT_TOKEN"; }; f'` with the values in the child's environment
   works (clone, then push), and git then stores them through the user's own helper (tested with `store`).
   **The owner has no credential helper configured**, so entered tokens would not be remembered: Phase 5 offers
   "Remember" via `git-credential-libsecret` if installed (not installed now: `dnf install git-credential-libsecret`)
   or `gh auth setup-git` (gh is installed). The owner's remotes use SSH: runs get `SSH_ASKPASS_REQUIRE=never` and no
   terminal, so ssh fails with its message instead of waiting.
6. **Timings** (NTFS drive, warm cache): the owner's repositories are small (≤ 187 tracked files; Angular ones with
   `node_modules`, which status skips as ignored): rev-parse 4–9 ms, status 15–26 ms, last-commit walk ≤ 39 ms. The
   **first status after a cold cache took 0.2–1.2 s** → always async, cancellable. Synthetic 30 000-file repository
   with 200 commits: full status 42–50 ms, one folder's status 10 ms, one folder's last-commit walk ~20 ms.
   Repository detection per folder will walk up looking for `.git` (stat only, no process) and spawn git only
   inside repositories, since Files asks the info provider about every folder.
7. **Found in the spike:** `gtk_window_get_toplevels()` is borrowed — unref'ing it (a `g_autoptr`) broke Files'
   window list and crashed the next user of it; optimised `-Warray-bounds` caught reading past an empty string.

### 14.6 Phase 1 results (2026-11-15)

- `src/git/` core library `gt-core` (GLib/GIO only): `gt_parse.c` (porcelain v2 status with branch / upstream /
  ahead-behind, per-path state with "contains changes" for folders and the state of untracked / ignored folders for
  what is inside them; branches from `for-each-ref`; last commit per item of a folder from one `log --name-only -z`
  walk, refcounted commits; error kinds; progress lines; clone URL validation and folder name), `gt_repo.c`
  (repository root by stat only, `.git` files for worktrees / submodules, stops at filesystem boundaries; relative
  paths), `gt_run.c` (async `git`: LC_ALL=C, own session — no terminal —, prompts and askpass off, optional locks off
  for reads, progress lines to a callback and out of the error text, timeout and cancel, one-shot credentials from
  the child's environment).
- Found by the tests: killing git on a timeout left its children (here `sleep`; in real use ssh / remote helpers)
  holding the pipes, so the run never ended → the whole process group is killed (git leads its own session), only
  while something still holds the pipes (never a reused id).
- Tests: `test-gt-parse` (6) and `test-gt-git` (5: detection incl. a linked worktree and a fake `.git`; status / log /
  branches on a real repository, no `index.lock` left; a failing command; timeout and cancel incl. before start;
  progress over file:// clone; credentials against the local smart-HTTP server: none → needs credentials, wrong →
  refused, right → clone + push, nothing kept afterwards). Tests run git without the user's configuration.
- `check-safety.sh` all PASS; coverage gt_parse 92 %, gt_repo 89 %, gt_run 96 %.

### 14.7 Phase 2 results (2026-11-15)

- **Shared content column** (`src/common/nu_content.c`): wraps Files' tab view in a vertical box where it is (toolbar
  view content or a paned child), reference-counted; the last release puts the tab view back. The details pane now
  puts the column (not the tab view) into its paned; the Git bar is a bottom bar of the column. Either feature
  works without the other; details-pane smoke still 50/50 after the change.
- `gt_info.c` (per repository, shared by windows: `status --branch --untracked-files=no` + `log -1`, re-read when
  the git folder changes — HEAD, index, refs, packed-refs, FETCH_HEAD; worktrees: their own git folder + the common
  one — coalesced 250 ms, lock files ignored), `gt_ops.c` (operations list for the progress popover; running ones
  are never killed on feature off: a push or checkout stopped halfway could leave the repository half done),
  `gt_ide.c` (installed IDEs by desktop ID; the owner's VS Code is `com.microsoft.VSCode.desktop`), `gt_bar.c`
  (the bar: branch popover with search, local / remote sections, Create; counts popover with the last commit,
  upstream, Push / Pull / Sync; progress popover with git's message and a copy button; Open in IDE), `gt_hook.c`
  (one bar per window, follows the active tab's location; native folders only), branch icon bundled as a resource
  (no theme has one). Settings keys `git-enabled`, `git-status-bar`, `git-ide` (tab in Phase 6).
- Behaviour choices: Pull is `--ff-only` (never a merge or conflict nobody asked for; git explains when it can't);
  Sync is `fetch` (changes nothing else); the first Push of a branch publishes it on `origin` (else the first
  remote) with `--set-upstream`; switching to a remote branch uses `git switch --guess NAME` (the local branch, or a
  new one tracking the remote). Progress text only while something runs (narrow column with the pane open).
- Smoke round `gt_round` (28 checks; repository with a local bare remote and a second clone): branch, counts,
  Sync (↓1), Pull, a commit made outside Files seen through the monitor (↑1), Push, Create + publish
  `topic/smoke`, switch to `origin/feature`, a failing switch (git's message, branch unchanged), back to main, a
  subfolder, a folder outside any repository (hidden), bar off / on, feature off / on. Renders: `gt-bar.png`,
  `gt-bar-pane.png`.
- Unit test `test-gt-info` (info shared, a commit made outside seen via the monitor, fetch → ↓1, pull --ff-only
  refused when diverged, push, detached HEAD, released info forgotten, a folder that is no repository).
- `check-safety.sh` all PASS.
- Test driver flake seen twice in 5 runs: one `gt-expect` right after opening the repository from outside it got
  no answer (not a failure, just missing); not reproduced with a log line added (kept as a debug message, "driver
  read: …", to show next time whether the Git handler saw the command).
- Valgrind found: (1) `test-gt-info` waited for "the next read", which under valgrind's slowdown can be a read that
  started before the change → it now waits for the expected state; (2) a third-party leak in `test-dp-meta`:
  libsrt (GStreamer's SRT plugin, dlopen'ed by decodebin) allocates in a C++ static initializer — suppressed
  narrowly (`libsrt-static-init`). Then `check-safety.sh` all PASS.

### 14.8 Phase 3 results (2026-11-15)

- `gt_columns.c`: one type implementing Files' public column and info providers (registered in the module's type
  list). Columns **Git Status**, **Last Commit** (message), **Commit Hash** (short), **Commit Author**; off by default
  (Files' *Visible Columns*). Per folder one `git --literal-pathspecs status --porcelain=v2 -z
  --untracked-files=normal --ignored=matching -- <folder>` and one `git log --name-only -z -n 5000 -- <folder>`
  (run at the root, in parallel) answer every file of the folder; files asked for meanwhile wait (IN_PROGRESS +
  `update_complete_invoke`). Clean tracked files show an empty status; untracked / ignored files no commit;
  folders the last commit of anything inside and "Contains changes".
- Freshness: the answers are re-read when Files asks again more than 2 s after the last read (a file changed, or
  the folder is shown again) and when the repository changes (the shared GtInfo's git folder monitor: commit,
  checkout, stage…); after a re-read only files whose values changed are invalidated
  (`nautilus_file_info_invalidate_extension_info`), so Files' re-asks are answered from the new read (no loop).
  Folder answers unused for 2 min and "is this folder in a repository" answers after 30 s are dropped.
- Only native folders inside a repository start git (stat-only detection, cached); hidden files aren't asked about
  by Files (not shown). Feature off: no answers (the columns stay listed, empty).
- **Regression found by the smoke (from Phase 2's shared column):** folder-views looked for Files' tab view at most
  12 levels deep, and the column (plus the details pane's paned) put it deeper, so after switching folder views off
  and on existing tabs were not re-attached (and its driver's `fv-view` failed). Both searches now go 30 deep, like
  the details pane's.
- Smoke: 11 column checks in `gt_round` (values through Files' own `nautilus_file_info_get_string_attribute`):
  clean files, a folder's last commit, untracked, ignored, modified, "Contains changes" — made from a terminal — then
  a terminal commit updates message, author and status. `gt-columns.png`.
- Full ASan smoke (every round): all functional checks pass (folder views 86 tab checks / 0 wrong, details pane 48,
  git 39); the one flagged leak is the known intermittent GTK popover leak of the sidebar OS-menu test (Nautilus'
  `show_row_popover`).
- `check-safety.sh` first FAILED (asan, valgrind, coverage: the module test) — the Phase 3 commit was made before
  reading that result (corrected in the next commit): the module now lists 3 types (expected 2), and the test calls
  `cancel_update` with a handle the provider never handed out, which the columns provider treated as its own
  (it would have written into it). Fixed: handles handed to Files are tracked and unknown ones ignored; the test
  expects 3 types and checks the Git column provider (4 columns, `nu_git_status`). Then all PASS.

### 14.9 Phase 4 results (2026-11-15)

- **Details pane extra view** (generic, no Git code in the pane): `dp_pane_set_extra (title, func, on_selected)` — a
  page builder for what is shown — and `dp_pane_set_extra_selected`; an `AdwToggleGroup` "Details | <title>" at the
  pane's top, only at the right and only when the builder returns a page; the page replaces the detail groups (the
  preview and the name stay). `dp_pane_build_group` builds groups in the pane's own look for such pages.
- **Git page** (`gt_page.c`, plugged in by the Git feature as "Git"): **Repository** (name, location, branch or
  detached / no commits, upstream or "None (not published)", commits to push / pull, last commit, by, when) and
  **Selected Item** (status — Unchanged / Not in Git / Modified… —, path, last commit, hash, by, when),
  **Selected Items** (count and how many of each state) or **This Folder** (nothing selected; nothing extra at the
  repository root). Re-read when the repository changes; a superseded read is never applied.
- The choice is remembered: key `git-pane-git` (UI state, `nu_settings_set_git_pane_git`); every pane follows it.
  Feature off removes the toggle.
- Smoke (`dp-extra on|off`, the pane's description now covers the page): 14 checks — the toggle, the repository
  rows, a clean then a modified file, two items, a subfolder, bottom position (no toggle), back, outside a
  repository (no toggle), the choice kept. `gt-pane-git.png`.
- **Found in the test itself:** `gt-expect 'shown=0'` also matched `progress-shown=0`, so since Phase 2 the
  "outside any repository" checks passed whatever the bar did — and the folder used was inside this checkout's own
  repository (the logs live in it), where the bar correctly showed that repository. The field is now `bar=`, and the
  outside folder is a temporary folder outside the checkout; the bar is really hidden there.
- Details-pane smoke still 50/50; `check-safety.sh` all PASS.

### 14.10 Owner's report after Phase 4 (2026-11-15)

- **Crash (SIGSEGV) in the owner's Files** in a repository without remotes: the bar's `on_remotes` split git's empty
  output — `g_bytes_get_data` gives NULL for no data — and read the result (`g_strsplit: assertion 'string != NULL'`
  then the crash; core dumps of 4 restarts). Fixed; every other reader of git's output goes through the parsers,
  which take empty input. Smoke: a repository without any remote (`local`), bar shown, `remote=-`.
- `g_file_info_get_is_hidden … should not be reached` (also in the owner's log): the details pane's folder count
  used GLib's convenience getters, which log when a file system leaves out an attribute that was asked for. All of
  them (details pane, folder views' prefetch, icon store, folder-preview SVG size) now use the attribute getters.
- **The bar below the details pane's bottom strip** (owner): with the pane at the bottom the bar is a bottom bar of
  Files' content toolbar view, across the whole width, below the strip; at the right it stays under the folder view
  (G1). Moves live with the pane's position. Smoke `at=bottom` / `at=column`, `gt-bar-bottom.png`.
- `check-safety.sh` all PASS; full ASan smoke: folder views 86 / 0 wrong, details pane 62, git 45, no "should not be
  reached" in the log; the flagged leak is the known sidebar OS-menu popover one.

### 14.11 Design changes after Phase 4 (owner, 2026-11-15, images 22–30)

| # | Change |
|---|---|
| G5 | Git view: a **branch card** replaces the preview (branch, HEAD chip, last commit's message, author · time, "Mainline: origin/main · N ahead, M behind" — origin's default branch, else origin/main, origin/master, main, master —, the selected item's state); below it the **history** from HEAD (300 commits, topo order) with a **graph** of the branch lines (merges as rings, a colour per branch line) and branch / tag chips (current green, other local red, remote neutral, tags yellow; they wrap). |
| G6 | `git-history-graph` (b, true): off = a plain list (chips at the end of each row). In a new **Git** settings tab (with the feature switch and the status bar; the rest of the tab in Phase 6). |
| G7 | Hovering a commit (500 ms) opens a **card**: the whole message (title + body), a copy button (the full hash), the hash and parent hash(es), author · time, "N files changed · +a −d" (merges: against the first parent). A popover rather than a tooltip, so the copy button can be clicked; it stays while the pointer is over the row or the card. |
| G8 | The bar: the header bar's padding all round (6 px, buttons at their normal height, 46 px). Its popovers open upwards (inside the window); 12 px padding; the branch list's rows line up with the search field. Push / Pull / Sync are soft icon buttons (arrows, refresh), the counts in their tooltips. |

Implementation: the details pane's extra view takes an optional header (shown instead of the preview box) and a
describe function; `gt_history_parse` / `gt_graph_layout` (pure, unit-tested: a merge, decorations incl.
origin/HEAD left out, a root, a straight line, empty input). Driver `gt-card N`. The card is closed when the history
leaves the screen (a row freed with the card attached made GTK warn). Smoke: 19 pane checks (card, mainline,
history, chips, hover card with message and stats, modified item, two items, plain list), Git tab opened.
- `check-safety.sh` all PASS; full ASan smoke **PASS** (folder views 86 / 0 wrong, details pane 67, git 45).

### 14.12 Phase 5 results (2026-11-15) — Clone Repository…, sign-in

- **Clone Repository…** (`gt_clone.c`; the menu item on the same provider type as the columns, so Files' module
  test still finds every type an info provider): in the background menu of writable native folders when `git` is
  installed (looked up once). Dialog: Repository URL (filled from the clipboard when it holds a Git URL and the field
  is empty), Folder Name (from the URL until edited), "Into …", Clone (only for a cloneable URL and a free, plain
  name; the reason is shown). Runs `git clone --progress -- URL NAME` as an operation in the folder; **outside a
  repository the bar shows just the progress** (while a clone runs and for 2 min after); when it is done the new
  folder is **selected** (retried while Files picks it up).
- **Sign-in** (`gt_auth.c`, G3): an operation that failed because git needed credentials or they were refused opens
  "Sign In to <host>" (host from git's message; GitHub: a personal-access-token hint and a link to create one) with
  Username and Token; the operation runs again with them (one-shot helper, never the command line); refused again →
  the dialog comes back ("The remote refused them."). **Remember**: with the user's own credential helper, git
  stores them itself (said in the dialog); with `git-credential-libsecret` installed, a checkbox stores them in the
  keyring and sets git's credential helper to libsecret (the user's global git config — only when ticked); with
  neither (the owner's machine now) the dialog says they are used this time only and how to have them remembered.
  The bar uses it for push / pull / sync, the clone dialog for clones.
- Operations keep their command for a retry (`gt_ops_retry`), git's raw message (the sign-in target) and when they
  finished.
- Smoke (52 git checks): the dialog refuses "not-a-url" and a plain path; a local clone into a folder outside any
  repository (bar shown with the progress, folder selected); the same name again is refused; a clone from the local
  smart-HTTP server with basic auth: dialog → wrong token → "refused" → right token → cloned and selected. (The
  driver splits "URL NAME" at a space and this checkout's path has one, so the clone source is copied to the temp
  folder.)
- `check-safety.sh` all PASS; full ASan smoke **PASS** (folder views 86 / 0 wrong, details pane 67, git 52).

### 14.13 Owner's report: "git took too long and was stopped" (2026-11-15)

- The bar's background read gave up after 20 s in one of the owner's repositories (a cold file cache on the NTFS
  drive). Reads now get 2 minutes (bar, columns, Git view).
- **Error state:** a **refresh button** next to the branch button (and in the Git view's card, which shows git's
  message) reads the repository again.
- **Loading:** an `AdwSpinner` instead of the branch icon ("Loading…") in the bar, and in the Git view's card, while
  the repository is read for the first time or again after an error (not on routine re-reads after a commit, so it
  doesn't flicker); a spinner in place of the history until it is in. `GtInfo` has a "reading-changed" signal.
- Smoke: a broken index (`git status` fails) → "Git error" + refresh; repaired + refresh → back; a repository whose
  first read takes 4 s (a slow fsmonitor hook — in the temp folder: git runs it through the shell and this checkout's
  path has a space) → spinner in the bar and the card, then the branch. Git 61 checks; full ASan smoke **PASS**
  (folder views 86 / 0 wrong, details pane 69, git 61); `check-safety.sh` all PASS.

### 14.14 Phase 6 results (2026-11-15) — settings, docs, hardening

- **Settings → Git:** "Open In" (First Installed (<name>), or any installed IDE by desktop ID; pending until Apply).
  Smoke: choosing Builder switches the bar's button; a desktop ID that isn't installed falls back to the first one.
- **README:** Git section (status bar, columns, Git view, clone, sign-in, limitations), features table, settings
  table, requirements (git), project layout, `SMOKE_ONLY=gt`. RPM spec: `Recommends: git-core`; `git-core` and
  `python3` for `%check`.
- **Main-thread timings** (`SMOKE_PERF=1`, stall sampler, a 216-commit history with merges):
  - Building the history's rows took ~20 ms in one go → added 40 per main-loop turn.
  - Every selection change rebuilt the whole Git page (card, history, git reads), also while the Details view was
    shown: "show" steps of 20–70 ms. The pane now only asks whether the extra view exists (stat only) on every show
    and builds its page only while it is the view shown; within the same repository the page is kept and only its
    selection line is read again.
  - What remained (~20 ms when a Git page is made) was **starting git**: GLib forks the whole of Files for each git
    process whenever posix_spawn can't be used (a child_setup function, a working directory, or closing the parent's
    file descriptors in the child — the default, kept: git shouldn't inherit Files' files). git is now started
    through the `setsid` program (no child_setup; falls back to it without the program) with `git -C <folder>` (no
    working directory), **from a worker thread**; its output is read on the main context as before. Process-group
    kills on timeout / cancel unchanged (setsid execs git in place). After this, the sampled slow steps were the
    test session's own debug logging and freeing an old page when moving to another repository.
- Smoke `gt_round`: 63 git + 22 pane checks (incl. the long history: 216 commits, 2 lanes).
- **Found by the final full ASan runs:**
  - The Git card's selection line could show a stale state ("Unchanged" after a change): an older, slower selection
    read could land after a newer one. Selection reads now carry a generation; only the newest is applied.
  - A Git setting change re-applied everything (every pane's Git page rebuilt, the installed IDEs looked up again),
    which kept the main loop busy for about a second under ASan — long enough for the test driver's next command to
    overwrite one it hadn't read yet (the "missed command" flake of §14.7). Only what changed is applied now.
  - The sidebar's OS-menu test failed once ("OS menu UNAVAILABLE"; passed on the re-run and before): intermittent,
    in the sidebar test, not Git.
  - A 96-byte leak allocated by libwayland-client when GTK presented the Git view's hover card (like the sidebar's
    known popover leak, GTK's own Wayland objects of a popup it showed); the popover itself isn't leaked. The smoke's
    leak filter now counts libwayland-client allocations as third-party (a leaked popover would still show as its
    widget).
- **Final:** `check-safety.sh` all PASS; full ASan smoke: folder views 86 / 0 wrong, details pane 70, git 63 — PASS
  with the filter above; Git rounds under ASan twice clean after the fixes.

---

## 15. Feature 8 — Copy dialog

Owner's request (2026-11-30): a copy dialog for Files, inspired by TrustCopy (github.com/DigitGram/trustcopy:
verified copies, temp-name-then-rename, safe moves, conflict comparison, queue, speed graph), **its own process**,
switched on and off in our Settings, looking like the "File copy, redesigned for Windows 11" concept image (compact
view by default; *More details* expands it; several transfers stack as a queue; light and dark). It should replace
Files' move / copy / paste menu entries and keyboard shortcuts.
Prefix `cp_` (in Files) / `cw_` (the copy process), log domains `copy-dialog` / `copier`, branch `dev-copy-dialog`.

### 15.1 What is replaced (and what is not)

Files' menu entries and shortcuts stay **exactly as they are** (same labels, same places); only what they *do*
changes while the feature is on:

| Files' action | Where | With the feature on |
|---|---|---|
| `view.paste` | *Paste* (background menu), Ctrl+V | our copy process copies / moves the clipboard's files here |
| `view.paste_accel` | Ctrl+V, Shift+Insert (the view's shortcut controller) | same |
| `view.paste-into` | *Paste Into Folder* (one folder selected) | same, into that folder |
| `view.copy-to` / `view.move-to` | *Copy to…* / *Move to…* | our folder chooser, then our copy process |
| `view.copy` / `view.cut` (Ctrl+C / Ctrl+X) | | **unchanged**: they only put the files on the clipboard; we only note which was used (cut = move) |

Not replaced: **drag and drop** (Files' drop targets call its copy code directly; no action to catch — C3),
*Paste as Link*, *Move to Trash*, *Restore*, and copies Files starts itself (e.g. *Extract*). Files' **Undo** (Ctrl+Z)
does not know our copies. Files' own paste still runs when: the feature is off, the clipboard holds something other
than files (Files pastes pictures / text as new files), the destination isn't a normal folder (Trash, Recent, Starred,
Search, Network, an archive), or the copy process can't be found (one warning).

### 15.2 Architecture

```
Files process (libnautilus-utils.so)                     own process: nautilus-utils-copy (AdwApplication,
src/copy-dialog/                                         unique: io.github.zyrotec.NautilusUtils.Copy)
  copy_dialog.c  set-up, settings, on/off                src/copier/
  cp_hook.c      UNSUPPORTED: emission hook on             cw_engine.c  GLib/GIO only (unit-tested): scan, copy
                 GSimpleAction::activate, which view,                   (temp name → rename), verify, move, pause,
                 its folder / selection                                 cancel, conflicts, errors, speed / ETA
  cp_clip.c      the clipboard's files + cut/copy        cw_queue.c   jobs, what runs at once, exit when idle
  cp_launch.c    job file + spawn  ───── job file ─────▶ cw_window.c  the window (cards stacked = queue)
                                    ($XDG_RUNTIME_DIR/   cw_card.c    one job: compact / expanded / collapsed
                                     nautilus-utils/     cw_ring.c, cw_graph.c   progress ring, speed graph
                                     jobs/*.job)         cw_conflict.c, cw_error.c   dialogs
```

- **Hand-off:** Files writes the job (operation, destination, source URIs; GKeyFile, temp + rename) and starts
  `nautilus-utils-copy --job FILE` (GSubprocess, from a worker so Files is never forked on its main thread, §14.14).
  GApplication's uniqueness forwards it to the running copy process, which reads and deletes the file. No D-Bus
  service file, works from the dev symlink, no argv limit with 100 000 files. Copies keep going when Files is closed
  or crashes. The process quits a few seconds after its last job is done and its window closed.
- **Finding the binary:** installed in `libexecdir`; the module first looks next to its own real path (the dev build:
  `build/src/copier/nautilus-utils-copy`), then the compiled-in path.
- **Interception (Phase 0):** one `g_signal_add_emission_hook` on `GSimpleAction::activate`. For the names above, the
  action belongs to a Files view when it has an `activate` handler whose user data is a `NautilusFilesView` we know.
  To take over, the hook blocks exactly that handler (`g_signal_handlers_block_matched`, by signal + data) and
  unblocks it from a high-priority idle once the emission is over; to let Files do it, the hook does nothing. Files'
  enabled / disabled logic, menus and shortcuts are untouched. Off = the hook is removed.

### 15.3 Behaviour

1. **Clipboard** (Phase 0, 15.5.3): owned by Files (local) → the files from the `GdkFileList` *value*; cut vs copy
   from the last `view.cut` / `view.copy` we saw, matched to the clipboard's current content (pointer of the
   `GdkContentProvider`). Owned by another app → `x-special/gnome-copied-files` (first line `cut` / `copy`), else
   `text/uri-list` (copy), read async with a timeout. After a cut is handed off the clipboard is cleared (as Files does).
2. **Scan** first (“Preparing…”: counts items and bytes off the main thread), checks free space (warns before
   starting when it won't fit).
3. **Copy** per file into a hidden temp name in the destination (`.name.nu-part`), then rename to the real name: a
   failed or cancelled copy never leaves a half file under the real name and never damages an existing one. Without
   verification: `g_file_copy` (copy_file_range / reflink fast paths, all metadata, symlinks as links, GVfs
   locations such as phones and SMB work). Pause blocks inside the progress callback; cancel deletes the temp file.
4. **Verify after copy** (optional): own read/write loop computing CRC32 of what it reads, then the temp file is read
   back and compared before the rename; a mismatch is reported and nothing is replaced.
5. **Move:** same filesystem → rename (instant, no copying); otherwise copy (+ verify) and delete each source only
   after its copy succeeded. Moving into the same folder does nothing; copying into the same folder makes
   "name (Copy).ext" like Files.
6. **Conflicts:** a dialog comparing both (icon/thumbnail, size, modified date, "newer" / "larger"): **Replace**,
   **Skip**, **Keep Both** (renames "name (2).ext"), for folders **Merge**; *Do this for all conflicts* checkbox.
7. **Errors** (permission denied, disk full, file vanished): **Retry**, **Skip**, **Skip All**, **Cancel**; the card
   ends with "N items could not be copied" and a list.
8. **Safe eject when finished** (shown only when the destination is removable): unmount + eject the drive after the
   job, with a toast on success or "still in use".
9. **Several jobs:** each is a card in the same window (15.4). Jobs reading or writing the same drive wait for each
   other ("Waiting…"); others run at the same time (15.6 Q4).

### 15.4 Look (the concept image; libadwaita, colours from the theme, light and dark)

- **Window:** small `AdwApplicationWindow` (≈ 560 px wide), no header bar; the cards are the content. Closing it while
  copying asks *Stop all transfers?*.
- **Compact card (default):** document icon · *Copying 2 items from **Videos** to **Backup*** (folder names are links
  that open the folder; hover shows the full path; drive name added when needed to tell them apart) · **Pause/Resume**
  and **Cancel** (✕) flat circular buttons. Progress bar (accent) with "67 %" right of it. Line in dim text:
  *125 MB/s • 1 min 15 sec left • 1 of 2 items*. *Now copying: Summer_Vacation_2026_4K.mp4*. Separator, then a
  *˅ More details* row.
- **Expanded card:** progress **ring** with "67 %" / "Complete"; *Now copying* + "1 of 2 items"; **speed graph**
  (area over the last minute, scale labels on the right); a two-column grid: Name, Size (done / total), Progress,
  Time remaining | Source, Destination, Free space, Verification ("On (CRC32)" / "Off"); footer: *˄ Fewer details*,
  **Verify after copy** switch (for the rest of this job), **Safe eject when finished** switch.
- **Queue:** the newest active job stays a full card; the others collapse to one row (icon, title, slim bar, %,
  ˅ to expand). Finished cards show "Done" for a few seconds and go; when the last one goes, the window closes.

### 15.5 Phase 0 findings (2026-11-30, Nautilus 51.1 / GTK 4.24.1 / libadwaita 1.10 / GLib 2.90)

Spike `src/copy-dialog/cp_spike.c`, **inert unless `NU_CP_SPIKE=1` and `GSETTINGS_BACKEND=memory`**, self-driving in an
isolated Files (own bus, runtime dir, data dir):

1. **Action names:** the context menus use `view.paste`, `view.paste-into`, `view.copy-to`, `view.move-to`,
   `view.cut`, `view.copy`. The view's own `GtkShortcutController` maps `<Control>v` → `view.paste`,
   `<Control>v|<Shift>Insert|<Shift>KP_Insert` → `view.paste_accel`, `<Control>c` / `<Control>Insert` → `view.copy`,
   `<Control>x` → `view.cut` (no application accels). So menus *and* shortcuts all go through these `GSimpleAction`s.
2. **Interception works:** every one of them reaches the emission hook with a handler whose data is the
   `NautilusFilesView`. Blocking that handler for one emission stopped Files: intercepted `paste` / `paste_accel` made
   no copy, intercepted `copy-to` / `move-to` opened no chooser; afterwards an un-intercepted `paste` made
   "a (Copy).txt" as usual (handler correctly unblocked). `g_signal_stop_emission` is **not** allowed from an emission
   hook (GLib critical) — blocking is the way.
3. **Clipboard after Files' Copy:** formats `NautilusClipboard GdkFileList GFile gchararray
   x-special/gnome-copied-files text/plain text/uri-list`. **Reading the bytes (`gdk_clipboard_read_async`) inside
   Files deadlocks Files** (its serializer writes synchronously into GDK's in-process pipe on the main thread —
   backtrace in `nautilus_clipboard_serialize` → `gdk_pipe_output_stream_write` → `g_cond_wait`). The `GdkFileList`
   value read works at once. Neither the file list nor the string value says cut or copy → cut is remembered from the
   `view.cut` activation (15.3.1). The `NautilusClipboard` struct stays untouched (private).
4. Not done in the spike (Phase 3, by hand): the popover menus themselves, a real Ctrl+V key press (same action as
   shown by the controller), Files' rename entry with focus (its text field handles Ctrl+V itself before the view).

### 15.6 Decisions (owner, 2026-11-30)

| # | Decision |
|---|---|
| C1 | The Settings switch is **off** by default (Files keeps copying until it is switched on). |
| C2 | *Verify after copy* is **off** by default; per job in the expanded card and as a default in Settings. |
| C3 | **Drag and drop stays Files' own copy in v1**; a later phase may try catching drops. |
| C4 | Jobs on different drives run at once; jobs sharing a drive (source or destination) wait for each other. |

### 15.7 Settings keys

`copy-dialog-enabled` (b, false: C1), `copy-dialog-verify` (b, false: C2), `copy-dialog-expanded` (b, false: start with *More
details* open), `copy-dialog-conflict` (enum ask | replace | skip | keep-both, ask). Settings page **Copy Dialog**:
the switch, the defaults, and a line explaining that drag and drop still uses Files.

### 15.8 Phases

| Phase | Work | Acceptance |
|---|---|---|
| 0 Spike | Interception, shortcuts, clipboard (15.5) | Done. |
| 1 Engine | `cw_engine.c` / `cw_queue.c` (GLib/GIO only) + unit tests on temporary trees: scan, copy, temp + rename, verify (incl. a corrupted read-back), move same / other filesystem (tmpfs ↔ build dir), conflicts (every answer), errors, symlinks, pause / resume, cancel cleanup (no `.nu-part` left), stress (1000s of small files, cancel/redo cycles), speed / ETA maths | Tests + `check-safety.sh` pass |
| 2 Window | `nautilus-utils-copy` with the compact / expanded / queue look, ring, graph, conflict + error dialogs, safe eject; driven from the command line (`--copy SRC… --to DEST`) | Screenshots (light + dark, compact, expanded, queue) for the owner's review |
| 3 Files hook | `cp_hook.c`, `cp_clip.c`, `cp_launch.c`; *Copy to… / Move to…* folder chooser; live on/off; debug driver (`cp-dump`, `cp-paste`) | Isolated Files: paste / Ctrl+V / paste-into / copy-to / move-to / cut-paste go to our window; off → Files' own; smoke clean |
| 4 Settings, docs, hardening | Settings page, README, RPM spec (libexec binary), smoke round, `check-safety.sh` | All PASS |

### 15.9 Phase 1 results (2026-11-30) — the engine

- `src/copier/` core library `cw-core` (GLib/GIO + zlib only): `cw_util.c` (job files, "name (Copy)" / "name (2)" /
  temporary names, speed and time-left text, speed maths with a smoothed rate for the time left, drive keys),
  `cw_engine.c` (`CwJob`), `cw_queue.c` (`CwQueue`, C4).
- **CwJob:** scan (a tree of nodes, totals; a move onto the same filesystem is one rename per source, not scanned);
  optional gate (`scanned` → wait for `cw_job_grant`); free-space question; then every item: conflicts (policy or
  question; "for all" remembered per class: file/file, folder/folder, file/folder), Merge for folders, Keep Both,
  "(Copy)" names in the same folder, nothing to do when moving into the same folder, refused when copying a folder
  into itself; files via `g_file_copy` into `.name.nu-part` then renamed (`NO_FALLBACK_FOR_MOVE`, `OVERWRITE` only
  when replacing), or with verification an own 1 MiB loop computing CRC32 → `fdatasync` → `POSIX_FADV_DONTNEED` →
  read back → compare. Errors: Retry / Skip / Skip All / Cancel, failures listed. Moves delete a source only after
  its copy (a folder only when everything in it arrived). Pause blocks inside the copy (progress callback / loop);
  `parked` tells when the worker really stopped. Questions without a handler are skipped (never hang).
- **Drive keys** (`cw_drive_key`): the mount's block device (`g_unix_mount_for`, so btrfs subvolumes work) → sysfs
  → the whole disk (partitions → their disk, device-mapper/LUKS → the disk below); otherwise the filesystem id or the
  mount. Build drive (ntfs3) and runtime dir (tmpfs) get different keys.
- **Found while testing:** a symlink's size (its target's length) was counted as bytes to copy; GTask returned no
  value (GLib debug warning); the pause test was timing-based (a 1 MiB write to ntfs3 can take > 150 ms, and a 96 MiB
  copy can finish inside one 50 ms tick) → it now pauses before the start and waits for `parked`.
- Tests (`tests/copier/`): `cw-util` (5), `cw-engine` (11: tree copy with empty file, empty folder, symlink and
  modified time; same folder; conflicts with every answer, "for all", policies, cancel; merge; verification with a
  damaged read-back that must leave the existing file untouched; moves on the same and another filesystem, a skipped
  conflict inside a moved folder keeping its source; into itself; unreadable file + FIFO with Retry / Skip / Skip
  All; pause / resume / cancel (also while paused), with and without verification; gate; 1500 files + 25
  start/cancel cycles). 8 runs in a row green.

### 15.10 Phase 2 results (2026-11-30) — the window

- `nautilus-utils-copy` (`src/copier/cw_app.c`): AdwApplication `io.github.zyrotec.NautilusUtils.Copy`, handles
  command lines (`--job FILE`, `--copy|--move --to DIR SOURCE…`, `--verify`, `--details`); later invocations hand
  their jobs to the running process. Reads `copy-dialog-verify / -expanded / -conflict` (keys added, 15.7) when the
  schema is installed. Debugging: `NU_CW_THROTTLE=MB/s`, `NU_CW_SHOT=FILE` (+ `NU_CW_SHOT_DELAY`): every open window
  saved, then all cancelled.
- `cw_window.c` (cards, one 250 ms tick, a speed point every 500 ms, Stop All on close, no header bar: the content is
  a `GtkWindowHandle`; libadwaita's 360 × 200 minimum size replaced so the window fits its cards), `cw_card.c`
  (compact / expanded / row / open row, done state with "Show Problems", Safe eject switch only for removable
  destinations, folder links open Files via `GtkFileLauncher`, "Folder (Drive)" names from the enclosing mount),
  `cw_ring.c`, `cw_graph.c` (x = the job's progress, as in the concept), `cw_dialogs.c` (conflict with both items'
  icon/thumbnail, size, date and a Newer/Larger tag; error; not enough space; problems list; Stop All — each in its
  own window since the copy window is too small to hold one).
- **Findings:**
  - `g_file_copy` between two files on one filesystem (tmpfs, ext4…) copies the whole file in **one**
    `copy_file_range` call with one progress callback (measured: 1 callback for 100 MB on tmpfs; 101 callbacks to
    ntfs3): no progress and no pause inside a big file. Regular local files now use our own loop:
    `copy_file_range` 8 MiB per call (falls back to read / write across filesystems), progress / pause / cancel per
    step. GIO's copy stays for links, special files and GVfs locations (phones, shares: server-side copies).
  - The owner's `~/.config/gtk-4.0/gtk.css` sets a white accent and a translucent window background: the ring and
    graph first took the system accent through `AdwStyleManager` (red) and ignored it; they now read
    `var(--accent-bg-color)` through an invisible CSS probe, like every other widget.
  - Screenshots of a whole toplevel show the theme's window background; tests in a private `XDG_DATA_HOME` must link
    `~/.local/share/icons` (as the smoke test does), or the owner's icon theme isn't found ("image missing").
- Screenshots (owner's theme, and stock Adwaita light / dark): compact, expanded, queue, conflict dialog.

### 15.11 Phase 3 results (2026-11-30) — the hook in Files

- `src/copy-dialog/`: `copy_dialog.c` (follows `copy-dialog-enabled`, new `NU_CHANGED_COPY_DIALOG` group in
  `nu_settings`), `cp_hook.c` (the emission hook of §15.2), `cp_launch.c` (finds `nautilus-utils-copy` — `NU_CP_HELPER`,
  next to the module's real file through `dladdr` + `realpath`, then `libexecdir` —, writes the job file 0600 in
  `$XDG_RUNTIME_DIR/nautilus-utils/copy-jobs/`, spawns it from a worker; the module only pulls `cw_util.o` from
  `cw-core`, still exports just the 3 entry points). The spike is gone.
- **Paste** (`paste`, `paste_accel`) → the view's folder; **Paste Into Folder** → the selected folder; **Copy to… /
  Move to…** → a `GtkFileDialog` folder chooser ("Select Copy / Move Destination") on the window, then the job.
  Left to Files: no files on the clipboard, Files' virtual locations, `admin://`, `archive://`, no copy process. If
  the copy process can't be started, a paste runs Files' own action after all (with the hook told to let it pass).
- **Cut vs copy:** the hook also sees `cut` / `copy` (never blocked) and, after Files' handler ran, remembers the
  clipboard's content provider and whether it was Cut; a paste of that same content is a move, and the clipboard is
  cleared afterwards as Files does. Another app's clipboard: `x-special/gnome-copied-files` (`cut` first line) or
  `text/uri-list` (copy).
- **Found:** the first owner lookup walked 16 levels from the window and never reached a view: the window's tree is
  deeper (Files' boxes plus the shared column around the tabs). It now looks for the tab slots (48 levels) and then
  for the view inside a slot (10), never into a view's cells. The smoke round caught it: the files arrived either way
  — Files had pasted them — so the round checks *who* pasted ("copy N item(s) →" in the log).
- Debug driver (`-Ddebug_driver=true`): `cp-dump`, `cp-select NAME`, `cp-act ACTION`. Smoke `SMOKE_ONLY=cp`: settings
  page screenshot; Copy + Paste, Cut + Ctrl+V's action (moved), Copy + Paste Into Folder — all by the copy process —;
  5 on/off toggles; off → Files' own paste (and nothing of ours in the log). Sanitizers: no block of ours in Files nor
  in the three copy processes it started (their leaks are GTK's Wayland surfaces and fontconfig under
  `gtk_window_present`, already filtered as third-party).
- Not automated: *Copy to… / Move to…* (the portal's folder chooser can't be answered in the private session) —
  checked by hand.

### 15.12 Phase 4 (2026-11-30) — settings, docs, packaging

- Settings page **Copy Dialog** (`edit-copy-symbolic`): the switch (with "Drag and drop still uses Files' own
  copying."), and the defaults (verify, More details, when an item already exists) greyed out while off.
- README: feature row, section with screenshots (stock Adwaita dark: compact, expanded, queue, conflict) and
  limitations, settings row, zlib in the requirements and install commands, project layout, dev notes. RPM spec:
  `pkgconfig(zlib)`, `%{_libexecdir}/nautilus-utils-copy`. Tests: `cp-launch` (job file round trip with 0700 / 0600,
  helper lookup).
- The owner's development schema in `~/.local/share/glib-2.0/schemas` must be refreshed (README step): an installed
  schema without `copy-dialog-enabled` makes every feature fall back to its defaults (`nu_settings`, §9).
- **Hardening found by the full smoke runs:**
  - The copy window's focus: it is started with the activation token of the Files window the user acted in
    (`XDG_ACTIVATION_TOKEN` / `DESKTOP_STARTUP_ID` from `gdk_display_get_app_launch_context`; GLib forwards it to a
    copy process that is already running), so GNOME brings it to the front instead of "Copy is ready".
  - A taken-over paste whose clipboard never answers gives up after 10 s with one warning (it used to wait silently).
  - Under ASan every copy process exits with 1 (LeakSanitizer: GTK's Wayland surfaces and fontconfig at exit, all
    third-party): the exit status is now only logged at debug level; failing to *start* it is still a warning.
  - The smoke's copy round runs first: Wayland ignores the clipboard of a client without keyboard focus, and after
    the other rounds' dialogs the test window often had none — then even Files' own Copy / Paste found nothing (the
    round's "off" check catches that and says so).
  - Seen once, in the sidebar round, not this feature (intermittent, as in §14.14): "OS drive menu never opened" and
    a `gdk_popup_layout_new` block under `point_row_menu_at`; the next two full runs were clean.
- **Final:** `check-safety.sh` all PASS (strict, analyzer, scan-build, ASan, valgrind, coverage; re-run of the first
  four after the last changes); full ASan smoke (`--auto 60 ~/Pictures`): PASS, copy dialog 4 checks / 3 pastes by
  the copy process, no sanitizer block of ours in Files or the copy processes.

### 15.13 Owner's review of the look (2026-11-30)

Owner, on the expanded window copying to a network share (image): equal padding around *More details*; text cut off
at the top in More details; a title bar with Pause and Cancel next to the minimize button; the title = the time left
or the percentage (a setting); *Copying N items from A to B* below the progress bar, smaller; **as wide as Windows
11's copy dialog**; a smaller ring; the graph cut off; a smoother graph. Done:

- `AdwHeaderBar` (flat) with Pause / Resume (all jobs) and Cancel (one job: at once; several: Stop All?) packed at the
  end, i.e. next to the window buttons. The window title is the progress of all jobs: "17% complete" or "18 sec
  left" (new key `copy-dialog-title`, enum percent | time, default percent; settings row *Window Title*; the copy
  process follows changes live and ignores an older schema without the key), "Paused • 17%", "Preparing…", "Done".
  A single job's card no longer has a header row; the queue's rows keep their own buttons.
- Width **460 px** in every view (Windows 11's dialog): every label that shortens itself also caps its natural
  width (`max-width-chars`) — a long file name had made the window ~970 px wide — and Adwaita's 150 px minimum of
  progress bars is lowered for the queue's slim bars. Details keys shortened (Items, Time left, From, To, Verify);
  the switches have their own row under the details.
- Ring 84 px (was 124). Footer padding 6 px all round (*More details* button 6 / 12 px). Labels in the body and the
  details get 1–2 px vertical padding (the owner's font lost the top of its glyphs).
- Graph: the scale's gutter is measured from its labels (they overflowed into the plot), "Speed: …" sits above the
  plot's top line, no "0" label; points smoothed (exponential, 0.35) and drawn as a Catmull-Rom curve; no new point
  while the progress doesn't move.
- The jagged "0 bytes/s" graph came from GIO's copy to the network share reporting progress only now and then: our
  own copy loop is now used whenever *one* side is local (only remote → remote stays GIO's, for server-side copies);
  the speed is measured over 3 s.

### 15.14 Owner's second review (2026-11-30)

Owner (images: compact and expanded while copying to a network share): "Speed text is cut off on the top"; smaller
speed text in the graph; Pause and Cancel in the More details row, on the right; the width changes as the title
changes; the graph as tall as the ring; the verify switch at the right; an option to hide the percentage next to the
bar. Done:

- **"Cut off":** not a clip — the owner's font (Adwaita Sans, slight hinting) at fractional sizes around 10 pt (the
  speed line was 0.92 em) flattens the tops of "1" and "l" (checked on six labels at 8.5–11 pt, with and without
  ellipsizing). The speed line is back at the normal size; small text uses GNOME's caption size (0.82 em) only.
- Pause / Cancel (✕) at the right of the More details row; the title bar has only the title and the window buttons.
  The queue's rows keep their own.
- **Width:** the title is an ellipsizing label (max 20 chars) bound to the window title, and an `AdwClamp` (460 px)
  holds the whole content, so no title or name can change the width.
- Expanded: "Now copying … 1 of N items" on top, then ring | graph, both 84 px tall; the graph's speed text at
  0.7 × the font. Switch rows: icon and text at the left, the switch at the right edge.
- New key `copy-dialog-show-percent` (b, true), settings row *Percentage Next to the Bar*; followed live (an older
  schema without it is ignored).
- **Found in the owner's images:** a file at 367.4 MB / 367.4 MB and 0 bytes/s, "160 h left": the whole file went
  into the page cache at once and closing it waited for the network share. The copy loop now starts write-back of
  every step (`sync_file_range` WRITE) and waits for what was written more than 32 MB ago, so the progress follows
  what reaches the destination (USB sticks too); a destination's stalls no longer swing the time left, which now
  uses the average speed since the last (re)start once that spans 3 s (test: 1 GB in 10 s, then a 5 s stall → 15 s
  for the next GB, not "∞").

### 15.15 Owner's third review (2026-11-30)

Owner (image: the expanded graph at 99 % while copying to the network share — empty up to ~55 %, then a flat line
with spikes; "Speed: 0 bytes/s"): why does the graph look like this; the Pause / Cancel buttons are round (not asked
for); the compact view's text all one size. Decisions (owner): **all three compact lines small** (GNOME's caption
size), **a 0 line from the start** when copying begins part-way. Done:

- The empty first half: copying began at ~55 % (items already at the destination skipped, which takes no time and
  gives no speed) — the graph now starts with a 0 line from the left edge to there.
- The spikes: progress to a slow share arrives in bursts and the speed was measured over 3 s. The text now uses the
  last 5 s, the graph the last 10 s (new `CwProgress.speed_smooth`) and smooths more (0.2); speed samples are kept on a
  200 ms grid (128 of them, the window and the cards both ask every tick).
- Buttons: the `circular` style is gone (plain flat buttons, as Files' own).
