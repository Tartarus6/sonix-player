# Podcast Playlists Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Add podcast-scoped playlists to the Podcast section, with create/manage/add/play/filter (`To Hear/All/Heard`) support and compatible import/backup behavior.

**Architecture:** Extend the existing library playlist DB (`M3U_*` tables + playlist metadata) with a playlist kind and podcast episode reference fields, reuse playlist management UI where safe, and add podcast-section entry points plus podcast-aware playlist content/playback resolution. Keep music playlists behavior intact by defaulting existing playlists to music scope and filtering by scope in UI.

**Tech Stack:** C, LVGL 9.6, SQLite3, Sonix player host/target Makefile (`sonix-player/Makefile`), embedded Linux/SDL host simulator.

**Spec:** `docs/superpowers/specs/2026-12-04-podcast-playlists-design.md`

## Global Constraints

- Preserve existing Music playlist behavior; existing playlists default to `music` scope.
- No mixed-scope playlists in v1 (D3). Podcast section manages podcast playlists only; Music manages music playlists only.
- Podcast playlist queue behavior: play selected entry, queue remaining entries in playlist stored order (D4).
- Remote-only podcast entries must be visible/countable (`entry_kind=podcast` participates in shown rule) (D5).
- Playlists entry lives inside `podcastpage` as pill/tab (D1).
- Podcast playlist content view: use focused podcast view under `gui/streaming/` if medialist adaptation is invasive (D2).
- Use additive SQLite migrations; do not break old DBs/backups.
- Keep changes small and consistent with existing C/LVGL style; no unrelated refactors.
- Before any PR push: run/open host simulator and provide manual test steps. Report total lines added/removed.

## File Structure

- Modify: `sonix-player/src/system/library/library.h` — playlist scope enum, extended row struct, scope-aware playlist metadata/API declarations.
- Modify: `sonix-player/src/system/library/library.c` — playlist schema migration, playlist_meta table, scope-aware CRUD, row read/write SQL, PLAYLIST_SHOWN visibility rule, kind-aware counts/pages.
- Modify: `sonix-player/src/system/library/playlists.h` — scope-aware facade API, podcast episode add/import helpers.
- Modify: `sonix-player/src/system/library/playlists.c` — scope-aware create/list/import/export/add-podcast-episode, M3U podcast tag round-trip.
- Modify: `sonix-player/src/gui/library/playlistpage.h` — scoped open/add APIs, wrappers for compatibility.
- Modify: `sonix-player/src/gui/library/playlistpage.c` — scope-aware browse/picker/import/add flows, podcast episode add.
- Modify: `sonix-player/src/gui/library/music.c` — use music-scoped playlist open wrapper (compat).
- Modify: `sonix-player/src/gui/library/medialist.c` — only minimal changes if needed; avoid invasive podcast coupling.
- Create: `sonix-player/src/gui/streaming/podcastplaylist.h` — focused podcast playlist list/content view API.
- Create: `sonix-player/src/gui/streaming/podcastplaylist.c` — podcast playlist content view with To Hear/All/Heard, play/queue/remove/reorder/actions.
- Modify: `sonix-player/src/gui/streaming/podcastpage.h/.c` — add Playlists pill/tab and navigation hooks.
- Modify: `sonix-player/src/gui/streaming/podcastcard.h/.c` — add "Add to playlist" action for podcast episodes.
- Modify: `sonix-player/src/gui/nowplaying/trackmenu.c` — add podcast-aware add-to-playlist behavior.
- Modify: `sonix-player/src/system/streaming/podcaststate.h/.c` or helper location as needed — episode identity/played lookup helpers if missing.
- Modify: language/resource files containing podcast/playlist strings (find exact file during implementation; likely `src/system/core/lang.c` or localization data files).
- Modify: `sonix-player/Makefile` only if new source files are not picked up by wildcard (verify; likely not needed).

## Review Focus

