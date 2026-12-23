# UK Rail Pinned

A fork/rewrite of the phone-side of **UK Rail** for Pebble (by Ben Gill /
zeroesandones, appstore id `c1f17d76aabe41fd9d1060dc`), rebuilt around one
feature: **pin a specific train and get told when it is due at BOTH ends of
the journey.**

> The original's watch-side source is not public (its GitHub repo is gone),
> so the watch app here is written from scratch against the same AppMessage
> data the original's PebbleKit JS produced. The phone-side data plumbing is
> derived from the original's bundled source map. Contact the original
> developer before publishing anything based on this.

## What it does

- **Departures** – next trains between your start and destination (LDBWS,
  via the free UK Rail server proxy or your own Rail Data Marketplace key,
  exactly like the original).
- **Detail** – one train showing *both* ends of the journey: departure time
  + platform at the start, arrival time at the end, every calling point.
- **Pin** – long-press UP on a train to pin it. Up to 10 pins, stored on the
  phone (`pinnedTrains` in localStorage) and mirrored on the watch.
- **Platform-change alerts** – the platform at pin time is remembered;
  whenever a board shows a different platform for a pinned train (checked
  on every pinned-list refresh AND every departures fetch), the watch shows
  "LEI>NOT PLATFORM CHANGE: 3 > 5" and vibrates. One alert per change, not
  per sync. Note: LDBWS only reports the platform at the board's own
  station and calling points carry no platform field, so this covers the
  DEPARTURE platform; the arrival platform would need the (unproxied)
  GetArrivalBoard operation.
- **Reminders** – each pin schedules two on-watch timers:
  - when the train is due to **depart your start station**, and
  - when it is due to **arrive at your destination**.
  When they come due the watch shows a banner and vibrates. Note: Pebble
  watch apps only run while open, so these fire while the app is on screen
  (the true OS-level reminder service is not exposed in SDK 4.44's public
  headers). When the phone next syncs a pinned train it pushes refreshed
  live times and the watch re-arms the timers.
- **Carriage count** – every departure row and the detail screen show the
  train's scheduled formation ("5 cars") from LDBWS's `length` field, with
  same-day formation changes flagged ("part runs from …", "reversed
  formation"). Operators that don't report a length (e.g. some
  CrossCountry services send `length: 0`) simply show nothing.
- **Pinned screen** – every pinned train with live departure/arrival times,
  countdowns, and on-time/delayed/cancelled status. Tracked against the
  origin board *and* the destination board (with a look-back), so tracking
  survives the train leaving your start station.
- Long-press DOWN unpins.

## Build

Built and verified with **pebble-tool 5.5.0 / SDK 4.44** (installs via
`uv tool install pebble-tool && pebble sdk install latest`). The project uses
the modern `package.json` layout; `pebble build` produces
`build/uk-rail-pinned.pbw` for emery, chalk, diorite and basalt.

```
pebble build
pebble install --phone <phone>   # or: pebble install --emulator emery
```

Note: `appinfo.json` is kept for reference only; the build reads
`package.json`. If you open this in CloudPebble, it will still work but the
`package.json` form is what the current CLI expects.

- Target platforms: emery (Time 2), chalk, diorite, basalt. UI is designed
  for the 144x168 colour screens and degrades on 1-bit diorite.
- The settings page (Clay) is the original's: pick **UK Rail** (free proxy,
  no setup) or **Personal Key** (raildata.org.uk LDBWS subscription).
- `src/pkjs/stations.js` is the bundled ~2,600-station database from
  davwheat/uk-railway-stations (ODbL), used for station-name resolution.

## Controls

| Screen     | Control              | Action                    |
|------------|----------------------|---------------------------|
| Lists      | UP / DOWN            | scroll rows               |
| Lists      | SELECT               | open train detail         |
| Detail     | long-press UP        | pin this train            |
| Detail/Pinned | long-press DOWN   | unpin selected            |
| Any list   | BACK                 | previous screen           |
| Any list   | long-press BACK      | toggle Pinned <-> Departures |
| Station    | UP / DOWN            | change letter             |
| Station    | SELECT               | next slot, then SAVE      |

