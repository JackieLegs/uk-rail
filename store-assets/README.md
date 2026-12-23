# Appstore listing assets

## Screenshots (emery / Pebble Time 2, 200x228 - exact store size)

- `emery_pinned.png` - the Pinned screen (empty state): "Pin a train from Departures"
- `emery_station.png` - the station-code entry screen

Captured live from the emulator during development. NOTE: only two screens could be
captured in the headless build environment (the emulator's SDL display detaches from
the virtual X server ~60s after boot, and the app does not auto-relaunch afterwards).
The departures-list and train-detail screens - the most feature-rich views - could not
be captured here. Re-capture them on a machine with a display, or from a physical watch,
before submitting:

    pebble screenshot --all-platforms

The store accepts up to 5 screenshots per platform.

## Icons

- `icon_small.png` (80x80), `icon_large.png` (144x144) - generated placeholder icons
  (train + pin badge). The store can auto-generate these from the app name if omitted.