- Remote-only podcast entries: visible in list/count, playable/resolvable, and not hidden by `PLAYLIST_SHOWN`.
- Scope isolation: music playlists never appear in podcast picker/view and podcast playlists never appear in music; imports land in correct scope.
- Playback queue: selecting podcast playlist item queues remaining in stored order across feeds/remote entries without breaking normal podcast playback.
- Migration safety: old `M3U_*` tables get additive columns/meta defaults; existing music playlists still load/rename/backup/import.
- Identity/resolution: episode with `episode_id` resolves through podcast state/cache/download/enclosure fallback; direct-RSS/catalogue-missing entries do not become orphan/unplayable silently.

---

### Task 1: Extend playlist DB schema and metadata

**Files:**
- Modify: `sonix-player/src/system/library/library.h`
- Modify: `sonix-player/src/system/library/library.c`
- Test/Verify: build host

**Interfaces:**
- Consumes: existing playlist table naming `M3U_*`, `library_playlist_row_t`, `PLAYLIST_SHOWN` SQL macro.
- Produces: playlist kind metadata APIs and row fields for podcast entries; existing music callers continue compiling.

- [ ] **Step 1: Add playlist kind and row fields in `library.h`**

Add near playlist section:
```c
typedef enum {
    LIBRARY_PLAYLIST_KIND_MUSIC = 0,
    LIBRARY_PLAYLIST_KIND_PODCAST = 1,
} library_playlist_kind_t;

typedef enum {
    LIBRARY_PLAYLIST_ENTRY_MUSIC = 0,
    LIBRARY_PLAYLIST_ENTRY_PODCAST = 1,
} library_playlist_entry_kind_t;
```
Extend `library_playlist_row_t` with: `uint8_t entry_kind; long long feed_id; long long episode_id; char enclosure[1024]; char feed_title[256]; char image[512]; char feed_url[512]; char guid[256];`. Add APIs:
```c
bool library_playlist_get_kind(const char *name, library_playlist_kind_t *out);
bool library_playlist_set_kind(const char *name, library_playlist_kind_t kind);
int library_playlist_names_by_kind(library_playlist_kind_t kind, char ***names_out);
```

- [ ] **Step 2: Add metadata table and migration in `library.c`**

Create `playlist_meta(name TEXT PRIMARY KEY, kind INT NOT NULL DEFAULT 0)` in DB init/migration path. Add helper to ensure meta row exists. For existing `M3U_*` tables missing meta, insert `kind=music`. Add additive column migration for playlist tables: `entry_kind, feed_id, episode_id, enclosure, feed_title, image, feed_url, guid` with safe defaults. Use `PRAGMA table_info` checks before ALTER.

- [ ] **Step 3: Update playlist row SQL**

Update `playlist_create_locked` to include new columns. Update `playlist_append_locked` INSERT and bind all new fields. Update `playlist_row_read` to read new columns (defaulting when null/old). Update any SELECT column lists used by playlist page/count/move/remove helpers.

- [ ] **Step 4: Update visibility rule**

Change `PLAYLIST_SHOWN` to include podcast entries:
```c
#define PLAYLIST_SHOWN "(p.entry_kind=1 OR p.present<>0 OR EXISTS(SELECT 1 FROM MEDIA_TABLE m WHERE m.path = p.path))"
```
Verify count/page/remove-position/move queries still use this rule consistently.

- [ ] **Step 5: Implement kind APIs**

`library_playlist_create` should accept default music kind via existing behavior; add `library_playlist_create_kind(name, kind)` or set meta after create. `library_playlist_rename/drop` must update/remove `playlist_meta`. `library_playlist_names_by_kind` filters by meta join/lookup.

- [ ] **Step 6: Build verify**

Run: `make -C sonix-player sonix_player_host -j4`
Expected: compiles (or report exact missing deps/blocker).

- [ ] **Step 7: Commit**

```bash
git add sonix-player/src/system/library/library.h sonix-player/src/system/library/library.c
git commit -m "feat(library): extend playlist schema for podcast scope"
```

### Task 2: Extend playlists facade for scope and podcast entries

**Files:**
- Modify: `sonix-player/src/system/library/playlists.h`
- Modify: `sonix-player/src/system/library/playlists.c`
- Verify: host build

**Interfaces:**
- Consumes: Task 1 library APIs and extended `library_playlist_row_t`.
- Produces: scope-aware playlist facade used by playlistpage and podcast UI.

