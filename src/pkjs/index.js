// ---------------------------------------------------------------------------
// UK Rail Pinned - PebbleKit JS (runs on the phone)
//
// Fork of the phone side of "UK Rail" (MIT attribution: Ben Gill /
// zeroesandones). Data plumbing is unchanged: LDBWS GetDepBoardWithDetails
// via the UK Rail server proxy or a personal Rail Data Marketplace key.
//
// What is new here:
//   - PINNED TRAINS: pin one specific service; it is stored in localStorage,
//     tracked against live boards at BOTH ends of the journey, and its
//     departure/arrival times are pushed to the watch so it can schedule
//     on-watch reminders.
//   - Pinned rows carry the service id and times in dedicated AppMessage
//     keys (PinServiceId / PinDepTime / PinArrTime) so the watch can mirror
//     them into persist storage.
//
// New commands (watch -> phone), on top of the original protocol:
//   list_pins   -> Rows (pinned trains, head block per pin) + one message
//                  per pin carrying PinServiceId/PinDepTime/PinArrTime and
//                  live countdowns (PinDepMin/PinArrMin).
//   pin_add     -> pins the service at ArgIndex of the last departures/detail
//                  list, then behaves like list_pins.
//   pin_remove  -> unpins the service at ArgIndex.
//   track_pin   -> detail view of one pinned service, both ends, refreshed.
// ---------------------------------------------------------------------------

var Clay = require('pebble-clay');
var clayConfig = require('./config.json');
var clay = new Clay(clayConfig, null, { autoHandleEvents: true });

var STATIONS = require('./stations.js');

var STATION_NAME = {};
STATIONS.forEach(function (s) { STATION_NAME[s[0]] = s[1]; });

// ---- Data sources (unchanged from UK Rail) ---------------------------------

var DEFAULT_BASE =
  'https://api1.raildata.org.uk/1010-live-departure-board-dep1_2/LDBWS/api/20220120';
var SERVER_BASE = 'https://uk-rail-api.uk-rail-api.workers.dev';

function getSettings() {
  try { return JSON.parse(localStorage.getItem('clay-settings')) || {}; }
  catch (e) { return {}; }
}

function creds() {
  var s = getSettings();
  var base = (s.ApiBase || '').trim() || DEFAULT_BASE;
  base = base.replace(/\/+$/, '');
  return { key: (s.ApiKey || '').trim(), base: base };
}

function dataSource() {
  var s = getSettings();
  var m = s.DataSource;
  if (m === 'server' || m === 'personal') return m;
  if (m === 'key') return 'personal';
  return (s.ApiKey || '').trim() ? 'personal' : 'server';
}

function installId() {
  var id = null;
  try { id = localStorage.getItem('installId'); } catch (e) { id = null; }
  if (id && /^[A-Za-z0-9-]{8,64}$/.test(id)) return id;
  id = 'xxxxxxxx-xxxx-4xxx-yxxx-xxxxxxxxxxxx'.replace(/[xy]/g, function (ch) {
    var r = Math.random() * 16 | 0;
    return (ch === 'x' ? r : (r & 0x3 | 0x8)).toString(16);
  });
  try { localStorage.setItem('installId', id); } catch (e) { /* keep */ }
  return id;
}

function sources() {
  var c = creds();
  var mine = c.key ? { kind: 'key', base: c.base, headers: { 'x-apikey': c.key } } : null;
  var server = { kind: 'server', base: SERVER_BASE,
                 headers: { 'X-UKRail-Install': installId() } };
  if (dataSource() === 'server' || !mine) return [server];
  return [mine, server];
}

function worthFailingOver(src, status) {
  if (status === 0 || status >= 500 || status === 429) return true;
  return src.kind === 'key' && (status === 401 || status === 403);
}

function serverError(status, fallback) {
  if (status === 429) return 'Too many requests - wait a minute';
  if (status === 503) return 'Service busy - try again soon';
  if (status === 502 || status === 504) return 'National Rail not responding';
  if (status === 401) return 'Update UK Trains';
  return fallback;
}

var TIMEOUT_WITH_FALLBACK = 6000;
var TIMEOUT_LAST = 12000;

function fetchBoard(path, cb) {
  var list = sources();
  var i = 0;
  (function attempt() {
    var src = list[i];
    var more = i + 1 < list.length;
    requestJSON(src.base + path, src.headers, function (err, data, status) {
      if (err && more && worthFailingOver(src, status)) { i++; attempt(); return; }
      if (err && src.kind === 'server') err = serverError(status, err);
      cb(err, data);
    }, more ? TIMEOUT_WITH_FALLBACK : TIMEOUT_LAST);
  })();
}

