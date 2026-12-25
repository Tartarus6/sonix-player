# Podcast Playlists in Podcast Section

## Context

Issue: [Tartarus6/sonix-player#7](https://github.com/Tartarus6/sonix-player/issues/7) — "Integrate Playlists into the Podcast Section".

Users can create/manage playlists in Music, but Podcasts has no playlist area. For larger podcast libraries, playlists help organize episodes (For Later, Commuting, topic-based). The request asks for a Playlists area directly in the Podcast section, similar to Music; selecting music playlists in Music and podcast playlists in Podcasts; and podcast playlist listening status `To Hear · All · Heard`.

## Goals

- Add a Playlists area in the Podcast section, similar to Music.
- Allow playlists to be scoped/selected for Music vs Podcasts (no cross-section clutter).
- Support podcast episode playlist entries, including episodes that are remote/catalogue-backed and episodes downloaded/cached locally.
- Show podcast playlist listening status with `To Hear · All · Heard`, consistent with existing podcast semantics.
- Reuse existing playlist management patterns where practical (create/rename/delete/backup/import/add).

## Non-goals

- Redesigning the whole Music playlist system.
- Full cloud sync of playlists.
- Changing podcast playback engine behavior beyond what is needed to play/queue playlist entries.
- Supporting arbitrary mixed media playlists in v1 (unless trivial); scope separation is the default.

## Current Architecture (relevant)

- **Music playlists UI**: `sonix-player/src/gui/library/music.c` has `MUSIC_TILE_PLAYLISTS` -> `playlistpage_open()`. `gui/library/playlistpage.{h,c}` handles browse/picker, create/rename/delete, backup/import `.m3u`, background add/favourites.
- **Playlist storage**: `system/library/playlists.{h,c}` is a facade over library DB tables named `M3U_<name>`. `system/library/library.{h,c}` owns schema and CRUD. Row: `library_playlist_row_t { path[1024], title[512], artist[256], long seconds, bool present }`.
- **Playlist display/playback**: `gui/library/medialist.c` opens `LIBRARY_LIST_PLAYLIST`; playback queue is `system/playback/playlist.*` (separate concept).
- **Podcasts**: `gui/streaming/podcastpage.c` has one screen with `Followed/Card/Trending` tabs. `gui/streaming/podcastcard.c` shows show/feed episodes with `Unheard/All/Heard` filter. Listening state is in `system/streaming/podcaststate.*` (`podcast.db`, keyed by episode id or file path, `played/position/touched`). Episodes may be remote catalogue entries, cache files (`podcastcache.*`), or permanent downloads (`podcastdl.*`).

## Approaches Considered

### 1. Scoped playlists in library DB (recommended)

Add playlist scope/kind metadata (`music`, `podcast`) and extend playlist rows to represent podcast episode refs. Reuse `playlistpage` and playlist DB infrastructure, adding podcast-aware rendering/playback.

- **Pros**: Reuses mature playlist CRUD/import/export/DB patterns; matches issue intent; minimal duplication; clear scope selection.
- **Cons**: Requires schema migration and API changes across library/playlists/playlistpage/medialist; podcast remote episode resolution adds complexity.

### 2. Separate podcast playlist subsystem in `podcast.db`

Create podcast-specific playlist tables in `podcast.db` and a parallel podcast playlist UI.

- **Pros**: Clean domain separation; no music playlist schema churn.
- **Cons**: Duplicates playlist management/UI/import/export logic; higher maintenance and behavior drift risk.

### 3. M3U-only extended format

Keep playlists as M3U with extended tags for podcast refs.

- **Pros**: Small DB change.
- **Cons**: Fragile for remote/cache/download lifecycle; poor parity with existing DB-backed playlist UX; not recommended.

**Chosen approach:** 1 (approved by user).

## Design (Approach 1)

### 1) Data model / schema

#### Playlist scope metadata

Add persistent playlist metadata for scope. Two viable options:

- **A1 (preferred):** metadata table in library DB, e.g. `playlist_meta(name TEXT PRIMARY KEY, kind INT, created INT, updated INT)`. `kind`: `0=music`, `1=podcast`.
- **A2:** encode kind in table naming/prefix; rejected as opaque and migration-unfriendly.

Migration:
- On open/init, create `playlist_meta` if missing.
- For existing `M3U_*` tables with no meta row, default to `music`.
- Ensure rename/delete/create/update keep meta in sync.

#### Playlist row extension

Extend `library_playlist_row_t` with podcast episode fields:

```c
typedef enum {
    LIBRARY_PLAYLIST_ENTRY_MUSIC = 0,
    LIBRARY_PLAYLIST_ENTRY_PODCAST = 1,
} library_playlist_entry_kind_t;

typedef struct {
    char path[1024];          // local file path when available; may be empty for remote-only podcast entry
    char title[512];
    char artist[256];         // podcast: author/show or episode author as available
    long seconds;
    bool present;             // local file present/downloaded/cached-resolvable
    uint8_t entry_kind;       // music/podcast
    long long feed_id;        // podcast episode identity
    long long episode_id;
    char enclosure[1024];     // remote media URL
    char feed_title[256];     // show/podcast name
    char image[512];          // episode/show image URL
} library_playlist_row_t;
```

SQLite table migration for existing `M3U_*` tables:
- `ALTER TABLE <table> ADD COLUMN entry_kind INT DEFAULT 0;`
- `ADD COLUMN feed_id INTEGER DEFAULT 0;`
- `ADD COLUMN episode_id INTEGER DEFAULT 0;`
- `ADD COLUMN enclosure TEXT DEFAULT '';`
- `ADD COLUMN feed_title TEXT DEFAULT '';`
- `ADD COLUMN image TEXT DEFAULT '';`

Update all playlist row read/write SQL in `library.c` (`playlist_create_locked`, `playlist_append_locked`, `playlist_row_read`, page/count queries as needed). Keep backward compatibility by defaulting new columns.

### 2) Library/playlists API changes

In `library.h/.c`:
- Add scope-aware names/listing: `library_playlist_names_by_kind(kind, ...)` or filter arg; keep existing function for compatibility (returns all or music-only depending on call sites - prefer explicit new API).
- Add metadata get/set: `library_playlist_get_kind`, `library_playlist_set_kind`.
- Ensure create/rename/drop updates `playlist_meta`.
- Extend append/page/rows/move/remove to handle new columns.
- Add helper to detect podcast playlist: `library_playlist_is_podcast(name)`.

In `playlists.h/.c`:
- Add scope-aware APIs: `playlists_for_each_kind`, `playlists_create_kind`, `playlists_import` with target kind/scope option (or separate import path), `playlists_add_podcast_episode(...)`.
- Podcast add resolves display metadata from `podcast_episode_t`/state/cache/download; stores local path if downloaded/cached, else remote ref.
- Backup/export `.m3u`: for music keep current format. For podcast playlists, write extended M3U with custom tags/comments for podcast refs (e.g. `#SONIX-PODCAST:feed_id=...;episode_id=...;enclosure=...;feed_title=...;image=...`) plus `#EXTINF`/path line when local path exists, or enclosure URL fallback. Import must parse these tags safely and ignore unknown tags.
- Import selection: when importing in Podcast section, default/create as podcast-scope; in Music, music-scope. If ambiguous, preserve marker metadata where present.

### 3) Playlist page UI

`gui/library/playlistpage.*`:
- Add scoped open/picker APIs:

```c
void playlistpage_open_music(void);      // or playlistpage_open(kind)
void playlistpage_open_podcast(void);
void playlistpage_add_track_to_kind(...); // optional compatibility wrapper
void playlistpage_add_podcast_episode(const podcast_episode_t *ep, const char *feed_title, const char *feed_image);
```

- Keep old `playlistpage_open()`/`playlistpage_add_track()` as wrappers for Music compatibility.
- Browse mode: list only playlists of current scope. Title reflects context (`playlists` / Podcast playlists label).
- Picker mode: when adding a podcast episode, show/create podcast playlists only.
- Import UI: scan candidates as before; imported playlist gets current scope. Optionally show scope badge only in debug/dev; normal UX should be section-filtered.
- Backup format remains accessible from row menu.

### 4) Podcast section integration

`gui/streaming/podcastpage.c`:
- Add a Playlists tab/pill in the section tabbar (`TAB_PLAYLISTS`), alongside Followed/Card/Trending. Label: `podcasts`-style playlist name (`podcast_pill_playlists` / localized).
- When Playlists tab is active, show podcast playlists list (reuse playlistpage UI embedded, or navigate to playlistpage screen with return path back to podcast section). Preferred: navigate to playlistpage in podcast mode for consistency with Music, with back returning to Podcast section and restoring tab.
- Alternatively embed list in podcastpage; higher code churn. Preferred MVP: dedicated playlistpage screen opened from Podcasts.

`gui/streaming/streaming.c` remains unchanged (Podcasts tile still opens podcast section).

### 5) Podcast playlist content view and listening status

Displaying podcast playlist contents requires podcast-aware row rendering:

- Extend `medialist.c` or add a podcast-playlist list mode. Since medialist is heavily music/library oriented, add a focused podcast-playlist viewer path (either new `podcastplaylistview` in streaming GUI or minimal medialist adaptation). **Preferred:** adapt medialist/list infrastructure only if low-risk; otherwise create `gui/streaming/podcastplaylistpage.c` / reuse `podcastcard`-style row rendering for a single playlist.
- Simpler path: open podcast playlist in a podcastcard-like list screen with filter tabbar `To Hear / All / Heard`, reusing `podcaststate` played logic. Rows show episode title, show name, duration/progress, heard dot/check.

Decision for implementation:
- Use a **new `podcastplaylist.c/h` view** under `gui/streaming/` if medialist coupling proves invasive; otherwise extend medialist. The implementing agent should pick the lower-risk path after inspecting medialist playlist hooks. Design doc allows either, but requires same UX/result.

Required UX:
- Playlist contents view has `To Hear · All · Heard` filter (same labels/semantics as podcast show page, using `podcaststate_is_played` / episode state).
- Play/resume/play-next/download actions work for entries.
- Remove/reorder supported as in Music playlists.

### 6) Playback / resolution

When playing a podcast playlist entry:
- If local `path` exists and is playable, enqueue/play it.
- Else resolve by `episode_id/feed_id`: find cached file (`podcastcache_find`), downloaded file (`podcastdl_path`), or stream from enclosure. Use existing podcast playback path (`podcastpage_feed_play` patterns / `podcastcache_start` / `podcastpage_prepare_track`).
- Mark listening state through existing `podcaststate_note`/prepare hooks.

Need a small resolver utility in podcast subsystem, e.g. `podcast_resolve_episode_path(...)` or reuse podcastpage helpers.

### 7) Import/export and selection semantics

- Backup writes to existing Playlist folder. Podcast playlists include extended tags so they round-trip.
- Import in Podcast section creates podcast-scope playlists; in Music creates music-scope playlists.
- If an imported file contains Sonix podcast tags, prefer podcast scope unless user explicitly imported from Music? Better: infer from tags when unambiguous; otherwise use current section scope.
- Existing music `.m3u` import behavior remains unchanged.

### 8) Migration / compatibility

- Old DBs: existing playlist tables get new columns with defaults; all existing playlists default to music scope.
- Old backups: standard M3U still imports as music (or current section). No breakage.
- New backups with podcast tags: older versions may ignore tags; acceptable if documented.

## Risks

- **Schema migration on embedded SQLite**: must be safe on interrupted startup; use additive ALTERs and guard by column existence.
- **Medialist coupling**: medialist assumes music library rows/paths; podcast entries may need separate view.
- **Remote episode identity**: episode may have no local path yet; playback must resolve reliably.
- **Performance/memory**: avoid loading large playlist arrays; keep page-based reads.

## Verification

- Build host target: `make sonix_player_host` in `sonix-player/` (or project’s documented build). If deps missing, report exact blocker.
- Static/code checks: compile warnings clean in touched files.
- Manual test checklist (for device/maintainer):
  - Create/rename/delete podcast playlist in Podcast section.
  - Add episode from podcast feed/card to podcast playlist.
  - Filter playlist by To Hear/All/Heard.
  - Play local downloaded and remote/cache-resolved episode from playlist.
  - Backup/import podcast playlist; music playlists remain in Music only.
  - Existing music playlists unaffected.

## Multi-agent execution plan (after approval)

1. **Agent A - Storage/schema**: `library.h/.c`, `playlists.h/.c`, migration, tests/compile checks for API.
2. **Agent B - Podcast UI/navigation**: `podcastpage.c/h`, podcast playlist view/screen, tab/entry integration, lang strings.
3. **Agent C - Playlist UI/adapters**: `playlistpage.c/h`, `music.c` wrappers, add-podcast actions from podcastcard/trackmenu.
4. **Agent D - Verification/integration**: wiring, build, regression grep, patch cleanup, final report.

Agents run in parallel where file ownership is disjoint; integration pass resolves conflicts.

## Builder Check Resolutions (proposed)

### BC1 - Playback queue semantics
- **Proposal**: tapping a podcast playlist entry plays that entry and queues subsequent entries in **playlist stored order** (same mental model as Music). The filter (`To Hear/All/Heard`) is a view; it does not redefine queue unless we later add explicit "play filtered". v1 uses full playlist order after selected entry.
- **Rationale**: predictable, simple, matches Music. Queue may span shows/feeds and include remote entries; resolver handles each entry.

### BC2 - Remote-only visibility / `present`
- **Problem**: `PLAYLIST_SHOWN` currently requires `present<>0 OR EXISTS in MEDIA_TABLE`; remote podcast entries would be hidden.
- **Proposal**: extend visibility rule to include podcast entries: `entry_kind=1 OR present<>0 OR EXISTS(...)`. `present` keeps meaning "local file present/cached/downloaded". Counts/pages/drag positions use the same shown rule. Remote-only podcast rows are visible and counted.

### BC3 - Add-to-podcast-playlist surfaces
- **Proposal (v1)**: add action in podcast feed/card episode menu (`podcastcard.c`), podcastpage episode contexts where applicable, and Now Playing track menu when current track is a podcast episode (`podcastcache_owns`/podcast state identifies it). Continue Listening row action can be v2 if metadata is inconvenient.
- **Metadata**: add-podcast-playlist APIs take a `podcast_episode_t`/resolved episode ref. When only path is known, resolve via podcaststate/cache sidecar/feed metadata before creating a podcast-scope entry.

### BC4 - Canonical identity / direct RSS
- **Proposal**: primary identity is `(feed_id, episode_id)` when `episode_id > 0`. Store `feed_url` and `guid`/enclosure as fallback metadata for direct RSS/catalogue-missing resolution. Add `char feed_url[512]; char guid[256];` to row if needed; alternatively store `feed_url` in `image`-adjacent field and use enclosure as fallback. Final field choice is an implementation detail, but resolver must handle direct RSS feeds whose ids are local/non-catalogue.
- **State lookup**: `podcaststate` already supports episode id and file path; playlist view should check played by episode id first, then by resolved local path.

### BC5 - Playlists entry in Podcasts
- **Decision**: **Pill/tab inside `podcastpage`** (`TAB_PLAYLISTS`). Keeps Playlists inside Podcast section, consistent with issue wording.

### BC6 - Mixed-scope playlists
- **Decision**: **Disallow in v1**. Podcast section creates/adds podcast-scope playlists only; Music creates/adds music-scope only. Import infers scope from Sonix podcast tags when present, otherwise uses current section scope. Incompatible add/import gets a clear toast/error, no silent conversion.

### BC7 - Now Playing add for podcast episode
- **Proposal**: when playing a podcast episode, "Add to playlist" creates a podcast-scope entry with episode metadata (not plain music-path behavior). Track menu detects podcast episode via `podcastcache_owns`/podcaststate lookup and opens podcast playlist picker. This prevents wrong-scope/path-only entries.

## Decisions (approved)

- **D1 Playlists location in Podcasts**: pill/tab `Playlists` inside `podcastpage` (**recommended/proposed**).
- **D2 Podcast playlist content view**: focused podcast playlist view under `gui/streaming/` if medialist adaptation is invasive; otherwise adapt medialist (**recommended: focused view first if invasive**).
- **D3 Mixed-scope playlists**: disallowed in v1 (**recommended/proposed**).
- **D4 Queue behavior**: play selected + queue remaining in playlist stored order (**proposed**).
- **D5 Remote-only visibility**: show/count podcast entries by `entry_kind=podcast` even without local media presence (**proposed**).

User approved D1-D5 on 2026-12-04. Additional delivery requirements: before any PR push, run/open host simulator and provide test steps; report lines added/removed.