- [ ] **Step 1: Add scope-aware facade APIs**

In `playlists.h`, add:
```c
int playlists_for_each_kind(library_playlist_kind_t kind, playlists_name_cb_t cb, void *user);
bool playlists_create_kind(const char *name, library_playlist_kind_t kind);
bool playlists_add_podcast_episode(const char *name, const podcast_episode_t *ep,
                                   const char *feed_title, const char *feed_url,
                                   const char *feed_image, const char *local_path);
library_playlist_kind_t playlists_kind(const char *name);
```
Keep existing APIs as wrappers defaulting to music where appropriate.

- [ ] **Step 2: Implement podcast episode add**

In `playlists.c`, build `library_playlist_row_t` with `entry_kind=PODCAST`, `feed_id/episode_id/enclosure/feed_title/image/feed_url/guid`, title/artist/seconds from episode, `path` from local_path when present, `present` true if local file exists/cached/downloaded. Avoid card reads on GUI thread except when already acceptable.

- [ ] **Step 3: Update import/export for scope and podcast tags**

Export: include podcast metadata as extended M3U comment tags, e.g. `#SONIX-PODCAST;feed_id=...;episode_id=...;feed_url=...;guid=...;image=...;enclosure=...;feed_title=...;entry_kind=1`. Keep standard `#EXTINF` and path/enclosure line for compatibility.
Import: parse Sonix podcast tags when present; infer podcast scope from tags; otherwise use caller-provided target scope. Existing plain M3U imports unchanged.

- [ ] **Step 4: Build verify**

Run: `make -C sonix-player sonix_player_host -j4`
Expected: PASS.

- [ ] **Step 5: Commit**

```bash
git add sonix-player/src/system/library/playlists.h sonix-player/src/system/library/playlists.c
git commit -m "feat(playlists): add scoped and podcast episode playlist support"
```

### Task 3: Make playlistpage scope-aware

**Files:**
- Modify: `sonix-player/src/gui/library/playlistpage.h`
- Modify: `sonix-player/src/gui/library/playlistpage.c`
- Modify: `sonix-player/src/gui/library/music.c`
- Verify: host build

**Interfaces:**
- Consumes: Task 2 playlists facade.
- Produces: scoped playlist browse/picker UI for Music and Podcasts.

- [ ] **Step 1: Add scoped API surface**

In `playlistpage.h`, add:
```c
typedef enum { PLAYLISTPAGE_SCOPE_MUSIC = 0, PLAYLISTPAGE_SCOPE_PODCAST = 1 } playlistpage_scope_t;
void playlistpage_open_scope(playlistpage_scope_t scope);
void playlistpage_add_track_scope(const char *track_path, playlistpage_scope_t scope);
void playlistpage_add_podcast_episode(const podcast_episode_t *ep, const char *feed_title,
                                      const char *feed_url, const char *feed_image);
```
Keep existing functions as wrappers to music scope.

- [ ] **Step 2: Thread scope through playlistpage state**

Add static `playlistpage_scope_t current_scope`. `rebuild_rows()` lists only playlists for current scope via `playlists_for_each_kind`. Create/import/add operations use current scope. Prevent cross-scope listing.

- [ ] **Step 3: Podcast picker/add behavior**

When adding podcast episode, create/select podcast-scope playlists only. Batch add path APIs remain music-oriented; podcast uses episode metadata add. Show clear toast on incompatible operation.

- [ ] **Step 4: Update Music caller**

`music.c` `open_playlists()` calls `playlistpage_open_scope(PLAYLISTPAGE_SCOPE_MUSIC)` or wrapper.

- [ ] **Step 5: Build verify**

Run: `make -C sonix-player sonix_player_host -j4`
Expected: PASS.

- [ ] **Step 6: Commit**

```bash
git add sonix-player/src/gui/library/playlistpage.h sonix-player/src/gui/library/playlistpage.c sonix-player/src/gui/library/music.c
git commit -m "feat(ui): make playlist page scope-aware"
```

### Task 4: Add Playlists tab in Podcast section