// ---- Outbound queue (unchanged) ---------------------------------------------

var sendQueue = [];
var sending = false;

function pump() {
  if (sending || sendQueue.length === 0) return;
  sending = true;
  var msg = sendQueue.shift();
  Pebble.sendAppMessage(msg, function () {
    sending = false; pump();
  }, function () {
    sending = false; pump();
  });
}

function enqueue(msg) { sendQueue.push(msg); pump(); }

var MAX_PAYLOAD = 1800;

function cleanField(s) {
  return String(s === undefined || s === null ? '' : s)
      .replace(/[\t\n\r]+/g, ' ');
}

function sendRows(seq, rows, more, used, extra) {
  var lines = [], budget = MAX_PAYLOAD, dropped = more || 0;
  for (var i = 0; i < rows.length; i++) {
    var r = rows[i];
    var f = [cleanField(r.text), cleanField(r.sub), cleanField(r.code),
             cleanField(r.code2), cleanField(r.kind), cleanField(r.sub2),
             cleanField(r.extra)];
    while (f.length > 1 && f[f.length - 1] === '') { f.pop(); }
    var line = f.join('\t');
    if (line.length + 1 > budget) { dropped += rows.length - i; break; }
    budget -= line.length + 1;
    lines.push(line);
  }
  var msg = { 'Seq': seq || 0, 'Rows': lines.join('\n') };
  if (dropped > 0) msg['More'] = dropped;
  if (used) msg['SearchUsed'] = used;
  if (extra) { for (var k in extra) { if (extra.hasOwnProperty(k)) msg[k] = extra[k]; } }
  enqueue(msg);
}

function sendError(seq, text) {
  enqueue({ 'Seq': seq || 0, 'Rows': '', 'ErrorText': text });
}

// ---- HTTP (unchanged) --------------------------------------------------------

function requestJSON(url, headers, cb, timeoutMs) {
  var xhr = new XMLHttpRequest();
  xhr.open('GET', url, true);
  xhr.timeout = timeoutMs || 12000;
  xhr.setRequestHeader('User-Agent', 'UKTrains-Pebble/1.0');
  for (var h in headers) {
    if (headers.hasOwnProperty(h)) xhr.setRequestHeader(h, headers[h]);
  }
  xhr.onload = function () {
    var st = xhr.status;
    if (st >= 200 && st < 300) {
      try { cb(null, JSON.parse(xhr.responseText), st); }
      catch (e) { cb('Bad data', null, st); }
    } else if (st === 401 || st === 403) {
      cb('Bad API key', null, st);
    } else if (st === 404) {
      cb('Unknown station', null, st);
    } else if (st === 429) {
      cb('Rate limited', null, st);
    } else {
      cb('HTTP ' + st, null, st);
    }
  };
  xhr.onerror = function () { cb('Network error', null, 0); };
  xhr.ontimeout = function () { cb('Timeout', null, 0); };
  xhr.send();
}

// ---- Shared helpers (unchanged from UK Rail) ---------------------------------

function nameFor(crs) {
  crs = (crs || '').toUpperCase();
  return STATION_NAME[crs] || crs;
}

function fmtTime(hhmm, use12) {
  if (!/^\d\d:\d\d$/.test(hhmm || '')) return hhmm || '--:--';
  if (!use12) return hhmm;
  var h = parseInt(hhmm.slice(0, 2), 10);
  var ap = h < 12 ? 'am' : 'pm';
  var h12 = h % 12; if (h12 === 0) h12 = 12;
  return h12 + ':' + hhmm.slice(3, 5) + ap;
}

function callingPoints(sv) {
  var scp = sv.subsequentCallingPoints;
  if (!scp) return [];
  var group = Array.isArray(scp) ? scp[0] : scp;
  if (group && group.callingPointList) group = group.callingPointList;
  if (group && group.callingPoint) group = group.callingPoint;
  if (!group) return [];
  return Array.isArray(group) ? group : [group];
}

function locationName(field, wantCrs) {
  if (!field) return '';
  var loc = field;
  if (Array.isArray(loc)) loc = loc[0];
  else if (loc.location) loc = Array.isArray(loc.location) ? loc.location[0] : loc.location;
  if (!loc) return '';
  if (wantCrs) return (loc.crs || '').toUpperCase();
  return loc.locationName || loc.crs || '';
}

