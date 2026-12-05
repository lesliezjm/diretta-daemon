# IPC Protocol Reference

JSON over Unix domain socket. Line-delimited messages (one JSON object per line, ending with `\n`).

## Connection Model

- **Multiple connections** can connect simultaneously
- **All connections** can send: `discover_targets`, `status`, `diagnostic_counters`, `config_schema`, `config_status`, `device_settings`, `acquire_control`, `release_control`
- **Only one connection** at a time holds control (can send play/set_uri/queue_next/clear_next/play_now/pause/stop/seek/select_target/diagnostic_start/diagnostic_stop)
- **All connections** receive push notifications (state change, track change, position)

## Socket Path

Default: `/tmp/diretta-renderer.sock` (configurable via `--socket-path`)

## Commands

All commands use the same request format. Responses vary.

---

### `discover_targets`

Discover available Diretta Targets on the network.

**Request:**
```json
{"cmd":"discover_targets"}
```

**Response:**
```json
{
  "ok": true,
  "targets": [
    {
      "index": 1,
      "name": "GentooPlayer",
      "output": "I2S",
      "portIn": 50001,
      "portOut": 50002,
      "multiport": false,
      "config": "http://192.168.1.100:8080",
      "version": 148,
      "productId": "0x93"
    },
    {
      "index": 2,
      "name": "MemoryPlay",
      "output": "USB",
      "portIn": 50001,
      "portOut": 50002,
      "multiport": true,
      "config": "",
      "version": 147,
      "productId": "0x10"
    }
  ],
  "count": 2
}
```

No targets found:
```json
{"ok":true,"targets":[],"count":0}
```

---

### `status`

Query current playback state. Available to all connections.

**Request:**
```json
{"cmd":"status"}
```

**Response:**
```json
{
  "ok": true,
  "status": {
    "transport": "playing",
    "path": "/nas/music/song.flac",
    "position": 42.5,
    "duration": 240.0,
    "sampleRate": 96000,
    "bitDepth": 24,
    "channels": 2,
    "format": "PCM",
    "dsdRate": 0,
    "bufferLevel": 0.73,
    "trackNumber": 1,
    "sinkOnline": true,
    "sinkBitDepth": 24
  }
}
```

Transport states: `playing`, `paused`, `stopped`

`sinkOnline` reports the SDK connection to the physical target, while
`sinkBitDepth` reports the negotiated output depth (zero while offline).

`status` also includes `configSchemaVersion: 1`. The complete requested/effective
configuration is intentionally not embedded in this high-frequency response;
use `config_status` when it is needed.

---

With `memoryPlaybackVersion: 1`, `set_uri`, `play_now`, and an explicit `play`
can carry `"memoryPlayback":{"enabled":true,"loadingBufferMaxSize":2048}`.
The capacity is a multiple of 256 MiB with a minimum of 256 MiB. A buffered
start acknowledges `generation` after accepting the request. `queue_next`
also acknowledges a generation during a buffered session. Use `status` to
follow `buffering`, `playing`, `paused`, and `stopped`. Buffered snapshots
include `generation`, `memoryCacheBytes`, `memoryCachePeakBytes`, and optional
`error` or `endReason:"eof"`. Buffered state events include the generation
and path. Legacy requests keep the direct path unless a buffered URI was
already selected by the same controller.

### `diagnostic_counters`

Read-only diagnostic counters. This command is available to every connection
and does not require the control role.

**Request:**
```json
{"cmd":"diagnostic_counters"}
```

**Response schema:**
```json
{"ok":true,"diagnostic_counters":{"schemaVersion":1,"sequence":0,"streamCallbacks":0,"pushes":0,"underruns":0,"rebufferEntries":0,"reconnects":0,"sdkErrors":0,"bytesSent":0,"maxCallbackUs":0,"p50CallbackUs":0,"p95CallbackUs":0,"p99CallbackUs":0,"latencyUs":0,"bufferLevelPermille":0,"online":false}}
```

`sequence`, the counters, percentile values, and `latencyUs` are unsigned
64-bit values. `bufferLevelPermille` is an unsigned 32-bit value in the range
0 through 1000, and `online` is a boolean. `schemaVersion` is the protocol
major version and is currently `1`.

The server calls its configured diagnostic-counters provider for each read and
serializes the supplied snapshot without resetting or otherwise mutating it.
The IPC read itself does not advance `sequence`; freshness and sequence
semantics belong to the provider. If no provider is configured, the server
returns `{"ok":false,"error":"diagnostic_counters not available"}`.