**Files:**
- Modify: `sonix-player/src/gui/streaming/podcastpage.h`
- Modify: `sonix-player/src/gui/streaming/podcastpage.c`
- Verify: host build

**Interfaces:**
- Consumes: Task 3 `playlistpage_open_scope(PLAYLISTPAGE_SCOPE_PODCAST)`.
- Produces: D1 - Playlists pill/tab inside podcastpage.

- [ ] **Step 1: Add tab constant and UI entry**

In `podcastpage.c`, add `TAB_PLAYLISTS` and include/label `podcast_pill_playlists`. Add tabbar item in the same section tabbar used for Followed/Card/Trending. Keep tab order sensible (e.g. Followed, Card, Playlists, Trending or as approved; recommended near Card).

- [ ] **Step 2: Wire tab behavior**

When Playlists tab is selected, open podcast-scope playlistpage (`playlistpage_open_scope(PLAYLISTPAGE_SCOPE_PODCAST)`) and set return/switcher so Back returns to Podcast section with Playlists context. Avoid breaking existing JOB_FOLLOWED/CARD/TRENDING flows.

- [ ] **Step 3: Refresh/visibility rules**

Ensure offline/network visibility rules do not incorrectly disable local playlist management. Playlists tab should be available even when offline, like local podcast content.

- [ ] **Step 4: Build verify**

Run: `make -C sonix-player sonix_player_host -j4`
Expected: PASS.

- [ ] **Step 5: Commit**

```bash
git add sonix-player/src/gui/streaming/podcastpage.h sonix-player/src/gui/streaming/podcastpage.c
git commit -m "feat(podcast): add playlists tab in podcast section"
```

### Task 5: Podcast playlist content view with To Hear/All/Heard

**Files:**
- Create: `sonix-player/src/gui/streaming/podcastplaylist.h`
- Create: `sonix-player/src/gui/streaming/podcastplaylist.c`
- Modify: `sonix-player/src/gui/library/playlistpage.c` (open podcast playlist into this view)
- Modify: `sonix-player/src/gui/streaming/podcastpage.c` or relevant init wiring
- Verify: host build

**Interfaces:**
- Consumes: Task 1/2 playlist rows with podcast metadata; `podcaststate_*` for played/progress.
- Produces: focused podcast playlist view (D2) with To Hear/All/Heard filter and actions.

- [ ] **Step 1: Define view API**

`podcastplaylist.h`:
```c
void podcastplaylist_init(gui_config_t *cfg);
void podcastplaylist_open(const char *playlist_name);
extern lv_obj_t *podcastplaylist_screen;
```

- [ ] **Step 2: Render playlist rows**

Load rows via `library_playlist_page`/playlist facade. Render episode title, show/feed title, duration, progress/heard indicator. Use podcaststate lookup by `episode_id` first, then resolved local path. Provide empty states for no entries / all heard / none heard.

- [ ] **Step 3: Add To Hear/All/Heard filter**

Reuse podcastcard filter semantics/labels: Unheard/All/Heard (`podcast_filter_unheard/all/heard` or equivalent). Filter over shown rows without mutating playlist.

- [ ] **Step 4: Actions**

Support tap-to-play, play-next, remove from playlist, reorder (if feasible with existing pattern), and optional download. Play uses Task 6 resolver and queues remaining playlist entries in stored order (D4).

- [ ] **Step 5: Wire from playlistpage**

When browsing podcast-scope playlists, tapping a playlist opens `podcastplaylist_open(name)` instead of music medialist.

- [ ] **Step 6: Build verify**

Run: `make -C sonix-player sonix_player_host -j4`
Expected: PASS.

- [ ] **Step 7: Commit**

```bash
git add sonix-player/src/gui/streaming/podcastplaylist.h sonix-player/src/gui/streaming/podcastplaylist.c sonix-player/src/gui/library/playlistpage.c sonix-player/src/gui/streaming/podcastpage.c
git commit -m "feat(podcast): add podcast playlist content view"
```

### Task 6: Podcast episode resolution and playback queue