function normalizeServices(s) {
  if (!s) return [];
  if (s.service) s = s.service;
  if (!Array.isArray(s)) s = [s];
  return s;
}

function cpTime(cp) {
  var at = cp && cp.at, et = cp && cp.et;
  if (/^\d\d:\d\d$/.test(at || '')) return { t: at, actual: true };
  if (at && at !== 'On time' && !et) return { t: at, actual: true };
  return { t: et || '', actual: false };
}

function lateMinutes(sched, exp) {
  if (!/^\d\d:\d\d$/.test(sched || '') || !/^\d\d:\d\d$/.test(exp || '')) return null;
  var a = parseInt(sched.slice(0, 2), 10) * 60 + parseInt(sched.slice(3, 5), 10);
  var b = parseInt(exp.slice(0, 2), 10) * 60 + parseInt(exp.slice(3, 5), 10);
  var d = b - a;
  if (d < -720) d += 1440;
  if (d > 720) d -= 1440;
  return d;
}

function timeStatus(scheduled, estimate, use12) {
  if (/^\d\d:\d\d$/.test(estimate) && estimate !== scheduled) return 'Exp ' + fmtTime(estimate, use12);
  if (estimate && estimate !== 'On time') return estimate;
  return 'On time';
}

function nowMinutes() {
  try { var n = new Date(); return n.getHours() * 60 + n.getMinutes(); }
  catch (e) { return -1; }
}

// The status marker chars the watch colours by.
var ST_GOOD = 'G', ST_LATE = 'D', ST_BAD = 'C';
function mark(kind, status) {
  if (!kind && !status) return '';
  return (kind || ' ') + (status || '');
}

// ---- Board fetching (unchanged core) ------------------------------------------

var BOARD_MAX_ROWS = 20;
var HISTORY_MINS = 120;
var BOARD_WINDOW_MINS = 120;

function boardPath(from, to, numRows, windowMins, extra) {
  var u = '/GetDepBoardWithDetails/' + encodeURIComponent(from) +
          '?numRows=' + numRows +
          '&timeWindow=' + (windowMins || BOARD_WINDOW_MINS);
  if (to) u += '&filterCrs=' + encodeURIComponent(to) + '&filterType=to';
  if (extra) u += extra;
  return u;
}

// ---- PINNED TRAINS -------------------------------------------------------------
//
// Storage key 'pinnedTrains' (new; never collides with UK Rail's own keys).
// Each entry: { serviceId, from, to, dep, arr, when } where dep/arr are the
// last-known "HH:MM" times and `when` is the Date.now() the service was
// pinned (used only to age out stale pins).

var PINS_KEY = 'pinnedTrains';
var MAX_PINS = 10;
var PIN_MAX_AGE_MS = 14 * 3600 * 1000;   // a train older than this is gone

function loadPins() {
  try { return JSON.parse(localStorage.getItem(PINS_KEY)) || []; }
  catch (e) { return []; }
}
function storePins(list) {
  try { localStorage.setItem(PINS_KEY, JSON.stringify(list)); } catch (e) { /* ignore */ }
}

function savePin(pin) {
  var list = loadPins().filter(function (x) { return x.serviceId !== pin.serviceId; });
  list.unshift(pin);
  storePins(list.slice(0, MAX_PINS));
}

function removePin(serviceId) {
  storePins(loadPins().filter(function (x) { return x.serviceId !== serviceId; }));
}

// Tell the watch a pinned train changed platform. Shared by the pinned-list
// refresh and the departures sweep so the alert fires once per change.
function alertPlatformChange(pin, oldPlatform, newPlatform) {
  enqueue({
    'Seq': 0, 'Rows': '',
    'PinServiceId': pin.serviceId,
    'PinPlatformOld': oldPlatform,
    'PinPlatformNew': newPlatform,
  });
}

