# Device Sync — Linux implementation plan (2026-10-28)

Linux half of the cross-platform Device Sync feature. Sibling epics: macOS
**nppmac-b9o** (18/20 closed, shipped on macOS `main` 2026-10-27/28), iOS
**nppios-66y**. Linux epic: **npplnx-*** (see §12 bead map).
**Do not start implementation until Andrey says go.**

Sources this plan was derived from (read 2026-10-28):
- macOS `docs/DEVICE_SYNC_MACOS_PLAN.md`, `docs/RFC_CROSS_DEVICE_SYNC.md`,
  `docs/DEVICE_SYNC_SCHEMA.md` (macOS mirror; iOS repo copy is canonical
  until freeze) — repo `../notepad-plus-plus-macos`.
- All 21 macOS beads (nppmac-b9o + .1–.20) incl. comments/close reasons.
- Full diffs of the 21 Device Sync commits + 4 fallout commits
  (c796ad4 … 3535fcd; e835bb1, 713d564, 49635d9, ae3b151).
- Code-investigation reports A (macOS architecture + platform split) and
  B (Linux mapping, file:line) produced for this plan.

All Linux `file:line` refs are at Linux HEAD 8257fae; macOS refs at 3535fcd.

---

## 0. Status addendum (2026-11-18)

Written against the macOS tree at 51d291c; supersedes the stale lines below
where they conflict:

- **Schema v1 (+§7 roamed edits) FROZE 2026-11-06** with owner sign-off
  (nppmac-b9o.1). The **macOS repo copy is now canonical**
  (`../notepad-plus-plus-macos/docs/device-sync/DEVICE_SYNC_SCHEMA.md` —
  the whole docs set moved to `docs/device-sync/`). Any change now bumps
  `schemaVersion` and needs sign-off in both repos. The "raise at freeze"
  items of §4.3 are settled: encoding = lowercase IANA + `bom` bit (§9.2);
  language vocabulary UNCHANGED (macOS still publishes internal names;
  Linux interops via the §4.3 mapping — safe-by-spec fallback); plain-id
  rule generalized (§4.12); `schemaVersion` integer rule (§4.11).
- **macOS epic is 30/32 closed** after the audit waves (b9o.21–.30). New
  lessons FOLDED INTO THE BEADS (vzz.13/.14/.16/.21/.22 descriptions carry
  the detail): §9.8 **durable acknowledgement** (d66913d — replaces
  "identical ⇒ silent ack"; a failed Apply save withholds the ack; an
  unsaved file-backed match is neither acked nor prompted), Off→On
  **stranded-signature clear** (1bb106c), **area-overlap refusal** +
  backup-inside-area protection (5dff131, b9o.23), quit publish **before
  teardown** (43e2a5e), malformed-manifest guard + **foreign read caps**
  (6b77161), saved roamed copy **detaches everywhere** (4b643ee), resume
  offer **queued** when another window is key (b9o.27), §9.7a `roamedFrom`
  echo suppression now implemented on macOS (9864c34).
- **L10n precondition met**: the Device Sync strings AND the Linux 55-row
  reserved block (91002–91095) are merged and translated in all 137
  catalogs (macOS 6f18212 + 51d291c). §8's renumber caveat is obsolete —
  `npplnx-5g7` is now "catalog resync + ~40 call-site adoptions".
- §2 D14 (conflict-version gating) remains the one OPEN decision; iOS
  shows resolved in-place paths since freeze (§9.7e).

## 1. What Device Sync is (unchanged across platforms)

Each device *publishes* its open tabs into a folder some provider syncs
(the **sync area**): `sessions/<device-uuid>/manifest.json` + one raw-bytes
snapshot per tab in `snapshots/<tabId>`, writing **only its own subtree**.
Other devices offer **"Continue from <device> (N tabs, M modified)…"** —
confirm-first, never auto-open, sessions **never merged**; resume APPENDS.
Per-tab ladder: **in place** (clean tab whose file resolves locally) →
**snapshot copy** (read-only v1; *editable* when the origin advertises
`roamedEdits`) → **unavailable** ("only on that device"). Dirty tabs ALWAYS
resume from the snapshot. v1.1 **roamed edits**: an edit made on device B to
a copy of A's tab travels back as a record in **B's own subtree**; A prompts
Apply / Compare… / Keep Mine / Later, acks in its manifest, B cleans up.