Set start/end stations from the settings flow: the app asks for a 3-letter
CRS code (e.g. `KGX`, `LEI`) and resolves the name via the bundled database.

## Message protocol (watch <-> phone)

Watch -> phone: `Command` (`list_pins`, `departures`, `departure_detail`,
`pin_add`, `pin_remove`, `track_pin`, `station_search`), `ArgFrom`, `ArgTo`,
`ArgIndex`, `ArgSeq`, `Clock12`.

Phone -> watch: `Seq`, `Rows` (packed `text\tsub\tcode\tcode2\tkind` lines,
`\n`-joined), `ErrorText`, `ResolvedCode`/`ResolvedName`, and for pins:
`PinServiceId`, `PinDepTime`, `PinArrTime`, `PinDepMin`, `PinArrMin`.

Row `kind` field: `K` = head block, `W` = wrapped text, plus a status char
`G`/`D`/`C` that colours the sub line (green-ish/on-time, amber/delayed,
red/cancelled) — the original UK Rail scheme. A 7th field (`extra`, after
`sub2`) carries the carriage count / formation note, drawn small and grey.

## Automated releases

Pushes to `main` that touch source run `.github/workflows/release.yml`:

1. **version** – bumps the semver from the commit-message label
   (`MAJOR:`/`BREAKING` → major, `FEAT:` → minor, otherwise patch) and
   collects release notes from the commits since the last tag.
2. **build** – stamps the version, `pebble build`, smoke-tests the built
   JS bundle, uploads the PBW as a workflow artifact.
3. **publish** – `pebble publish --non-interactive` uploads the PBW to
   the Pebble appstore with the release notes, authenticating via GitHub
   OIDC (`id-token: write`, no stored secret), then tags the commit and
   cuts a GitHub release with the PBW attached.

Prerequisites (one-time):
- The app's UUID must already exist in the Pebble appstore under your
  account — do the **first** publish interactively (`pebble login` then
  `pebble publish`) or via the Developer Dashboard, so the listing
  fields (name, description, category, icons, screenshots) are set by
  a human. Subsequent releases only need the PBW + notes.
- `pebble publish` rejects versions that were already used; the
  tag-driven bump keeps versions monotonic.

`ci.yml` runs the build on pull requests for fast feedback.

## Verified

- Compiles clean on SDK 4.44 (pebble-tool 5.5.0) for emery/chalk/diorite/basalt.
- The phone-side logic was exercised end-to-end under Node against the live
  LDBWS API (Leicester -> Nottingham): departures list, pin_add (stores the
  service with departure + arrival times), list_pins and track_pin (live
  countdowns: "Departs in 2 min / Due at destination in 29 min") all behave
  correctly, including the real-time delay shown as "Exp 13:25".
- The UK Rail server proxy's `filterCrs` currently returns empty boards, so
  departures now fall back to an unfiltered board + client-side filtering on
  destination/calling points (the same workaround the original app used).

## Known limitations / TODO

- Station picking is CRS-code entry only; the original's name search, GPS
  nearest-station, favourites and London-any group are not ported.
- A pinned train that is >2h away when pinned won't appear on either board
  yet; its scheduled times come from the pin itself until it enters the
  board window.
- Reminder timing is in-app (app timers), so alerts only appear while the
  app is running on the watch. For fire-and-forget OS notifications you'd
  need the companion phone app or a firmware reminder API.
- Compiles clean on SDK 4.44 for emery/chalk/diorite/basalt, but not yet
  tested on hardware or the emulator. Expect UI polish.

## Attribution & licence

- Data: National Rail Darwin / LDBWS. Station DB: davwheat/uk-railway-stations (ODbL).
- Original app concept & phone-side data layer: Ben Gill (UK Rail). Please
  get the original repo or the developer's blessing before publishing.