// Check every pinned train against a board's services. Any whose live
// platform differs from the pinned one triggers an alert and updates the
// stored value, so the user is told once per change.
function sweepPinsForPlatformChanges(services) {
  var pins = loadPins();
  if (pins.length === 0 || !services || !services.length) return;
  var changed = false;
  pins.forEach(function (p) {
    for (var i = 0; i < services.length; i++) {
      var sv = services[i];
      if (sv.serviceID !== p.serviceId) continue;
      var live = sv.platform ? String(sv.platform) : '';
      if (live && p.depPlatform && live !== p.depPlatform) {
        alertPlatformChange(p, p.depPlatform, live);
        p.depPlatform = live;
        changed = true;
      } else if (live && !p.depPlatform) {
        p.depPlatform = live;   // first sight; nothing to alert about
        changed = true;
      }
      break;
    }
  });
  if (changed) storePins(pins);
}

// Find a service by id on a board response.
function findService(data, serviceId) {
  if (!data) return null;
  var all = normalizeServices(data.trainServices).concat(normalizeServices(data.busServices));
  for (var i = 0; i < all.length; i++) {
    if (all[i].serviceID === serviceId) return all[i];
  }
  return null;
}

// Minutes until an "HH:MM" today, crossing midnight sensibly. -1 if unknown.
function minsUntil(hhmm) {
  if (!/^\d\d:\d\d$/.test(hhmm || '')) return -1;
  var now = nowMinutes();
  if (now < 0) return -1;
  var t = parseInt(hhmm.slice(0, 2), 10) * 60 + parseInt(hhmm.slice(3, 5), 10);
  var d = t - now;
  if (d < -180) d += 1440;
  return d;
}

// The best live "departure at start" and "arrival at end" times for a pin,
// given whatever board data we could fetch for it. Returns
// { depSched, depLive, arrSched, arrLive, status } with HH:MM strings (may
// be '') and status 'G'/'D'/'C'/' '.
function pinTimes(pin, fromSv, toSv) {
  var out = { depSched: pin.dep || '', depLive: '', arrSched: pin.arr || '',
              arrLive: '', status: ' ', platform: '' };

  var sv = fromSv || toSv;
  if (sv) {
    if (sv.std) out.depSched = sv.std;
    if (/^\d\d:\d\d$/.test(sv.etd || '')) out.depLive = sv.etd;
    if (sv.isCancelled || sv.etd === 'Cancelled') out.status = ST_BAD;
    else if (sv.etd && sv.etd !== 'On time') out.status = ST_LATE;
    else if (sv.etd === 'On time' || sv.etd) out.status = ST_GOOD;
    // Live platform. NOTE: LDBWS only ever reports the platform at the
    // station the board is FOR, and calling points carry no platform field,
    // so the arrival platform at the destination is NOT available from the
    // boards we use - alerts cover the departure platform only. (The
    // GetArrivalBoard operation would cover the other end, but the UK Rail
    // proxy does not expose it - 404 as of 2026-12-19.)
    if (sv.platform) out.platform = String(sv.platform);
  }

  // Arrival: from the calling points of whichever board we saw the train on.
  if (sv && pin.to) {
    var cps = callingPoints(sv);
    for (var i = 0; i < cps.length; i++) {
      if ((cps[i].crs || '').toUpperCase() === pin.to.toUpperCase()) {
        var ct = cpTime(cps[i]);
        if (ct.t === 'Cancelled') out.status = ST_BAD;
        if (/^\d\d:\d\d$/.test(ct.t)) {
          if (ct.actual) out.arrLive = ct.t;
          else out.arrLive = ct.t;   // estimated
        }
        if (/^\d\d:\d\d$/.test(cps[i].st || '')) out.arrSched = cps[i].st;
        break;
      }
    }
  }
  return out;
}

// Fetch both ends' boards in parallel (each may fail independently). cb(pin,
// times) where times may be partial.
function refreshPin(pin, cb) {
  var gotFrom = null, gotTo = null, done = 0, failed = 0;

  function finish() {
    if (done < 2) return;
    cb(pin, pinTimes(pin, gotFrom, gotTo), failed === 2);
  }

  // Departure end: origin board, looking for our service id. If it has
  // already departed it will be gone from the origin board; the destination
  // board look-back covers that case.
  fetchBoard(boardPath(pin.from, null, BOARD_MAX_ROWS, BOARD_WINDOW_MINS, ''),
    function (err, data) {
      if (!err) {
        var sv = findService(data, pin.serviceId);
        if (sv) { gotFrom = sv; done++; finish(); return; }
      }
      failed++;
      done++; finish();
    });

  // Arrival end: destination board with a look-back so a train that has
  // left the origin is still findable.
  fetchBoard(boardPath(pin.to, null, BOARD_MAX_ROWS, BOARD_WINDOW_MINS,
                       '&timeOffset=-' + HISTORY_MINS),
    function (err2, data2) {
      if (!err2) {
        var sv2 = findService(data2, pin.serviceId);
        if (sv2 && !gotFrom) gotFrom = sv2;
        else if (sv2 && !gotTo) gotTo = sv2;
        // Calling points on the destination board still give the arrival
        // times for trains that called there.
        done++; finish();
      } else {
        failed++;
        done++; finish();
      }
    });
}