## 2. Binding decisions inherited from macOS (owner, 2026-10-27/28)

| # | Decision | Linux consequence |
|---|---|---|
| D1 | Files only — **no settings sync**; Device Sync never reads/writes `config.xml`; legacy "Settings on cloud" untouched (b9o.11). | Linux "Settings on cloud" (`src/paths.c:45-106`, Cloud & Link `src/prefs.c:2647-2714`) unchanged. Device Sync state in a separate local store (§4.2). |
| D3 | Resume-not-mirror; never merge; ladder as §1. | same |
| D4 | Snapshots for ALL tabs ("include unmodified", default ON); dirty+untitled always; large files never; `backup/` unchanged. | same; large = `"npp-is-large"` flag (`src/editor.c:3870`). |
| D5 | Transport = files in a folder; provider-agnostic; CloudKit rejected. | **Linux = Folder mode ONLY** (iCloud container unreachable). Interop needs the Apple side on "Use folder:" pointing at a provider Linux also syncs (Dropbox/Nextcloud/Syncthing/OneDrive). |
| D6/D7 | Top-level "Device Sync" prefs page; master **Off by default**; **off ⇒ byte-identical behaviour** (no reads, no writes, no prompts, no extra I/O wrapping, no identity minted). | One cheap gate checked first in every hook (§6). |
| D8 | Git engine out of phase 1. | same |
| D9 | **Zero secrets** in the area, ever. | same |
| D10 | **Zero new third-party libraries.** | JSON: extend the in-tree parser (§4.1) — json-glib only if the owner prefers. |
| D11 | Page must be cleanly removable (may be hidden in a release). | one `page_device_sync()` registration line. |
| D12 | keepAbsentSession implemented per Windows (placeholders), not removed. | prereq bead (§3). |
| D13 | Roamed edits (both sides) wanted for v1 ("subway workflow"). | Linux schedules them after resume; capability advertised LAST. |
| D14 | Conflict-version gating still open (macOS: DS ∧ auto-detect; iOS: auto-detect only). | decision bead. |
| D15 | §7 roamed edits ship **without** a schemaVersion bump. | Linux writes `schemaVersion: 1`. |

## 3. Prerequisite parity bugs (exist on Linux today — independent of Device Sync)

| macOS | Linux status (report B) | Linux targets |
|---|---|---|
| b9o.12 / ae3b151 Replace-in-Files bypasses open tabs | **PRESENT — data loss.** Worker writes disk behind dirty tabs; "Keep My Version" mutes the reload prompt (`src/editor.c:539-545`) and next save overwrites; auto-detect off ⇒ silent. Non-UTF-8 skipped silently (`src/findinfiles.c:305-308`). | `src/findinfiles.c:291-357, 411-427, 857-923`; UI `src/find_window.c:517-556, 717-753`. Fix: exclude open files from the worker; apply to buffers on main thread (one undo step) + `save_doc` (`src/editor.c:4144`, keeps encoding/BOM); report read-only/non-UTF-8 skips (strings 90505/90506). |
| b9o.9 / e835bb1 keepAbsentSession + inaccessible session files | **PRESENT, worse.** Pref honoured on save only (`src/session.c:158-166`), restore drops missing files (`:703-707`). A missing file with unsaved edits strands its backup forever (quarantine `src/backup.c:467-495`; recovery only after crash `src/main.c:10716`). Unreadable files ⇒ modal per file (`src/editor.c:3758-3766`) then dropped (`src/session.c:722-728`). Misleading comment `src/main.c:10764-10766`. | Read-only placeholder tabs via a NEW flag (not `user_readonly`), `filewatch_start` to notice return, restore backup text into placeholder when one exists. |
| b9o.10 / 49635d9 TUI follows cloudPath | **PRESENT.** | `tui/main.cpp:2142, 2158` → `npp_local_file` + one-time adoption of old cloud copies; keep `NPP_TUI_*` overrides. |
| b9o.8 / 713d564 Backup prefs | **PARTIAL.** Runtime works (`src/backup.c:196, 225-241`); config mapping wrong: writes `action="2"`, reads only `action` (`src/prefs.c:483-485, 891-893`) — a config shared with a fixed Mac reads backups as DISABLED. | Read `isSnapshotMode` first, legacy `action` fallback, write `action="0"`. Keep Linux's deliberate divergence: manifest tick keeps running with backup off (GH#19 design, `src/backup.c:207-211`). Defaults (Linux 60 s vs macOS 7 s) = owner call. |
| b9o.16 quit publish after teardown | **NOT PRESENT** (session save already precedes teardown). | Device Sync quit publish must go between `src/editor.c:4933` and `:4941` (before plugin shutdown + notebook teardown); never on GApplication "shutdown". |
| b9o.2/.19 write safety | `g_file_set_contents` atomic temp+rename **replaces symlinks, resets mode to 664, breaks hardlinks** (probed); Dropbox carries that back to the Mac. No conflict-copy awareness. | Owner call: `g_file_replace_contents` (keeps link + mode; symlink target written in place, non-atomic) — changes Off behaviour, so NOT gated. |
| b9o.11 | Same situation; decision (a) ports unchanged. Stale: `NPPM_GETSETTINGSONCLOUDPATH` returns "" (`src/plugin.c:1233`). | record decision; fix the plugin message. |