**Files:**
- Modify: `sonix-player/src/gui/streaming/podcastplaylist.c` (or helper module)
- Modify: `sonix-player/src/gui/streaming/podcastpage.c/.h` if reusing helpers
- Modify: `sonix-player/src/system/streaming/podcastcache.h/.c` / `podcastdl.h/.c` / `podcaststate.h/.c` only as needed
- Verify: host build

**Interfaces:**
- Consumes: podcast playlist row (`entry_kind`, feed_id, episode_id, enclosure, path, feed_title, image).
- Produces: playable path/queue insertion for local, cached, downloaded, or remote podcast entries.

- [ ] **Step 1: Implement entry resolver**

Add helper (static or internal API) that resolves a podcast playlist row to a playable path:
1. if `path` exists and is readable, use it;
2. else if downloaded via `podcastdl_path`, use it;
3. else if `podcastcache_find` by episode_id, use it;
4. else create cache path via `podcastcache_path` and write sidecars (`podcastcache_write_sidecars`) so `podcastpage_prepare_track` can fetch on demand; return cache path.

For rows missing episode_id, fallback to enclosure/guid identity as best effort.

- [ ] **Step 2: Play selected + queue remaining**

On play action in podcast playlist view, build ordered list of resolved paths for selected and subsequent shown/stored entries (D4: stored order). Use `playlist_load_paths_ordered` or existing ordered queue semantics; ensure no shuffle/repeat surprises match podcast expectations.

- [ ] **Step 3: Play next / enqueue**

Play next inserts resolved selected entry after current via `playlist_insert_next`. Batch enqueue uses `playlist_enqueue`.

- [ ] **Step 4: Build verify**

Run: `make -C sonix-player sonix_player_host -j4`
Expected: PASS.

- [ ] **Step 5: Commit**

```bash
git add sonix-player/src/gui/streaming/podcastplaylist.c sonix-player/src/gui/streaming/podcastpage.c sonix-player/src/gui/streaming/podcastpage.h
git commit -m "feat(podcast): resolve and queue podcast playlist entries"
```

### Task 7: Add-to-playlist actions in podcast UI and Now Playing

**Files:**
- Modify: `sonix-player/src/gui/streaming/podcastcard.c`
- Modify: `sonix-player/src/gui/nowplaying/trackmenu.c`
- Modify: `sonix-player/src/gui/library/playlistpage.c/.h` as needed
- Verify: host build

**Interfaces:**
- Consumes: `playlistpage_add_podcast_episode` (Task 3), podcast episode metadata in podcastcard, podcast identity in trackmenu.
- Produces: D3/D7-compliant add-to-playlist actions.

- [ ] **Step 1: Podcastcard episode menu action**

Add "Add to playlist" / `add_to_playlist` action in podcastcard episode menu (feed and local/card contexts where metadata is available). For feed episodes, pass `podcast_episode_t` + feed title/url/image. For local downloaded episodes, resolve metadata from sidecar/podcaststate if possible.

- [ ] **Step 2: Now Playing podcast-aware add**

In `trackmenu.c`, `add_to_playlist_cb`: if current track is podcast (`podcastcache_is_episode` or podcaststate identifies it), resolve episode metadata (feed_id/episode_id/enclosure/title/show/image) from cache sidecar/podcaststate/podcastdl; call `playlistpage_add_podcast_episode` and open podcast-scope picker. Else keep existing music `playlistpage_add_track(state.current_file)`.

- [ ] **Step 3: Scope isolation guard**

If a podcast episode cannot be resolved to podcast metadata, show clear toast and do not silently add it to music-scope playlist.

- [ ] **Step 4: Build verify**

Run: `make -C sonix-player sonix_player_host -j4`
Expected: PASS.

- [ ] **Step 5: Commit**

```bash
git add sonix-player/src/gui/streaming/podcastcard.c sonix-player/src/gui/nowplaying/trackmenu.c sonix-player/src/gui/library/playlistpage.c sonix-player/src/gui/library/playlistpage.h
git commit -m "feat(podcast): add podcast episodes to playlists from UI"
```

### Task 8: Language strings and asset parity