// Build the pinned list message(s). One Rows message for the whole screen
// plus per-pin timing keys attached to the FIRST message only (the watch
// mirrors them into its pin store).
function sendPinned(seq, use12) {
  var pins = loadPins().filter(function (x) {
    return Date.now() - (x.when || 0) < PIN_MAX_AGE_MS;
  });

  if (pins.length === 0) {
    sendRows(seq, [], 0, null);
    return;
  }

  var pending = pins.length;
  var rowsOut = [];       // one head block per pin
  var extra0 = null;      // pin data for the watch to mirror (first pin)
  var anyErr = false;

  function deliver() {
    // Sort rows soonest-departure-first.
    rowsOut.sort(function (a, b) { return (a._mins || 9999) - (b._mins || 9999); });
    rowsOut.forEach(function (r) { delete r._mins; });
    sendRows(seq, rowsOut, 0, null, extra0 || undefined);
  }

  pins.forEach(function (pin, i) {
    refreshPin(pin, function (p, times, bothFailed) {
      if (bothFailed) anyErr = true;

      // Keep the pin's stored times fresh.
      var changed = false;
      if (times.depSched && times.depSched !== p.dep) { p.dep = times.depSched; changed = true; }
      if (times.arrSched && times.arrSched !== p.arr) { p.arr = times.arrSched; changed = true; }

      // Platform-change alert. The platform at pin time is remembered in
      // depPlatform; whenever a board shows a DIFFERENT platform for the
      // same service, tell the watch (PinPlatformOld/PinPlatformNew) and
      // update the remembered value so we alert once per change, not on
      // every sync.
      var oldPlatform = p.depPlatform;
      if (times.platform && times.platform !== p.depPlatform) {
        p.depPlatform = times.platform;
        changed = true;
        if (oldPlatform) {
          // Only alert when there was a platform to change FROM - a pin
          // made before this field existed has none.
          alertPlatformChange(p, oldPlatform, times.platform);
        }
      }

      if (changed) savePin(p);

      var depMin = minsUntil(times.depLive || times.depSched);
      var arrMin = minsUntil(times.arrLive || times.arrSched);

      var status = times.status;
      var depText = fmtTime(times.depSched, use12);
      var subParts = [];
      if (times.depLive && times.depLive !== times.depSched) {
        subParts.push('Dep ' + fmtTime(times.depLive, use12));
      }
      if (times.arrLive) subParts.push('Arr ' + fmtTime(times.arrLive, use12));
      var sub = subParts.length ? subParts.join('  ')
              : status === ST_BAD ? 'Cancelled'
              : status === ST_LATE ? 'Delayed' : 'On time';
      if (times.platform) sub += '  Pl.' + times.platform;

      rowsOut.push({
        text: depText + ' > ' + fmtTime(times.arrSched, use12),
        sub: sub,
        code: p.serviceId,                       // watch unpins by this
        code2: p.from + ' > ' + p.to + (p.from !== nameFor(p.from) ? ' (' + nameFor(p.from) + ')' : ''),
        kind: mark('K', status === ' ' ? '' : status),
        _mins: depMin,
      });

      // Timing keys ride on the first pin's message so the watch can arm
      // reminders; the watch only acts on PinServiceId when present.
      if (i === 0) {
        extra0 = {
          'PinServiceId': p.serviceId,
          'PinDepTime': times.depLive || times.depSched || '',
          'PinArrTime': times.arrLive || times.arrSched || '',
          'PinDepMin': depMin,
          'PinArrMin': arrMin,
        };
      }

      if (--pending === 0) deliver();
    });
  });
}

// Pin the service at `index` of the last list the watch was shown.
var lastServices = [];
var lastFrom = '', lastTo = '';