The renderer installs this provider while holding its renderer mutex. If the
persistent `DirettaSync` object does not exist, the provider returns the zero,
offline snapshot. If the object exists but is disabled or closed, its
daemon-lifetime counters remain visible; the composed runtime fields are
`online:false`, `latencyUs:0`, and `bufferLevelPermille:0`, without querying
SDK runtime state. Reads therefore never reset counters and do not advance
`sequence`.

`reconnects` increments once, after `reconnectSelectedTarget()` completes
successfully. Its already-online fast path and failed rediscovery, SDK-open, or
other reconnect paths do not increment it.

`sdkErrors` counts concrete failed SDK operations, once per failed invocation:
each SDK open/reopen attempt that returns false or throws; unexpected sink
configuration exceptions; each `setSink()` invocation that returns false or
throws; transfer-profile SDK rejection or exception; failed
`connectPrepare()`, `connect()`, or `connectWait()` invocations; and the
single `waitForOnline()` timeout for an open attempt. Retries are separate SDK
invocations, so each failed attempt is counted once and no enclosing failure
return adds a duplicate. Local validation and expected unsupported-input
results—including invalid PCM depth, unsupported forced PCM mode, and no
supported PCM/DSD format—are not counted.

---

### `diagnostic_start` / `diagnostic_stop`

These control-only commands run synthetic silence through the normal SDK open,
format negotiation, ring-buffer and send path. Normal playback must already be
stopped and a Target selected.

```json
{"cmd":"diagnostic_start","format":"pcm","sample_rate":192000,"bit_depth":24,"channels":2}
```

PCM accepts 16, 24, or 32-bit input. DSD uses `format:"dsd"`,
`bit_depth:1`, and the established `0x69` source-silence byte. Unsupported
Target formats fail closed. While a session is active, normal playback
commands return `maintenance_active`.

```json
{"cmd":"diagnostic_stop"}
```

Stop is idempotent, drains the diagnostic producer, and releases the active
stream without changing the persistent daemon configuration.

---

### `config_schema`

Read-only configuration schema. It is available before a target is selected and
does not require the control role.

**Request:**
```json
{"cmd":"config_schema"}
```

**Response (shape):**
```json
{"ok":true,"config_schema":{
  "schemaVersion":1,
  "daemonVersion":"3.0.4",
  "sdk":{"package":"149_8","release":149},
  "parameters":{
    "THREAD_MODE":{"type":"integer","units":"bitmask","range":{"min":0,"max":65535},"restartRequired":true,"description":"SDK Sync thread mode bitmask"},
    "CYCLE_TIME":{"type":"integer_or_auto","units":"microseconds","range":{"min":333,"max":100000},"values":["auto"],"restartRequired":true,"description":"Target cycle time; omission or auto keeps daemon format policy"},
    "CYCLE_MIN_TIME":{"type":"integer","units":"microseconds","range":{"min":0,"max":100000},"restartRequired":true,"description":"Minimum cycle time used by random transfer mode"},
    "MTU":{"type":"integer_or_auto","units":"bytes","range":{"min":0,"max":65535},"values":["auto"],"restartRequired":true,"description":"Sink MTU; zero selects measurement/fallback"},
    "TRANSFER_MODE":{"type":"enum","units":"mode","values":["auto","fix","var","varmax","fixauto","varauto","random"],"aliases":["FLEX_CYCLE"],"restartRequired":true,"description":"Canonical SDK-native transfer profile"},
    "PCM_OUTPUT_MODE":{"type":"enum","units":"mode","values":["auto","force16","force24","force32","prefer32"],"restartRequired":true,"description":"PCM sink bit-depth selection and conversion policy"},
    "TARGET_PROFILE_LIMIT":{"type":"integer","units":"microseconds","range":{"min":0,"max":1000000},"aliases":["TARGET_PROFILE_LIMIT_TIME"],"restartRequired":true,"description":"Target ProfileMaker minimum cycle limit"},
    "INFO_CYCLE":{"type":"integer","units":"microseconds","range":{"min":1000,"max":10000000},"restartRequired":true,"description":"SDK information packet cycle"},
    "MS_MODE_REQUEST":{"type":"enum","units":"mode","values":["auto","none","ms1","ms2","ms3"],"restartRequired":true,"description":"SDK multi-stream request; effective value is read-only"}
  }
}}
```