## 4. Foundation (Linux mechanism choices)

### 4.1 JSON — zero new deps
Extract the existing parser from `src/pluginsadmin.c:243-420` into
`src/json.c`; harden it: surrogate-pair `\u` decoding (`:295`), reject
trailing junk (`:400-405`), keep JSON booleans distinct from numbers (records
reject `recordVersion: true`); add a **deterministic writer** (pretty, sorted
keys — the publish signature depends on stable key order). Unit-tested.
(Alternative: json-glib — owner decision.)

### 4.2 Local store, identity, single writer
- `devicesync.ini` (GKeyFile) under `npp_local_dir` — **never** `config.xml`,
  never anything `cloudPath` relocates (would clone identity). **Not created
  while Off.** `-settingsDir` (`src/paths.c:20-34`) isolates tests for free.
- Keys mirror macOS NSUserDefaults (§2.3 of report A): mode, folder,
  includeUnmodified, deviceName (default `g_get_host_name()`), deviceUUID
  (lazy `g_uuid_string_random`, lowercase, minted only when On), knownRoots,
  markerDeclined, seenPublishes, roamedHandled.
- **Identity-clone guard**: store `/etc/machine-id` hash next to the UUID;
  mismatch ⇒ re-mint (synced dotfiles / cloned homes). (macOS has the same
  risk unguarded — report A §9.7.)
- **Single writer**: only the instance owning `running.marker`
  (`src/main.c:10633-10700`) publishes (`-multiInst` can run two). The TUI
  never publishes (keep `devicesync.c` out of `npp_core`, `tui/CMakeLists.txt:154`).
- Area resolver `npp_devicesync_area()` modelled on `npp_backup_dir`
  (`src/paths.c:108-125`) / `cloud_path_usable` (`src/prefs.c:2593`); resolved
  live (toggle without restart); NOT via `npp_user_dir` (follows cloud).