function addPinFromList(seq, index, use12) {
  var sv = lastServices[index];
  if (!sv || !sv.serviceID) { sendError(seq, 'Open Departures first'); return; }
  if (loadPins().length >= MAX_PINS) { sendError(seq, 'Pin limit reached (10)'); return; }

  var pin = {
    serviceId: sv.serviceID,
    from: lastFrom,
    to: lastTo,
    dep: sv.std || '',
    arr: '',
    depPlatform: sv.platform ? String(sv.platform) : '',  // for change alerts
    when: Date.now(),
  };

  // Arrival time from the calling points we already have.
  var cps = callingPoints(sv);
  for (var i = 0; i < cps.length; i++) {
    if ((cps[i].crs || '').toUpperCase() === lastTo.toUpperCase()) {
      var ct = cpTime(cps[i]);
      if (/^\d\d:\d\d$/.test(ct.t)) pin.arr = ct.t;
      else if (/^\d\d:\d\d$/.test(cps[i].st || '')) pin.arr = cps[i].st;
      break;
    }
  }

  savePin(pin);
  // Send the pin back to the watch so it can store + schedule immediately,
  // then the refreshed pinned list.
  enqueue({
    'Seq': seq || 0, 'Rows': '',
    'PinServiceId': pin.serviceId,
    'PinDepTime': pin.dep,
    'PinArrTime': pin.arr,
    'PinDepMin': minsUntil(pin.dep),
    'PinArrMin': minsUntil(pin.arr),
  });
  sendPinned((seq || 0) + 1, use12);
}

// Track one pinned service: detail-style rows from whichever board still
// carries it, with the pin timing keys so the watch re-arms reminders.
function trackPin(seq, index, use12) {
  var pins = loadPins();
  var pin = pins[Math.min(Math.max(0, index), pins.length - 1)];
  if (!pin) { sendError(seq, 'No pins'); return; }

  refreshPin(pin, function (p, times, bothFailed) {
    var rows = [];
    var depMin = minsUntil(times.depLive || times.depSched);
    var arrMin = minsUntil(times.arrLive || times.arrSched);

    rows.push({
      text: fmtTime(times.depSched, use12),
      sub: times.status === ST_BAD ? 'Cancelled'
         : times.depLive ? 'Departs ' + fmtTime(times.depLive, use12)
         : depMin >= 0 ? 'In ' + depMin + ' min' : 'Track ended',
      code: p.serviceId,
      code2: p.from + ' > ' + p.to,
      kind: mark('K', times.status === ' ' ? '' : times.status),
      sub2: times.arrLive ? 'Arrives ' + fmtTime(times.arrLive, use12)
          : times.arrSched ? 'Arr ' + fmtTime(times.arrSched, use12) : '',
    });

    if (bothFailed) {
      rows.push({ text: 'Cannot reach live data', kind: 'W' });
    }
    if (depMin >= 0 && arrMin >= 0) {
      rows.push({
        text: 'Departs in ' + depMin + ' min',
        sub: 'Due at destination in ' + arrMin + ' min',
        kind: 'W',
      });
    }

    sendRows(seq, rows, 0, null, {
      'PinServiceId': p.serviceId,
      'PinDepTime': times.depLive || times.depSched || '',
      'PinArrTime': times.arrLive || times.arrSched || '',
      'PinDepMin': depMin,
      'PinArrMin': arrMin,
    });
  });
}

// ---- Departures (simplified from UK Rail: single CRS pair, no groups) --------

// ---- Train length (carriages) -----------------------------------------------
//
// LDBWS carries the consist length on every service as `length` (verified
// against the live gateway 2026-12-19: EM services report 5 or 10, a local
// 2-car service reports 2). Two caveats, both seen in live data:
//   - CrossCountry services report length: 0, meaning "not supplied"
//   - the figure is the SCHEDULED formation; detachFront/isReverseFormation
//     flag same-day changes Darwin knows about
// Returns "" when no length is known, so callers can omit the field entirely.
function lengthLabel(sv) {
  var n = sv && sv.length;
  if (typeof n !== 'number' || !(n > 0)) return '';
  return n + (n === 1 ? ' car' : ' cars');
}

// Formation quirks worth surfacing next to the length.
function formationNote(sv) {
  if (!sv) return '';
  if (sv.detachFront) return 'part runs from ' +
      (locationName(sv.origin) || 'origin');
  if (sv.isReverseFormation) return 'reversed formation';
  return '';
}