The actual response also describes `TRANSFER_FRAGMENTS`, `CPU_AUDIO`,
`CPU_OTHER`, `CPU_OTHER_RANGE`, and `RENDERER_NAME`. `MS_MODE_REQUEST` is the
canonical configuration key; `--ms-mode` is only the CLI spelling.

---

### `config_status`

Read-only requested/effective configuration and cached SDK runtime state. The
IPC thread reads a mutex-protected snapshot; it never invokes the SDK.

**Request:**
```json
{"cmd":"config_status"}
```

**Offline response (fixture):**
```json
{"ok":true,"config_status":{"schemaVersion":1,"daemonVersion":"3.0.4","sdk":{"package":"149_8","release":149},"parameters":{"MS_MODE_REQUEST":{"requested":"auto","effective":"unavailable","source":"daemon_default","state":"unavailable","reason":"not connected"},"MS_MODE_EFFECTIVE":{"requested":"read_only","effective":"unavailable","source":"sdk_target","state":"unavailable","reason":"not connected"}},"runtime":{"online":false,"cycleTimeUs":0,"cycleMinTimeUs":0,"cycleSizeBytes":0,"cyclePackets":0,"transferMode":"unavailable","msModeEffective":"unavailable","latencyUs":0}}}
```

**Online response (fixture excerpt):**
```json
{"ok":true,"config_status":{"schemaVersion":1,"sdk":{"package":"149_8","release":149},"parameters":{"THREAD_MODE":{"requested":"272","effective":"272","source":"override","state":"effective","reason":"SDK currentWorkMode()"},"MS_MODE_REQUEST":{"requested":"auto","effective":"none","source":"override","state":"adjusted","reason":"SDK is_MSmode() while online"}},"runtime":{"online":true,"cycleTimeUs":10000,"cycleMinTimeUs":333,"cycleSizeBytes":8192,"cyclePackets":6,"transferMode":"varmax","msModeEffective":"none","latencyUs":12500}}}
```

Clients must ignore unknown fields. A major protocol change increments
`schemaVersion`; clients must reject or explicitly negotiate a schema major
version they do not understand.

---

### `device_settings`

Read the SDK149.8 Target or Sink setting capabilities. This is an explicit
device read: it does not read or write `diretta.conf`, and it does not require
the control role.

**Target request:**
```json
{"cmd":"device_settings","scope":"target","defaults":false}
```

**Sink request:**
```json
{"cmd":"device_settings","scope":"sink","defaults":false}
```

The response is capability-driven. `stringValue` is the exact SDK
`TargetSettingInfo::Str` payload. It is the current string value only when
`stringValueIsCurrent` is `true` (`TYPE_STRING`); for all other known and
future types it is opaque SDK text and is never treated as a description or
editable value. There is no fabricated firmware description field.

```json
{"ok":true,"device_settings":{
  "schemaVersion":1,
  "scope":"target",
  "target":{"name":"Target A","output":"USB","address":"10.0.0.20","productId":42},
  "baselineHash":"<64 lowercase hex characters>",
  "settings":[
    {"index":0,"type":"STRING","sdkType":1,"label":"Device name",
     "stringValue":"Target A","stringValueIsCurrent":true,"options":[],
     "value":0,"minimum":0,"maximum":64,"defaultValue":0,
     "stringBoundsMeaningful":true,"writable":true,"combinedWritable":false},
    {"index":1,"type":"FIX","sdkType":5,"label":"Firmware mode",
     "stringValue":"fixed by firmware","stringValueIsCurrent":false,"options":[],
     "value":1,"minimum":0,"maximum":1,"defaultValue":1,
     "stringBoundsMeaningful":false,"writable":false,"combinedWritable":false}
  ]
}}
```

`TYPE_VALUE`, `TYPE_BOOL`, `TYPE_SELECT`, and `TYPE_BITS` expose numeric
`value`/range data; `TYPE_SELECT` also exposes ordered `options`. `TYPE_FIX`,
`TYPE_NONE`, and unknown/future SDK types are read-only. SDK149.8 does not
document which type uses the combined `(string,uint16_t)` setter, so the
daemon advertises `combinedWritable:false` and rejects combined changes.
For `TYPE_STRING`, meaningful non-zero SDK `Min`/`Max` values are interpreted
as valid UTF-8 byte-length bounds; all string changes also have a 4096-byte
daemon cap. A `TYPE_SELECT` descriptor without target-provided options is
read-only and cannot be applied.
Requests are capped at 64 KiB.