**Files:**
- Modify: `sonix-packer/assets/R3PII/usr/resource/sonix/language/*.ini`
- Modify: `sonix-packer/assets/R1/usr/resource/sonix/language/*.ini`
- Verify: grep/key presence

**Interfaces:**
- Consumes: new UI keys used by code.
- Produces: translated/fallback strings in all shipped language files.

- [ ] **Step 1: Identify new keys**

Add at least: `podcast_pill_playlists`, `podcast_playlist_add`, `podcast_playlist_empty`, `podcast_playlist_remote_unavailable` (if used), and any new toasts/labels introduced. Reuse existing keys (`add_to_playlist`, `podcast_filter_unheard/all/heard`, etc.) where possible.

- [ ] **Step 2: Update all 14+14 language files**

For English, add clear text. For other locales, add reasonable translations if confident, otherwise use English fallback text consistently marked by project convention (prefer English value over missing key). Keep file encoding/format intact.

- [ ] **Step 3: Verify key presence**

Run: `grep -l "podcast_pill_playlists" sonix-packer/assets/R3PII/usr/resource/sonix/language/*.ini | wc -l` and same for R1.
Expected: 14 and 14.

- [ ] **Step 4: Commit**

```bash
git add sonix-packer/assets/R3PII/usr/resource/sonix/language sonix-packer/assets/R1/usr/resource/sonix/language
git commit -m "chore(i18n): add podcast playlist strings"
```

### Task 9: Build, simulator run, and manual test steps

**Files:**
- Modify: none (unless build fixes required)
- Verify: host build/simulator launch

- [ ] **Step 1: Clean build host**

Run: `make -C sonix-player sonix_player_host -j4`
Expected: builds `sonix-player/sonix_player_host`.

- [ ] **Step 2: Try launching simulator**

Try in order (environment dependent):
1. `cd sonix-player && xvfb-run -a ./sonix_player_host` (headless CI-style smoke)
2. If DISPLAY available: `cd sonix-player && ./sonix_player_host`
3. If SDL/video deps missing, report exact blocker and provide build/run steps for user's machine.

Record what worked, what failed, and logs/screenshots if possible.

- [ ] **Step 3: Prepare manual test steps for user**

Provide steps covering:
- Open Streaming > Podcasts > Playlists tab (D1).
- Create/rename/delete a podcast playlist.
- From a podcast episode menu, add episode to podcast playlist; confirm it appears only in Podcast scope.
- Open podcast playlist, switch `To Hear / All / Heard`, verify status reflects podcaststate.
- Play an entry; verify selected plays and remaining queue in stored order.
- Add podcast episode from Now Playing track menu (when podcast playing) -> podcast picker.
- Backup/import playlist; verify music playlists unaffected.
- Existing Music > Playlists behavior unchanged.

- [ ] **Step 4: Commit any build fixes**

```bash
git add -A
git commit -m "fix: build issues for podcast playlists"
```
(only if needed)

### Task 10: Final verification and delivery report

**Files:**
- Modify: none

- [ ] **Step 1: Run final build**

Run: `make -C sonix-player sonix_player_host -j4`
Expected: PASS.

- [ ] **Step 2: Collect diff stat**

Run: `git status --short` and `git diff --stat` (and `git diff --cached --stat` if staged). Also report totals with `git diff --numstat` summarized.
Expected: report lines added/removed in code (exclude generated/vendor dirs if any; be explicit).

- [ ] **Step 3: Confirm no unintended files**

Ensure lvgl clone/build artifacts not committed unless intended. Keep changes focused.

- [ ] **Step 4: Report to user**

Include: what was implemented, decisions D1-D5 applied, build/simulator result, manual test steps, lines added/removed, and branch/commit/patch location. Do not push PR without explicit confirmation.

## Execution Handoff

Plan complete and saved to `docs/superpowers/plans/2026-12-04-podcast-playlists.md`. Please review the plan. The user already requested multi-agent execution ("coordenar múltiplos agentes") and approved D1-D5. Recommended execution: **Subagent-driven development** for parallel workstreams with integration/review gates, because the feature spans schema, multiple GUI subsystems, and playback resolution with meaningful regression risk. After plan approval, use `superpowers:subagent-driven-development`.