// Does this service reach `toCrs`? Checks the destination and the calling
// points that came with the board. Used as a client-side fallback when the
// gateway's filterCrs comes back empty (it does this sometimes - the original
// UK Rail app hit the same thing and worked around it the same way).
function reaches(sv, toCrs) {
  if (!toCrs) return true;
  toCrs = toCrs.toUpperCase();
  if ((locationName(sv.destination, true) || '') === toCrs) return true;
  var cps = callingPoints(sv);
  for (var i = 0; i < cps.length; i++) {
    if ((cps[i].crs || '').toUpperCase() === toCrs) return true;
  }
  return false;
}

function getDepartures(seq, from, to, use12, want) {
  if (!from) { sendError(seq, 'Set a start station'); return; }
  var n = Math.min(want > 0 ? want : BOARD_MAX_ROWS, BOARD_MAX_ROWS);

  fetchBoard(boardPath(from, to || null, n), function (err, data) {
    if (err) { sendError(seq, err); return; }
    var trains = normalizeServices(data.trainServices);
    var buses = normalizeServices(data.busServices);
    buses.forEach(function (s) { s.__bus = true; });

    var services = trains.concat(buses);

    // If the gateway honoured filterCrs there is nothing to do. If it did
    // not (empty board despite trains running), re-fetch the unfiltered
    // board and filter here on destination + calling points.
    lastFrom = (from || '').toUpperCase();
    if (to && services.length === 0) {
      fetchBoard(boardPath(from, null, BOARD_MAX_ROWS), function (err2, data2) {
        if (err2 || !data2) { sendError(seq, 'No trains in next 2 hrs'); return; }
        var all = normalizeServices(data2.trainServices)
            .concat(normalizeServices(data2.busServices));
        all.forEach(function (s) { s.__bus = false; });
        var hit = all.filter(function (sv) { return reaches(sv, to); });
        deliver(seq, hit, to, use12, n);
      });
      return;
    }
    deliver(seq, services, to, use12, n);
  });
}

function deliver(seq, services, to, use12, n) {
    lastServices = services;
    lastTo = (to || '').toUpperCase();

    // Platform-change sweep: any pinned train appearing on this board gets
    // its platform checked against the pinned value. Free - the data is
    // already in hand - and it means the alert fires the moment the user
    // opens a board, not only when the Pinned screen is opened.
    sweepPinsForPlatformChanges(services);

    var now = nowMinutes();
    function sortKey(sv) {
      var hhmm = sv.std || '';
      if (!/^\d\d:\d\d$/.test(hhmm)) return 100000;
      var t = parseInt(hhmm.slice(0, 2), 10) * 60 + parseInt(hhmm.slice(3, 5), 10);
      var d = t - now;
      if (d < -180) d += 1440;
      return d;
    }
    services = services.sort(function (a, b) {
      return sortKey(a) - sortKey(b);
    }).slice(0, n);

    if (services.length === 0) { sendError(seq, 'No trains in next 2 hrs'); return; }

    sendRows(seq, services.map(function (sv) {
      var std = sv.std || '--:--';
      var dest = locationName(sv.destination) || lastTo;
      var st = timeStatus(std, sv.etd || '', use12);
      if (sv.isCancelled || sv.etd === 'Cancelled') st = 'Cancelled';
      var mins = lateMinutes(std, sv.etd || '');
      var status = st === 'Cancelled' ? ST_BAD
                 : (mins !== null && mins > 0) ? ST_LATE
                 : st === 'On time' ? ST_GOOD : ' ';
      // Carriage count rides in `extra`, drawn small beside the destination:
      // "13:18  Nottingham  |  Pl.2  5 cars".
      var len = sv.__bus ? '' : lengthLabel(sv);
      var note = sv.__bus ? '' : formationNote(sv);
      return {
        text: fmtTime(std, use12),
        code2: dest,
        sub: sv.__bus ? 'Replacement bus' : st,
        code: sv.platform ? String(sv.platform) : '',
        kind: mark('', status === ' ' ? '' : status),
        extra: len ? (len + (note ? ' - ' + note : '')) : '',
      };
    }), 0, null);
}