The baseline hash is bound to the selected target's stable SDK address and
product ID, as well as scope, index, raw SDK type, typed values, bounds,
defaults, and select options. Labels and non-current `Str` text are excluded
so localization cannot change a baseline. A baseline read for Target A
therefore cannot be reused after switching to Target B, even when their
setting descriptors are identical.

---

### `apply_device_settings`

Apply explicit device changes. This is control-only and is accepted only while
transport is `stopped`; the daemon rechecks that state while holding the
renderer lock. The request carries the baseline hash returned by a normal
`device_settings` read (`defaults:false`).

**Request:**
```json
{"cmd":"apply_device_settings","scope":"target",
 "baseline_hash":"<hash from the selected target read>",
 "changes":[{"index":0,"stringValue":"New name"},{"index":2,"value":1}]}
```

The daemon transaction order is strict:

1. read a fresh non-default baseline and compare the target-bound hash;
2. validate every change, including type, bounds, options, string size, and
   read-only capabilities, before invoking any setter;
3. stage every setter;
4. call the scope-specific `Finale(..., true)` exactly once;
5. read back and verify every changed string/numeric payload;
6. on any stage, finalize, or readback failure, abort the partial transaction,
   stage the captured baseline, finalize the rollback once, and read back the
   restored baseline.

Success returns `rollback_attempted:false` and `rollback_ok:true` (`true`
means no rollback was needed and the transaction is safe). Failure returns the
apply `errorCode` plus independent rollback status:

```json
{"ok":false,"scope":"target","target":{"name":"Target A","output":"USB","address":"10.0.0.20","productId":42},
 "baselineHash":"<hash>","rollback_ok":false,"rollback_attempted":true,
 "errorCode":"readback_mismatch","error":"device readback did not match setting 2"}
```

Common structured errors include `target_unavailable`, `playback_active`,
`stale_baseline`, `invalid_request`, `invalid_value`, `invalid_select`,
`invalid_string`, `unsupported_setting`, `combined_unsupported`,
`device_settings_unavailable`, and `invalid_schema`. A rollback failure is
never folded into the apply error: clients must treat `rollback_ok:false` as
high severity and reload device settings before taking further action.

---

### `acquire_control`

Request control of playback. Only one connection can hold control at a time.

**Request:**
```json
{"cmd":"acquire_control"}
```

**Response (success):**
```json
{"ok":true}
```

**Response (already held):**
```json
{"ok":false,"error":"control already held by another connection"}
```

---

### `release_control`

Release control of playback. Other connections can then acquire it.

**Request:**
```json
{"cmd":"release_control"}
```

**Response:**
```json
{"ok":true}
```

---

### `play`

Start playback. Requires control.

**Start a new track:**
```json
{"cmd":"play","path":"/nas/music/song.flac"}
```

When already playing, `play` with a different `path` queues the path as the next
track for gapless/preloaded playback. Use `play_now` for an immediate replacement.

**Resume from pause (no path):**
```json
{"cmd":"play"}
```

**Response:**
```json
{"ok":true}
```

---

### `set_uri`

Set the current track without starting playback. Requires control.

If playback is active, this first stops the current track using the same
transition path as the original UPnP `SetAVTransportURI` handler.

**Request:**
```json
{"cmd":"set_uri","path":"/nas/music/song.flac"}
```

**Response:**
```json
{"ok":true}
```

---

### `queue_next`

Queue the next track for gapless/preloaded transition. Requires control.

**Request:**
```json
{"cmd":"queue_next","path":"/nas/music/next.flac"}
```

**Response:**
```json
{"ok":true}
```

---

### `clear_next`

Cancel any pending or already-preloaded next track. Requires control. Queue
owners should send this when the current queue item no longer has a successor.

**Request:**
```json
{"cmd":"clear_next"}
```

**Response:**
```json
{"ok":true}
```

---

### `play_now`

Immediately replace current playback with a new track. Requires control.

This is the explicit stop/reopen path. Use it for user-initiated skip/replace,
not for normal sequential playlist preloading.

**Request:**
```json
{"cmd":"play_now","path":"/nas/music/song.flac"}
```

**Response:**
```json
{"ok":true}
```

The success response is sent only after the target is online and the output
callback is ready. If the target rebooted, the daemon first drops the stale SDK
session, rediscovers the selected target, and reconnects. A failed reconnect is
reported synchronously:

```json
{"ok":false,"error":"play_now failed: target offline or output unavailable"}
```