### 4.3 Interop mappings (unit-tested)
- **Encoding**: Linux display names with BOM folded (`src/encoding.c:11-79`)
  ↔ lowercase IANA + separate `bom`. Unknown on receive ⇒ **byte detection**
  (spec §3; macOS deviates with UTF-8 fallback — report A §3.10#2).
- **Language**: macOS publishes **internal** names (`cpp`, `javascript.js`,
  `swift`, UDL names, "Normal text") — spec says display name (report A
  §3.10#1). Linux needs a both-ways vocabulary table + case-insensitive match
  + extension fallback; strip " (preinstalled)" UDL suffix (macOS does).
  `lexer_display_name` says "Normal Text" (`src/lexer.h:21`). Raise at freeze.
- **colorTag**: Linux tab colours already 0=none, 1-5 ⇒ no shift (macOS +1).
- **Paths**: schema `/` separators; macOS `originPath` (`/Users/…`) never
  resolves on Linux — cross-OS in-place only via rootRef (area/markers).
  Per-component **NFC** comparison (APFS may hand NFD); case-sensitive first,
  unique case-insensitive fallback; non-UTF-8 Linux filenames can't enter JSON
  (decision: skip as reference-only).
- **Timestamps**: `%Y-%m-%dT%H:%M:%SZ` (`g_date_time_format_iso8601` adds
  fractional seconds — don't use it); parse offset forms, canonicalise to Z.
- **Hash**: `GChecksum` SHA-256 lowercase hex over **save-encoded bytes**.
- **Plain-id rule** `[A-Za-z0-9_-]{1,128}` on every foreign id used as a path
  component; **realpath containment**; `"area"` relPath may not start with
  `sessions` (b9o.17).

### 4.4 Stable per-tab id
`sync_tab_id` on `NppDoc`; minted at first publish only; session.xml attribute
written only when set (`src/session.c:301-329`) ⇒ Off sessions byte-identical;
must survive relaunch (roamed records target it).

## 5. Work items

**E — Publish engine** (`src/devicesync.c`, new): own 10 s timer, 15 s min
interval; triggers: save (beside `plugin_notify_file_saved`, `src/editor.c:4073`,
2 s coalesce), window focus-out (`src/editor.c:594`, connected `:3536`), quit
(§3 placement; synchronous; skip when no live window; quitting guard because
save prompts spin a nested main loop; do NOT reuse `s_quitting`, never reset on
cancel `src/editor.c:4877` vs `:4924`), pane changes. Collect via
`editor_all_docs` (`src/editor.c:3680`), dedupe cloned views, skip untouched
untitled, one `active`. Snapshot bytes from a helper factored out of the save
path (`src/editor.c:3973-3979`: text + `encoding_from_utf8`) — NOT
`backup_write` (internal UTF-8). Signature = sha of deterministic manifest
minus `publishedAt` (incl. acks); clean-tab sha cache keyed path|mtime|size
(don't reuse `session_fingerprint`, `src/session.c:394` — pointers). Write
order snapshots → manifest → stale delete with one-publish grace (persist the
grace set — macOS loses it on relaunch, report A §3.10#7); writes via
`g_file_set_contents_full(CONSISTENT|DURABLE)`; failure ⇒ clear signature,
retry. **Owner decision**: with session OFF, publishing after the save prompts
could ship text the user just discarded; macOS publishes BEFORE prompts
(report A §9.6).

**P — Preferences page** after Cloud & Link (`src/prefs.c:3443`, one line):
Off / Use folder (no iCloud row on Linux), folder chooser + red invalid state,
include unmodified, device name, devices list (platform, N tabs (M modified),
age, newer-schema note, per-row Forget with confirm incl. "N unreviewed
edits"), last-published/error status; live; rows disabled when Off; stable
widget names for tests. Snap: suggest defaults from `$SNAP_REAL_HOME`; explain
denials (chooser is not a portal, `src/prefs.c:2628`).

**R — Resume UX**: discovery by **polling** (launch, focus-in, pane, slow
timer) — inotify is blind to remote changes on FUSE/network mounts (probed).
File-menu section near Recent Files (`src/main.c:7990-8010`) rebuilt **in
place, no model swap** (`src/main.c:3683-3697`; startup menu crash
`docs/investigation_menubar_startup_crash.md`). New actions inert when Off
(`tools/ui-smoke-test.sh` fires every action). Confirm dialog with per-tab
outcome lines. In-place via `editor_open_path`, but its already-open check
scans only the primary notebook with plain `strcmp` (`src/editor.c:3746-3753`)
— use all docs + realpath. Snapshot tabs: `editor_new_doc` + a **new
snapshot lock distinct from `user_readonly`** (Toggle/Clear Read-Only at
`src/main.c:5161, 7138` would unlock). "Duplicate Snapshot to Edit".
**M — Markers** (`.nextpad-root`): consent only on user-initiated workspace
adds (`src/main.c:1301`, `src/workspace.c:565`), never on restore/CLI.
**B — Banner**: generic Action style for the update card
(`src/updatecard.h:26-38`, host `src/editor.c:5537`); never displaces the
update card. **V — Divergence** line in the confirm dialog (size fast path,
sha ≤64 MB, never block on unreadable files).

**C — Conflict copies** (Linux analogue of NSFileVersion b9o.19): providers
create sibling files (Dropbox "conflicted copy" — localized, Nextcloud,
Syncthing `.sync-conflict-…`, OneDrive `-safeBackup-`); detect beside an open
document on open/focus/activation/after save; data-driven patterns; chooser
Keep Mine / Use other / Keep Both / Later; gating per D14.

**X — Roamed edits v1.1**: receiver/origin side (records read-only from other
subtrees, anti-spoof `editor.uuid` == subtree, plain ids, sha-verified; match
tabId else canonical path; prompt on focus/activation; Apply = one undo step
keeping the tab's encoding then `save_doc` (`src/editor.c:3290, 4144, 4769`);
Compare via ComparePlus — find the "Compare" command **by name**
(`src/plugin.h:404-414`; `ComparePlus.cpp:2063`), `editor_move_to_view(TRUE)`;
hide when ComparePlus absent or < patch 0009; acks while record exists; 7-day
prune) and editor side (editable copies when origin advertises `roamedEdits`;
every save path → §7 record content-first; ack ⇒ delete + rebase; Save As
detaches). Advertise `"capabilities":["roamedEdits"]` **last**, separate
commit, only once the receiver works (Mac/iOS would otherwise send edits
nowhere).

## 6. Off-gate and test harness

- One gate function, checked first in every hook; engine init does no I/O.
- Off must leave byte-identical: session.xml, config.xml, settings-dir listing
  (no `devicesync.ini`), `backup/`, the area, menus.
- Harness `tests/device-sync/` (committed): Xvfb/X11, `-multiInst
  -settingsDir`, probe plugin to edit/save, SIGTERM clean quit, `fixture.py`
  reused from macOS (portable). Root-level ctest for the pure-C core (today
  ctest is TUI-only, `CMakeLists.txt:356`; unit tests hand-built,
  `tests/pastelinks_test.c:8-11`).
- Invariants: (1) Off ⇒ zero I/O under the area (strace) + area tree hash
  unchanged; (2) Off outputs identical to a pre-feature build; (3) foreign
  subtree byte-identical; (4) newer schema ⇒ read-only, no write-back;
  (5) Forget removes exactly one subtree; (6) include-unmodified off ⇒
  snapshots exactly dirty+untitled; (7) quit publish lists every tab (b9o.16
  regression); (8) second `-multiInst` instance never writes; (9) TUI run
  touches nothing in the area. Plus hardening/roamed/conflict suites mirroring
  macOS e2e-hardening/roamed/roamed-editor/conflicts.

## 7. Packaging

deb/rpm/Arch: no constraint (AppArmor profile unconfined,
`packaging/apparmor/nextpad-plus-plus:17`). **Snap** (strict; `home` +
`removable-media`, `snap/snapcraft.yaml:54, 124-139`): reaches non-hidden
dirs under the real home (`~/Dropbox`, `~/Nextcloud`, `~/Sync`, `~/OneDrive`)
and `/media`, `/run/media`, `/mnt`; NOT hidden top-level dirs, `/srv`,
`/data`, gvfs Google Drive. `HOME` is the snap's data dir ⇒ defaults via
`$SNAP_REAL_HOME`. deb↔snap switch = second identity (cosmetic).

## 8. Localization

Reuse the macOS English strings **verbatim** (MacStrings 90473–90540 except
burned 90475) so the shared translations apply with zero Linux l10n work; they
arrive with the next verbatim catalog re-sync. Drop iCloud-only rows from the
Linux UI (90476, 90487). Avoid trailing parentheticals in any new string (both
localizers strip them — 113b28b trap). Linux-only strings (e.g. "Device Sync is
off.", publish errors — macOS has no rows for them) go through the shared
wishlist, which itself must first be renumbered (separate l10n bead: 69 of its
95 ids were taken by macOS).

## 9. Risks to design in from day one (from the macOS post-mortems)

1. Quit ordering (b9o.16) — publish before teardown, verified by harness.
2. Off-gate drift — every new surface re-proven (macOS audited 26 touchpoints).
3. Off does not retract: a device turning sync off leaves its last publish in
   the area; a device cannot Forget itself — consider an explicit
   "remove this device's published session" action (owner).
4. Privacy: include-unmodified default ON publishes full content of every open
   file + absolute paths into a cloud folder — the pane text must say so.
5. Identity cloning (§4.2 guard).
6. No independent size cap beyond the large-file flag — consider one.
7. Main-thread blocking: synchronous publish on quit/delivery; never hash
   online-only/FUSE files on the UI thread.
8. Pull-only discovery: a frontmost window doesn't notice new publishes —
   Linux polls on a slow timer too.
9. Snapshot lock must not be user-unlockable.
10. `originPath` fallback is not containment-checked on macOS (a foreign
    manifest naming `/etc/hosts` opens it) — Linux: same-OS absolute paths
    only, and only for clean tabs; record the trust decision.

## 10. Effort (report B, XS<½d, S≈1d, M≈2-3d, L≈4-6d)

Schema adoption + l10n renumber S+S · prereqs XS–M each · foundation L ·
engine M · page M · harness M · resume L · markers M · banner S · divergence
S · conflict copies M · roamed receiver L · roamed editor L · interop M.
≈6–8 weeks v1 + ≈2 weeks v1.1.

## 11. Build order

0. Decisions + schema adoption (+ l10n renumber, independent)
1. Prerequisite fixes (any time; Replace-in-Files first — data loss)
2. Foundation (json → store/identity/area → mappings) + tabId
3. Engine → page → off-gate harness
4. Resume → markers → banner → divergence
5. Conflict copies
6. Roamed receiver → roamed editor → advertise capability
7. Cross-platform integration over a real third-party folder; snap check

## 12. Bead map

Epic **npplnx-vzz** (`bd show npplnx-vzz`; `bd dep tree npplnx-vzz`). Children:

- `npplnx-vzz.1` — DECISIONS: Linux-specific owner calls for Device Sync
- `npplnx-vzz.2` — Adopt the FROZEN shared schema v1+§7 (2026-11-06): copy into Linux docs, pin revision, extract conformance checklist
- `npplnx-vzz.3` — BUG: Replace in Files/Projects writes to disk behind open tabs (data loss) — port macOS ae3b151
- `npplnx-vzz.4` — BUG: keepAbsentSession dead on restore; missing/unreadable session files lose tabs and strand backups — port macOS e835bb1
- `npplnx-vzz.5` — BUG: TUI session + hot-exit backups follow Settings-on-cloud — pin to local (port macOS 49635d9)
- `npplnx-vzz.6` — BUG: Backup config mapping wrong — writes action="2", ignores isSnapshotMode (port macOS 713d564 mapping)
- `npplnx-vzz.7` — Save path replaces symlinks and resets file mode (g_file_set_contents) — evaluate g_file_replace_contents
- `npplnx-vzz.8` — BUG: NPPM_GETSETTINGSONCLOUDPATH returns "" while Settings-on-cloud is active
- `npplnx-vzz.9` — Foundation: src/json.c — extract + harden the in-tree JSON parser, add a deterministic writer
- `npplnx-vzz.10` — Foundation: devicesync.ini local store, device identity (+clone guard), single-writer lock, area resolver, master gate
- `npplnx-vzz.11` — Foundation: interop mappings — encoding<->IANA, language vocabulary, NFC/case path matching, plain-id + containment, ISO-8601 Z, SHA-256
- `npplnx-vzz.12` — Stable per-tab tabId persisted in session.xml (written only once minted)
- `npplnx-vzz.13` — Device Sync engine: publish per-device manifest + snapshots (src/devicesync.c)
- `npplnx-vzz.14` — Preferences: Device Sync page (Off by default, Folder only, cleanly removable)
- `npplnx-vzz.15` — Off-gate + safety invariant harness (tests/device-sync, Xvfb)
- `npplnx-vzz.16` — Resume UX: Continue from <device> (File menu, confirm dialog, ladder, snapshot lock)
- `npplnx-vzz.17` — .nextpad-root marker rootRef resolution + consent + containment hardening
- `npplnx-vzz.18` — Non-modal 'Continue from <device>' banner (update-card Action style)
- `npplnx-vzz.19` — Divergence indicator for in-place opens (size fast path + sha <=64 MB)
- `npplnx-vzz.20` — Provider conflict-copy detection beside open documents (Linux analogue of NSFileVersion)
- `npplnx-vzz.21` — Roamed edits v1.1 — receiver/origin side (Apply / Compare / Keep Mine / Later; acks; capability LAST)
- `npplnx-vzz.22` — Roamed edits v1.1 — editor side (editable copies, every save routes to a §7 record, outbox cleanup)
- `npplnx-vzz.23` — Cross-platform integration: Linux <-> macOS (+iOS sims) over a real third-party folder
- `npplnx-vzz.24` — Snap confinement: sync-area reachability, $SNAP_REAL_HOME defaults, denial messaging
- `npplnx-vzz.25` — L10n: reuse macOS Device Sync strings verbatim; route Linux-only strings via the wishlist

Related, outside the epic: `npplnx-5g7` — L10n wishlist renumber (blocks npplnx-vzz.25).