// Detail for a row of the last departures list (both ends of the journey).
function getDetail(seq, index, use12) {
  var sv = lastServices[index];
  if (!sv) { sendError(seq, 'Open Departures first'); return; }

  var rows = [];
  var std = sv.std || '';
  var mins = lateMinutes(std, sv.etd || '');
  var cancelled = sv.isCancelled || sv.etd === 'Cancelled';
  var status = cancelled ? ST_BAD
             : (mins !== null && mins > 0) ? ST_LATE
             : (sv.etd && sv.etd !== 'On time') ? ST_LATE : ST_GOOD;

  // Head block: departure end. The carriage count goes on its own line so
  // it never competes with the running status for space:
  //   13:18                    <- big
  //   Exp 13:25 | Pl.2         <- status + platform
  //   Sheffield - 5 cars       <- destination + formation
  var depStatus = cancelled ? 'Cancelled'
       : mins !== null && mins > 0 ? 'Exp ' + fmtTime(sv.etd, use12)
       : sv.etd && sv.etd !== 'On time' ? sv.etd : 'On time';
  var len = lengthLabel(sv);
  var note = formationNote(sv);
  rows.push({
    text: fmtTime(std, use12),
    sub: depStatus + (sv.platform ? ' | Pl.' + sv.platform : ''),
    code: '',
    code2: (locationName(sv.destination) || lastTo) +
           (len ? ' - ' + len : '') + (note ? ' (' + note + ')' : ''),
    kind: mark('K', status === ' ' ? '' : status),
  });

  // Arrival end, from the calling points that came with the board.
  var cp = null;
  var cps = callingPoints(sv);
  for (var i = 0; i < cps.length; i++) {
    if ((cps[i].crs || '').toUpperCase() === lastTo.toUpperCase()) { cp = cps[i]; break; }
  }
  if (cp) {
    var ct = cpTime(cp);
    var am = lateMinutes(cp.st || '', ct.t);
    rows.push({
      text: 'Arrive ' + (ct.t === 'Cancelled' ? 'Cancelled' : fmtTime(ct.t, use12)),
      sub: ct.t === 'Cancelled' ? 'Cancelled'
         : am !== null && am > 0 ? am + ' mins late' : 'On time',
      kind: mark('', ct.t === 'Cancelled' ? ST_BAD
              : (am !== null && am > 0) ? ST_LATE : ST_GOOD),
    });
  }

  // Pin hint.
  rows.push({ text: 'Long-press UP to pin this train', kind: 'W' });

  // Calling points after the departure.
  var shown = 0;
  for (var j = 0; j < cps.length && shown < 20; j++) {
    var c = cps[j];
    var cct = cpTime(c);
    var cm = lateMinutes(c.st || '', cct.t);
    rows.push({
      text: fmtTime(c.st || '', use12) + '  ' + (c.locationName || c.crs || ''),
      sub: cct.t && !/^\d\d:\d\d$/.test(cct.t) ? cct.t
         : cm !== null && cm > 0 ? 'Exp ' + fmtTime(cct.t, use12) + ' (' + cm + ' late)'
         : cct.t ? 'On time' : '',
      kind: mark('', cm !== null && cm > 0 ? ST_LATE : ''),
    });
    shown++;
  }

  sendRows(seq, rows, Math.max(0, rows.length - 24), null);
}

// ---- Station resolve -----------------------------------------------------------

function resolveStation(code) {
  code = (code || '').toUpperCase();
  enqueue({ 'ResolvedCode': code, 'ResolvedName': STATION_NAME[code] || '' });
}

// ---- Dispatch -------------------------------------------------------------------

Pebble.addEventListener('appmessage', function (e) {
  var p = e.payload || {};
  var seq = p.ArgSeq || 0;
  switch (p.Command) {
    case 'list_pins':        sendPinned(seq, p.Clock12); break;
    case 'departures':       getDepartures(seq, p.ArgFrom, p.ArgTo, p.Clock12, p.ArgIndex >= 0 ? p.ArgIndex : 0); break;
    case 'departure_detail': getDetail(seq, p.ArgIndex, p.Clock12); break;
    case 'pin_add':          addPinFromList(seq, p.ArgIndex, p.Clock12); break;
    case 'pin_remove': {
      // Prefer the service id the watch mirrored (r->code of the selected
      // row); fall back to the cached list position.
      var sv = lastServices[p.ArgIndex];
      var sid = sv && sv.serviceID;
      if (!sid && p.ArgFrom && p.ArgFrom.length > 8) sid = p.ArgFrom;
      if (sid) removePin(sid);
      sendPinned(seq + 1, p.Clock12);
      break;
    }
    case 'track_pin':        trackPin(seq, p.ArgIndex, p.Clock12); break;
    case 'station_search':   resolveStation(p.ArgFrom); break;
  }
});

Pebble.addEventListener('ready', function () {
  console.log('UK Rail Pinned JS ready');
});