---

### `pause`

Pause playback. Requires control.

**Request:**
```json
{"cmd":"pause"}
```

**Response:**
```json
{"ok":true}
```

---

### `stop`

Stop playback. Requires control.

**Request:**
```json
{"cmd":"stop"}
```

**Response:**
```json
{"ok":true}
```

---

### `seek`

Seek to a position in seconds. Requires control.

**Request:**
```json
{"cmd":"seek","position":120.5}
```

**Response:**
```json
{"ok":true}
```

The response confirms that the seek was accepted. Once the audio thread applies
it, the daemon emits:

```json
{"event":"seek_complete","position":120.5,"ok":true}
```

---

### `select_target`

Connect to a specific Diretta Target. Requires control.

Disconnects from the current target (if any), scans the network, and connects to the selected target with warmup.

**Request:**
```json
{"cmd":"select_target","target":"1"}
```

`target` is 1-based (1 = first discovered, 2 = second, etc.)

**Response:**
```json
{"ok":true}
```

If target is not found (e.g., target went offline):
```json
{"ok":false,"error":"Failed to enable target #1"}
```

---

### `shutdown`

Shutdown the daemon. Requires control.

**Request:**
```json
{"cmd":"shutdown"}
```

**Response:**
```json
{"ok":true}
```

The daemon then exits.

---

## Push Notifications

These are sent automatically by the daemon to **all connected clients** (no request needed).

### `state_change`

```json
{"event":"state_change","transport":"playing"}
{"event":"state_change","transport":"paused"}
{"event":"state_change","transport":"stopped"}
```

### `track_change`

```json
{"event":"track_change","path":"/nas/music/new.flac","sampleRate":44100,"bitDepth":16,"channels":2,"format":"PCM","duration":200.0}
```

### `position`

Pushed every 1 second while playing.

```json
{"event":"position","position":42.5,"duration":240.0}
```

---

## Error Responses

```json
{"ok":false,"error":"not a control connection (send acquire_control first)"}
{"ok":false,"error":"missing 'cmd' field"}
{"ok":false,"error":"missing 'target' field (1-based index)"}
{"ok":false,"error":"unknown command: foobar"}
```

## Interaction Example

Start the daemon without a startup target. The client discovers and selects the
runtime target through IPC, sets the current URI, then starts playback.

```
Client → {"cmd":"discover_targets"}
Server ← {"ok":true,"targets":[...],"count":2}

Client → {"cmd":"acquire_control"}
Server ← {"ok":true}

Client → {"cmd":"select_target","target":"1"}
Server ← {"ok":true}

Client → {"cmd":"set_uri","path":"/nas/song.flac"}
Server ← {"ok":true}

Client → {"cmd":"play"}
Server ← {"ok":true}

Server ← {"event":"state_change","transport":"playing"}
Server ← {"event":"track_change","path":"/nas/song.flac","sampleRate":96000,...}
Server ← {"event":"position","position":1.0,"duration":180.0}
Server ← {"event":"position","position":2.0,"duration":180.0}
...
Client → {"cmd":"queue_next","path":"/nas/next.flac"}
Server ← {"ok":true}
Server ← {"event":"track_change","path":"/nas/next.flac","sampleRate":96000,...}
Server ← {"event":"state_change","transport":"stopped"}
```

## Shell Smoke Test

When testing manually with `socat`, keep the connection open briefly after
sending each request. Discovery, target selection, and open/play can take longer
than the time it takes for `printf` to close stdin.

```bash
(printf '%s\n' '{"cmd":"discover_targets"}'; sleep 2) \
| sudo socat -T 5 - UNIX-CONNECT:/tmp/diretta-renderer.sock

(printf '%s\n%s\n' \
  '{"cmd":"acquire_control"}' \
  '{"cmd":"select_target","target":"1"}'; sleep 3) \
| sudo socat -T 12 - UNIX-CONNECT:/tmp/diretta-renderer.sock

(printf '%s\n%s\n' \
  '{"cmd":"acquire_control"}' \
  '{"cmd":"set_uri","path":"/path/to/test.wav"}'; sleep 2) \
| sudo socat -T 8 - UNIX-CONNECT:/tmp/diretta-renderer.sock

(printf '%s\n%s\n' \
  '{"cmd":"acquire_control"}' \
  '{"cmd":"play"}'; sleep 5) \
| sudo socat -T 10 - UNIX-CONNECT:/tmp/diretta-renderer.sock
```
