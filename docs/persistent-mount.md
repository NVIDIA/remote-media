# Design: Persistent Virtual-Media Mounts

|                     |                                                                                                                    |
| ------------------- | ------------------------------------------------------------------------------------------------------------------ |
| **Component** | `remote-media` (`xyz.openbmc_project.VirtualMedia`)                                                            |
| **Status**    | Implemented                                                                                                        |
| **Scope**     | Legacy-mode mounts only                                                                                            |
| **Source**    | `src/persistence.hpp`, `src/configuration.hpp`, `src/state_machine.hpp`, `src/main.cpp`, `xyz.openbmc_project.VirtualMedia.service` |

## 1. Motivation

A virtual-media mount in `remote-media` is ephemeral: it exists only for the
lifetime of the service process. When the BMC reboots (firmware update, power
cycle, watchdog, crash-restart) every active mount is lost and an operator or
higher-level orchestrator must re-issue the `Mount` call.

For platform-image use cases (e.g. a BMC that boots or repairs the host from a
CD/USB image it hosts itself), that mount needs to survive a reboot with **no
external actor** re-establishing it. This design adds opt-in, reboot-durable
mounts that the service restores automatically at start-up.

## 2. Goals and non-goals

### Goals

- **G1** — Survive BMC reboot: a designated mount is automatically re-created at
  service start without any external `Mount` call.
- **G2** — Persist eligible `file://` and `https://` mounts only when the
  slot's `EjectPolicy` is `"Persistent"`. Everything else stays ephemeral.
- **G3** — Never store secrets on disk.
- **G4** — Robust to power loss and corruption: a crash mid-write or a mangled
  state file must never brick service start-up.
- **G5** — Tolerate a `file://` image whose backing filesystem is not mounted
  yet at boot.
- **G6** — Keep the persistence logic decoupled from the mount state machine so
  it can be unit-tested and evolved independently.

### Non-goals

- Persisting SMB mounts, including guest shares. Manual `smb://` mounts are
  still supported, but a blocking CIFS `mount(2)` must not run during replay.
- Persisting **authenticated** remote mounts (D-Bus credentials, URL userinfo,
  or a query/fragment that may hold a token): that would require storing
  secrets (see G3).
- Persisting **Proxy-mode** mounts (those are driven by an external nbd client
  and have no server-side image to restore).
- Cross-BMC / redundant replication of mount state.
- The Redfish side of the opt-in. remote-media exposes a D-Bus
  `EjectPolicy` slot property; mapping the Redfish `VirtualMedia.EjectPolicy`
  resource property to it is a bmcweb change tracked separately (see §10).
- The `OnPowerOff`, `Session`, `Timed` and `AfterUse` eject policies. Only
  `Persistent` is implemented; the others are rejected.

## 3. Design overview

Two hook points wrap the existing mount state machine, plus a start-up replay
driver:

1. **Save hook** — when a slot reaches `Active`, if it is eligible, write a
   small JSON descriptor to a durable directory.
2. **Replay driver** — at service start, enumerate saved descriptors and drive
   each back through the normal mount path, with bounded retry while a
   `file://` image's backing filesystem is not mounted yet.
3. **Clear** — whenever a saved descriptor is discovered to be stale or invalid,
   delete it.

The persistence module (`persistence.hpp`) has no dependency on
`MountPointStateMachine`. It handles both saved mounts and per-slot policy
overrides, keeping the on-disk layout, validation and atomic writes together.

```mermaid
flowchart LR
    subgraph FSM [state_machine.hpp]
      A[ActiveState::onEnter] -->|eligible| W[writeState]
    end
    subgraph MAIN [main.cpp]
      R[replayPersistedMounts] --> E[enumerateSavedSlots]
      R --> D[driveReplayMount]
      D -->|MountEvent| FSM
    end
    subgraph P [persistence.hpp]
      W --> DISK[(/var/lib/virtual-media/persist)]
      E --> DISK
      C[clearState] --> DISK
    end
    D -. stale/invalid .-> C
```

## 4. Detailed design

### 4.1 Eligibility

The check runs at the instant a mount becomes `Active`. Local and HTTPS
sources use the same opt-in: the slot's D-Bus property `EjectPolicy` on
`xyz.openbmc_project.VirtualMedia.MountPoint` is `"Persistent"`, and the mount
carries no D-Bus credentials.

`AllowedLocalMountPoints` in `/etc/virtual-media.json` is not a persistence
signal. It stays what it was before persistence: the allow-list that makes
`file://` legal on a slot at all (`isLocalMountPointAllowed()` fails closed on
an empty list). So a local mount must pass the allow-list to mount and needs
`EjectPolicy = "Persistent"` to be saved. For BF4 IMAGE/CONFIG, the platform
`virtual-media.json` ships `"EjectPolicy": "Persistent"` (see §7).

The property follows the DMTF `VirtualMedia.v1_6_0` `EjectPolicy` definition:

- It is a `ReadWrite` property of the virtual media slot, not an `InsertMedia`
  parameter. A Redfish client PATCHes it on the `VirtualMedia` resource, then
  calls `InsertMedia`.
- Values are the DMTF enum names. Only `"Persistent"` ("the virtual media mount
  information persists indefinitely") is implemented. `""` is the default and
  stands for a null Redfish value: no policy, so the mount is dropped on BMC
  reboot. `OnPowerOff`, `Session`, `Timed` (with `EjectTimeout`), `AfterUse`
  and any other value are rejected with `EINVAL`.
- It is a slot setting owned by the client: eject does not reset it, so later
  eligible inserts are persisted until the client sets it back to `""`.
- Like `VerifyCertificate`, it can only be changed in `ReadyState` (`EPERM`
  otherwise).
- The firmware can supply a default in the slot's `MountPoints` entry of
  `/etc/virtual-media.json`:

  ```json
  "IMAGE": {
      "Mode": 1,
      "NBDDevice": "nbd2",
      "AllowedLocalMountPoints": "/var/lib/bf_arm_os/image/",
      "EjectPolicy": "Persistent"
  }
  ```

- At startup, `loadEjectPolicy()` checks the slot's `.policy` file first.
  Only an absent file falls back to the firmware default. If both are absent,
  D-Bus initially reports `""` and a legacy mount can be migrated (§4.5).
  An invalid or unreadable override disables replay for that slot rather
  than falling back to a possibly enabled default.
- D-Bus changes and legacy migration write only the override. Writing `""`
  when no policy exists records an explicit opt-out. Repeating a configured
  value is a no-op. Disabling persistence removes the saved mount first.
  If removal or the policy write fails, the setter returns `EIO` and the
  old policy remains in effect. If only the write fails, the descriptor is
  already gone. In either case, retry by setting `""` again.

Every source also requires `persistence::isPersistableUrl()`: no embedded
`userinfo@`, and for remote URLs no query or fragment (`?token=...`).

```text
persisted = EjectPolicy == "Persistent" && no D-Bus credentials
            && isPersistableUrl(url)      # file:// or https:// only
```

The whole rule is `persistence::shouldPersist(ejectPolicyPersistent,
hasCredentials, url)`, so it lives in the standalone persistence module and is
unit-tested there; the FSM hook only passes in its state.

When a mount reaches `Active` but is not eligible, any descriptor already on
disk for the slot is cleared. Otherwise a descriptor left by an earlier mount
that crashed (crashes deliberately keep it) would replay over the media that
replaced it.

The FSM hook and `loadState()` share `persistence::isPersistableUrl()`, so a
secret-bearing URL is never written, and one left on disk is dropped rather
than replayed.

### 4.2 Data model

Two independent files under the service's state directory:

```text
/var/lib/virtual-media/persist/<slot>.json
/var/lib/virtual-media/persist/<slot>.policy
```

The optional `.policy` file contains just the JSON string `"Persistent"` or
`""`. It survives eject and is never enumerated as a mount. A slot can have
a policy without a saved image. The `.json` mount descriptor looks like this:

```json
{
  "SchemaVersion": 1,
  "Slot": "USB0",
  "ImageURL": "file:///var/lib/platform-images/boot.iso",
  "RW": false,
  "VerifyCertificate": false
}
```

- `SchemaVersion` gates forward/backward compatibility; `loadState()` drops
  files whose version it does not recognize instead of mis-parsing them.
- `ImageURL` is the only source-identifying field; by construction it never
  contains credentials.
- `VerifyCertificate` records the slot's `VerifyCertificate` D-Bus setting at
  mount time. Replay restores it before mounting, so an HTTPS mount made with
  verification on does not come back with `sslverify=false`. The key is
  optional on read and defaults to `false`.
- The descriptor does not store `EjectPolicy`. `loadState()` ignores any
  such key in the descriptor. The slot configuration controls replay (§4.5),
  including for descriptors saved by older builds. `SchemaVersion` stays `1`.
- The `SavedMount` POD (`{ slot, imageUrl, rw, verifyCertificate }`) is the
  in-memory shape passed across the module boundary.

### 4.3 Storage semantics

- **Location & ownership** — the systemd unit declares
  `StateDirectory=virtual-media/persist`, so systemd provisions
  `/var/lib/virtual-media/persist` as `0700`, owned by the service user, on
  first start and preserves it across reboots and package upgrades.
- **Durable writes (G4)** — `writeState()` writes `<slot>.json.tmp` and
  `fsync(2)`s it, `rename(2)`s it over the target, then `fsync`s the state
  directory. The first `fsync` puts the new bytes on disk before the name
  points at them (`flush()`/`close()` alone only reach the page cache);
  `rename` swaps the directory entry atomically; the directory `fsync` makes
  that swap durable. A power loss mid-save therefore leaves either the old or
  the new descriptor, never a half-written one. `saveEjectPolicy()` writes
  `<slot>.policy` the same way. Once the `rename` succeeds, the
  write reports success: every reader already sees the new file, so a failed
  directory `fsync` is only logged. Reporting it as a failure would make the
  `EjectPolicy` setter return `EIO` for a change that the next start applies.
- **Best-effort** — a write failure logs and returns `false`; it never fails
  the mount the operator just requested. Persistence is an enhancement, not a
  precondition of mounting.

### 4.4 Save path

The hook is `ActiveState::onEnter` (`state_machine.hpp`). On every transition to
`Active` it re-evaluates eligibility and, if eligible, calls `writeState()`.
Re-writing on the replay path is intentional and harmless: the content matches
what was just loaded, and it self-heals a partially written file from a prior
boot.

If `writeState()` fails, the hook removes the slot's descriptor unless it
already describes this mount (same `ImageURL`, `RW` and `VerifyCertificate`).
Otherwise an older descriptor would survive, and the next boot would restore
the previous image instead of the one now mounted. On the replay path the
descriptor matches, so a failed rewrite does not lose the saved mount.

```mermaid
sequenceDiagram
    participant Op as Operator/Orchestrator
    participant FSM as MountPointStateMachine
    participant P as persistence

    opt effective slot policy not yet "Persistent"
        Op->>FSM: set EjectPolicy = "Persistent" (ReadyState only, sticky)
        FSM->>P: saveEjectPolicy(slot, "Persistent")
    end
    Op->>FSM: Mount(url, rw, creds?)
    FSM->>FSM: Activating -> WaitingForGadget -> Active
    Note over FSM: ActiveState::onEnter
    alt eligible (see 4.1)
        FSM->>P: writeState(slot, url, rw, verifyCertificate)
        P-->>FSM: ok, or failed (best-effort)
        opt failed and the descriptor does not match this mount
            FSM->>P: clearState(slot)
        end
    else ephemeral
        FSM->>P: clearState(slot)
    end
```

### 4.5 Replay path

`main.cpp` posts `replayPersistedMounts()` onto the event loop immediately after
all slots are registered on D-Bus. For each descriptor from
`enumerateSavedSlots()` it re-checks eligibility synchronously and then drives
the mount on a coroutine:

- Slot no longer in config → `clearState`, skip.
- `EjectPolicy` present but not `"Persistent"` → skip replay without changing
  the slot configuration or the saved descriptor.
- A `file://` descriptor whose slot lost its `AllowedLocalMountPoints`
  allow-list → `clearState`, skip. The local mount would be rejected anyway.
  Remote descriptors don't need the allow-list, so this check doesn't apply to
  them.
- Slot is not legacy (`Mode` is proxy) → `clearState`, skip. A proxy slot would
  otherwise start an nbd-client listener from a saved image URL.
- No override or firmware default → save `"Persistent"` in `<slot>.policy`
  before replay to preserve mounts from older builds that used
  `AllowedLocalMountPoints` alone. If the write fails, skip replay and keep
  the descriptor for the next start.
- Otherwise → seed the FSM target, restore `verifyCertificate` from the
  descriptor, and fire a synthetic `MountEvent`. The slot's `EjectPolicy` is
  now `"Persistent"`, so the re-entered `Active` keeps the descriptor. Target and flag are set in
  `ReadyState` with no yield before the emit, the same rule the D-Bus `Mount`
  handler follows, so a concurrent `Mount` cannot interleave.
- Before each attempt, replay stops if `EjectPolicy` is no longer
  `"Persistent"` or the saved descriptor is missing or cannot be checked.
- Explicit `Unmount` cancels the slot's startup retries, including during
  backoff in `ReadyState`. Cancellation does not change `EjectPolicy` or
  block a manual `Mount`.
- In `ActiveState`, detach the USB gadget before removing the descriptor.
  On `EBUSY`, the slot remains active and the saved mount survives a restart.
  After successful detach, NBD teardown proceeds even if descriptor removal
  fails. In that case `Unmount` reports `EIO`; retry during teardown or in
  `ReadyState` to remove the descriptor before restarting the service.
- During activation or retry backoff, descriptor removal still comes first.
  On `EIO`, the state and resources are unchanged and startup retries remain
  cancelled. A descriptor left on disk can still replay on the next boot.
- If that mount returns to `ReadyState` with "Local file is not a valid mount
  point" (the path is outside a narrowed allow-list) → `clearState`, stop.
  Retrying would fail the same way on every boot.

Note: a missing `file://` backing image is **not** cleared here. The backing
filesystem may be mounted after virtual-media starts (see §7), so a missing file
at replay time is usually a boot-time race, not a deleted image. Clearing it was
destructive — it permanently wiped a valid persisted mount on every reboot that
lost the race. Instead every eligible slot is handed to `driveReplayMount()`,
which waits/retries for the file and, if it never appears, **retains** the
descriptor for a future boot.

```mermaid
flowchart TD
    A[Service start] --> B[enumerateSavedSlots]
    B --> C{For each saved slot}
    C --> D{Slot in config?}
    D -- no --> X[clearState + skip]
    D -- yes --> F{Explicit non-persistent policy?}
    F -- yes --> V[skip, RETAIN descriptor]
    F -- no --> E{file:// without AllowedLocalMountPoints?}
    E -- yes --> X
    E -- no --> M
    M{Legacy mode?}
    M -- no --> X
    M -- yes --> T{Effective EjectPolicy Persistent?}
    T -- yes --> G[spawn coroutine: driveReplayMount]
    T -- missing --> U{saveEjectPolicy Persistent?}
    U -- yes --> G
    U -- no --> V
    G --> N{Not cancelled, still Persistent and descriptor present?}
    N -- no --> S[stop]
    N -- yes --> P{file:// image missing?}
    P -- yes --> J
    P -- "no / remote" --> Q[restore flags, emit MountEvent]
    Q --> H{Reached Active?}
    H -- yes --> I[Restored]
    H -- not allowed --> Y[clearState + stop]
    H -- no --> J{Attempts left?}
    J -- yes --> K[wait backoff] --> G
    J -- no --> L[Give up, RETAIN descriptor]
```

### 4.6 Replay and `VerifyCertificate`

Each attempt restores `verifyCertificate` from the descriptor before the
`MountEvent`. Only the HTTPS path reads it: `mountHttpsShare()` spawns nbdkit's
curl plugin, and nbdkit starts `nbd-client` at once (`--run`), so the TLS
handshake happens within seconds of the mount starting:

```text
nbdkit --unix <sock> --run "nbd-client ..." [--readonly] curl \
    sslverify=<true|false> [capath=/etc/ssl/certs/authority] url=https://...
```

| | `VerifyCertificate=false` | `VerifyCertificate=true` |
| --- | --- | --- |
| curl | `sslverify=false`: no CA or hostname check | `sslverify=true`, CAs from the Redfish Truststore (`capath`) |
| Log | Warning on every attempt | None |
| Untrusted, expired or wrong-hostname certificate | Mounts | nbdkit exits; `ReadyState(EINVAL, "TLS certificate verification failed")` |
| Replay result | Mounted once the server is reachable | Retried like any mount error (12 attempts), then the descriptor is **retained** |
| Descriptor after `Active` | Rewritten with `false` | Rewritten with `true` |

- **No downgrade.** Without the restore, the slot would start with `false`
  after reboot, connect unverified, and the save hook would rewrite the
  descriptor with `false`, losing verification for every later boot.
- **A certificate failure is not cleared.** It can be fixed by uploading the
  CA, unlike an allow-list rejection. Until then, each boot retries for about
  a minute (each failure is quick), and on BF4 the boot gate (§7) times out
  after 30 s with a Redfish warning.
- **`VerifyCertificate` written during backoff is overwritten.** The next
  attempt restores the descriptor's value. To switch a failing mount to
  `false`, wait until replay gives up, then set the property and `Mount`; with
  `EjectPolicy` still `"Persistent"` that mount rewrites the descriptor. An
  `EjectPolicy` of `""` written during backoff clears the descriptor, saves
  the opt-out to `<slot>.policy` and stops replay.
- **`file://`** stores and restores the flag to preserve the D-Bus value.
  The nbdkit file plugin does not use it.

## 5. Failure handling and resilience

### 5.1 Self-healing reads (G4)

`loadState()` deletes and skips any descriptor that fails JSON parse, has a
mismatched `SchemaVersion`, an empty `ImageURL`, or a non-persistable scheme. A
single bad file therefore can never block start-up, and `enumerateSavedSlots()`
only ever returns known-good entries.

### 5.2 Startup readiness (G5)

Replay runs the instant the event loop starts, so it can race resources that
are not ready yet at boot. A `file://` image may live on a filesystem mounted
*after* virtual-media — e.g. the BF ARM OS `host-settings` partition that backs
`/media/bf_arm_os`, mounted by a separate unit (see §7). HTTPS replay needs
the network: `nbdkit` + curl can fail until DHCP, DNS and the server are ready.

The mechanisms below address this. The service unit is deliberately **not**
ordered after `network-online.target`: that would delay every boot, including
ones with only local or no persisted mounts, and the retry below already rides
out a late network.

1. **Mount ordering (platform)** — where a persisted `file://` image lives on a
   platform partition, the service is ordered after that partition's mount unit
   via a platform drop-in (see §7). This is the *deterministic* fix for the
   local-file race.
2. **Bounded retry** — `driveReplayMount()` polls the FSM for the outcome and
   retries failures. For a local image it is the safety net for a
   not-yet-mounted filesystem that ordering alone might miss; for a remote
   source it is the only mechanism, so remote sources get more attempts.
   Replay polls for up to ~60 s per attempt, independently of the configurable
   `nbd-client -t` I/O timeout. If the slot is still outside `ReadyState`
   after the retry delay, replay stops and retains the descriptor.

| Parameter                    | Value  | Meaning                                      |
| ---------------------------- | ------ | -------------------------------------------- |
| `kReplayMaxAttempts`       | 5      | Attempts per `file://` slot.                 |
| `kReplayRemoteMaxAttempts` | 12     | Attempts per `https://` slot.                |
| `kReplayRetryDelay`   | 5 s    | Backoff between attempts.                    |
| `kReplaySettlePolls`  | 600    | Polls per attempt.                           |
| `kReplayPollInterval` | 100 ms | Poll interval (~60 s settle budget/attempt). |

Behavior:

- Each attempt guards that the FSM is in `ReadyState` before emitting (so
  `emitMountEvent` can't throw on a stuck state), and re-seeds `target` (entering
  `ReadyState` after a failure clears it).
- For a `file://` image, each attempt first checks the file exists, resolving
  the path with `getImagePathFromFileUrl()` so it checks the same path the
  mount later opens. If it is missing, replay logs at info (this is the
  expected boot race), backs off, and retries **without** spawning nbdkit on a
  missing path — this is how it waits for a late-mounting backing filesystem.
- Polling distinguishes `ActiveState` (success), `ReadyState` (failed → retry,
  except an allow-list rejection, which clears the descriptor), and "still
  activating" (keep waiting within budget).
- After all attempts fail, the descriptor is **retained** so a later boot or a
  manual remount can still recover it — a transient race never discards a valid
  config.

## 6. Security considerations (G3)

- **No secrets on disk** — enforced structurally: a mount with D-Bus
  credentials is never handed to `writeState()`, and `isPersistableUrl()`
  rejects URL userinfo on every scheme and a query/fragment on remote URLs.
  `loadState()` applies the same check, so a hand-edited descriptor cannot
  smuggle one in.
- **The opt-in is a slot policy** — per DMTF, `EjectPolicy` is a slot
  property that `Unmount` does not reset. Once an operator sets
  `"Persistent"`, every later eligible local or HTTPS mount on that slot
  is persisted too, until a client sets it back
  to `""`. Clients that share a slot must set the policy they want before each
  `InsertMedia`. PATCH on `VirtualMedia` needs `ConfigureManager`, the same
  privilege as `InsertMedia`, so anyone who can mount can also change the
  policy.
- **TLS setting preserved** — `VerifyCertificate` is replayed from the
  descriptor; a verified HTTPS mount is never silently restored unverified.
- **Owner-only state directory** — `0700`, root-owned, via `StateDirectoryMode`.

## 7. Deployment

Generic unit (`remote-media`):

```ini
[Unit]
After=dbus.service bmc-boot-complete.service
Requires=dbus.service

[Service]
StateDirectory=virtual-media/persist
StateDirectoryMode=0700
```

### Platform mount ordering (BF ARM OS)

The persisted image path `file:///media/bf_arm_os/...` resolves through a
symlink (`/media/bf_arm_os` → `/var/lib/bf_arm_os`) to the `host-settings`
ext4 partition. That partition is mounted by a dedicated oneshot unit,
`bf-arm-os-mount.service` (which runs the idempotent
`bf-arm-os-updater-mount.sh` early, ordered `After=local-fs.target`). Both
consumers depend on it:

- The **BF ARM OS updater** service `Requires=`/`After=` it (its old
  `ExecStartPre` mount was removed and centralised here).
- **virtual-media** orders after it via a platform-layer systemd drop-in
  (`xyz.openbmc_project.VirtualMedia.service.d/virtual-media-override.conf`):

  ```ini
  [Unit]
  Wants=bf-arm-os-mount.service
  After=bf-arm-os-mount.service
  ```

  `Wants` (not `Requires`) is deliberate: on builds without that mount unit, or
  if the mount fails, virtual-media still starts and the retry/self-heal in
  `driveReplayMount()` covers the gap.

- The platform `virtual-media.json` (meta-bluesphere) opts the IMAGE/CONFIG
  slots into persistence with `"EjectPolicy": "Persistent"` on each entry.
  The slots use that default unless overridden, with no startup D-Bus call.

Persistence applies to **legacy** slots only (`Mode`: `0` = proxy, `1` =
legacy). To allow `file://` images on a slot, list their directories in
`AllowedLocalMountPoints` in `/etc/virtual-media.json`. That allows the mount;
saving it still needs `EjectPolicy = "Persistent"`, either shipped in the
config or set over D-Bus:

```json
{
  "MountPoints": {
    "USB0": {
      "Mode": 1,
      "NBDDevice": "nbd0",
      "UnixSocket": "usb0.sock",
      "AllowedLocalMountPoints": [
        "/var/lib/platform-images"
      ],
      "EjectPolicy": "Persistent"
    }
  }
}
```

On OpenBMC, writing `/etc/virtual-media.json` would pin a private copy in
the persistent overlay. The service only reads it. Firmware updates can
therefore change NBD devices, sockets, timeouts and `AllowedLocalMountPoints`
without losing per-slot policy overrides. Overrides do not create slots.

## 8. Testing

The persistence logic is decoupled from the mount state machine (G6) and is
exercised directly by a GoogleTest suite that links none of the daemon's
libraries (no systemd/udev/D-Bus objects) and runs in milliseconds. The FSM
and replay paths are not unit-tested; §8.3 lists what is checked by hand.

### 8.1 Unit-test guide

The suite lives in `tests/test_persistence.cpp` and targets every function in
`src/persistence.hpp`. It is gated behind the `BUILD_TESTS` CMake option, which
defaults to `ON` for native builds (so the CI unit-test job's plain `cmake .` +
`ctest` builds and runs it) and `OFF` when cross-compiling (Yocto image builds,
which do not ship GoogleTest).

**Requirements:** a C++23 compiler, GoogleTest (`libgtest-dev` / `gtest` pkg),
and the header-only dependencies that `persistence.hpp` pulls in —
`nlohmann/json` (the image uses 3.11.3) plus
the Boost and `sdbusplus` headers reached through
`utils.hpp` (the shared URL-scheme helpers live there). These are all present
in the OpenBMC SDK sysroot; only the headers are needed, not the libraries.

**Build and run with CMake/CTest:**

```bash
cd remote-media
cmake -B build -DBUILD_TESTS=ON
cmake --build build
ctest --test-dir build --output-on-failure
```

**Quick one-off compile** (add the SDK sysroot so the Boost/`sdbusplus` headers
resolve; a bare host without those headers cannot build the suite):

```bash
cd remote-media
g++ -std=c++23 -Wall -I src --sysroot="${SDKTARGETSYSROOT}" \
    tests/test_persistence.cpp \
    -lgtest -lgtest_main -lpthread -o /tmp/test_persistence
/tmp/test_persistence
```

**Host build without the SDK:** `utils.hpp` includes
`boost/process/v1/async_pipe.hpp`, which only exists in Boost 1.86 and later.
On a host with older Boost, a one-file shim outside the tree maps it to the
old header (only `async_pipe` is used, and the test never instantiates it):

```bash
mkdir -p /tmp/shim/boost/process/v1
cat > /tmp/shim/boost/process/v1/async_pipe.hpp <<'EOF'
#pragma once
#include <boost/process/async_pipe.hpp>
namespace boost::process::v1 { using boost::process::async_pipe; }
EOF
# Only if the host nlohmann/json is older than 3.9:
mkdir -p /tmp/shim/nlohmann
curl -sSfL -o /tmp/shim/nlohmann/json.hpp \
    https://github.com/nlohmann/json/releases/download/v3.11.3/json.hpp
g++-13 -std=gnu++23 -Wall -Wextra -isystem /tmp/shim \
    -I ../sdbusplus/include -I src tests/test_persistence.cpp \
    -lgtest -lgtest_main -pthread -o /tmp/test_persistence
/tmp/test_persistence
```

Every filesystem-touching test redirects the state directory to a unique tmp
path via `persistence::setStateDir()` in its `SetUp()`, so the tests never read
or write the real `/var/lib/virtual-media/persist` and can run in parallel.

### 8.2 Unit-test coverage

The standalone module is the primary unit-test surface (redirect the directory
with `setStateDir()` to a tmp path):

- **URL predicates** — the shared `utils::isFileUrl` / `utils::isHttpsUrl` /
  `utils::isCifsUrl` match only their scheme; `utils::hasEmbeddedUrlCredentials`
  flags `scheme://user[:pass]@host` but ignores an `@` in a path/query/fragment;
  `persistence::isPersistableUrl` accepts `file://` and `https://` without
  userinfo, rejects an HTTPS query/fragment, and rejects other schemes.
- **Eligibility** — `persistence::shouldPersist` is true only with
  `EjectPolicy="Persistent"`, no credentials and a persistable URL.
- **Round-trip** — `writeState` then `loadState` returns an equal `SavedMount`
  (both `rw=true` and `rw=false`, local and remote, `verifyCertificate`
  preserved), and the on-disk JSON carries the expected `SchemaVersion` /
  `Slot` / `ImageURL` / `RW` / `VerifyCertificate` and no `EjectPolicy`. A
  descriptor without `VerifyCertificate`, as an older build wrote it, loads
  with `rw` kept and `verifyCertificate` `false`.
- **EjectPolicy ignored on load** — a descriptor carrying an `EjectPolicy`
  key (`""`, `"Persistent"` or any other value) still loads and is kept.
- **Atomicity** — the `.tmp` sidecar does not survive a successful `writeState`,
  and a stray `.tmp` is ignored by `enumerateSavedSlots`.
- **Self-heal** — corrupt JSON, wrong `SchemaVersion`, empty `ImageURL`,
  non-persistable schemes, and URL-embedded credentials are dropped from disk
  and not returned; a missing file yields `std::nullopt` without throwing.
- **Clear / overwrite** — `clearState` removes an existing file and is a no-op
  success when absent; re-persisting a slot overwrites the previous descriptor.
- **Enumerate** — only `<slot>.json` files are considered; mixed valid/invalid
  sets return only the valid ones; a missing directory returns an empty list.
- **Policy overrides** — defaults, explicit opt-out, independent slot settings,
  invalid overrides, failed writes, and separation from mount enumeration
  and removal.

### 8.3 Manual checks (FSM + replay)

No automated test covers this section. `tests/test_persistence.cpp` exercises
only `persistence.hpp` (URL rules, the descriptor round-trip and
`saveEjectPolicy()`); it never calls the `EjectPolicy` setter,
`ActiveState::onEnter` or `driveReplayMount()`, the paths that delete or
restore a mount. Those need sdbusplus, a bus and the FSM, so the behavior
below is checked by hand on a BMC:

- With a legacy descriptor and no policy in either location, verify replay
  creates `<slot>.policy` containing `"Persistent"` and leaves the shipped
  file untouched. A failed override write keeps the descriptor for retry.
- Repeat with `EjectPolicy` set to `""`, an unsupported value or `null`.
  Verify that startup neither mounts the image nor modifies either file.
- A failed `writeState()` on `Active` removes an older descriptor for another
  image, and keeps one that already describes this mount (the replay path).
- Disable a persistent slot while its descriptor cannot be removed. Expect
  `EIO` and `"Persistent"` both on D-Bus and on disk. Restore removal access
  and set `""` again. Verify the descriptor is gone and the policy is `""`.
- A `file://` or `https://` mount is saved on `Active` only with
  `EjectPolicy="Persistent"` and no credentials. A `file://` mount on an
  `AllowedLocalMountPoints` slot with `EjectPolicy=""` is not saved, and it
  clears any stale descriptor.
- Mount a guest SMB share on a persistent slot. Verify it is usable but
  creates no descriptor and is not restored on restart.
- Change a slot policy over D-Bus. Check that the content, inode, mode and
  owner of `/etc/virtual-media.json` are unchanged. Boot a new image with
  different slot settings and confirm the override affects only `EjectPolicy`.
- `EjectPolicy` survives `Unmount`, failed replay and BMC reboot. Failed
  writes return `EIO` with the old policy kept.
- In `ReadyState`, set `EjectPolicy` to `Timed` and expect D-Bus `InvalidArgs`.
  During activation and while mounted, try changing `EjectPolicy` and
  `VerifyCertificate`. Expect `AccessDenied` for both. Check that rejected
  writes leave the properties, policy file and mount descriptor unchanged.
- Eject during activation and again in a separate run during retry backoff.
  Verify that no further mount is attempted, the descriptor stays absent,
  and `EjectPolicy` stays `"Persistent"`.
- Force USB detach to fail in `ActiveState`. Expect `EBUSY`, no process stop
  or removal event, and an unchanged descriptor and policy. Verify the saved
  mount can replay after a restart. Retry with successful detach and verify
  that only the descriptor is removed.
- Force descriptor removal to fail after successful detach. Expect `IOError`,
  a single process stop and removal event, and a slot no longer marked active.
  Retry during teardown and after it finishes; neither retry may detach again.
- Force descriptor removal to fail in `ActivatingState`, `WaitingForGadgetState`
  and `ReadyState` during backoff. Expect `IOError` without teardown. Even if
  the process later exits, replay must not retry. Restore write access, retry
  `Unmount`, and verify a new manual mount can be saved on the same slot.
- Setting `""` during backoff stops replay. A missing `file://` image is
  retried and its descriptor retained if the image never appears. A slot
  that lost its local allow-list has its `file://` descriptor cleared.
- Replay of an HTTPS descriptor with `VerifyCertificate=true` spawns nbdkit
  with `sslverify=true`; an unreachable remote source is retried
  `kReplayRemoteMaxAttempts` times and retained.
- A failed mount is retried and the descriptor is retained after the cap; a
  non-legacy slot or an image outside `AllowedLocalMountPoints` is cleared.

## 9. Alternatives considered

- **Keeping `EjectPolicy` in memory only** (restored by replay, with a
  platform `busctl set-property` drop-in as the BF4 default). Rejected: a slot
  with no saved mount lost the policy on reboot, a `Mount` before the drop-in
  ran was not saved, and replay had to force the policy back on. Loading the
  override and firmware default gives every slot its policy before the first
  request.
- **`AllowedLocalMountPoints` as the local opt-in.**
  An earlier revision persisted every `file://` mount on a slot with a
  non-empty `AllowedLocalMountPoints`. Rejected: local and remote sources then
  followed different rules, and GET `EjectPolicy` couldn't describe the local
  behavior. A single client-set `EjectPolicy: Persistent` (the DMTF property)
  covers both, and the allow-list goes back to only restricting local paths.
- **Encrypting stored credentials** to allow authenticated remote persistence.
  Rejected (for now): key management on the BMC is out of scope and conflicts
  with G3; local `file://` sources cover the platform-image use case.
- **URL-embedded credentials** (`https://user:pass@...`). Rejected: violates
  G3; must fail closed in `isPersistableUrl()` / `writeState()`.
- **Blocking, synchronous replay in `App`'s constructor.** Rejected: it would
  stall service start on slow/absent networks. Posting onto the event loop and
  driving each mount on a coroutine keeps start-up non-blocking and enables the
  retry loop.

## 10. Future work

- Optional credential persistence backed by a BMC secret store, gated per slot.
- Configurable retry/back-off (currently compile-time constants).
- A Redfish surface to inspect which slots are persisted and their last replay
  outcome.
- bmcweb: support the DMTF `VirtualMedia.v1_6_0` `EjectPolicy` resource
  property. PATCH writes it to the D-Bus `EjectPolicy` property (`null` →
  `""`), mapping `EINVAL` to `PropertyValueNotInList` and `EPERM` to
  `PropertyNotWritable` (media inserted). GET reports it from D-Bus (`""` →
  `null`). `InsertMedia` has no `EjectPolicy` parameter, so it is not changed.
- Enable SMB persistence only after CIFS `mount(2)` runs off the event loop
  with a bounded timeout. The replay timer cannot interrupt a blocking call.

## Appendix A — API reference

Persistence symbols live in `namespace persistence` (`src/persistence.hpp`):

| Symbol                                | Purpose                                                 |
| ------------------------------------- | ------------------------------------------------------- |
| `writeState(slot, imageUrl, rw, verifyCertificate = false)` | Durably save a descriptor (best-effort). |
| `clearState(slot)`                  | Remove a descriptor.                                    |
| `loadState(slot)`                   | Read + validate one descriptor (self-heals on failure). |
| `enumerateSavedSlots()`             | Return all valid descriptors at start-up.               |
| `isPersistableUrl(url)`             | Eligible `file://` or `https://` URL. |
| `shouldPersist(policy, creds, url)` | Save-hook eligibility: `EjectPolicy` is `"Persistent"`, no D-Bus credentials, `isPersistableUrl(url)`. |
| `loadEjectPolicy(slot, mountPoint)` | Read the override, falling back to the firmware default only if absent. |
| `saveEjectPolicy(slot, policy)`     | Durably write the slot's `.policy` override. |
| `writeFileDurably(path, content)`   | tmp + `fsync`, `rename`, directory `fsync`; used by both writers. |
| `setStateDir(path)`                 | Redirect the state directory (tests).                   |
| `SavedMount { slot, imageUrl, rw, verifyCertificate }` | POD returned by load/enumerate. |

Shared URL-scheme helpers live in `namespace utils` (`src/utils.hpp`) and are
used directly by both the FSM and persistence:

| Symbol                                 | Purpose                                                          |
| -------------------------------------- | ---------------------------------------------------------------- |
| `matchesUrlScheme(scheme, url)`      | Case-sensitive scheme-prefix check.                              |
| `isFileUrl / isHttpsUrl / isCifsUrl` | URL scheme predicates (`file://` / `https://` / `smb://`). |
| `hasEmbeddedUrlCredentials(url)`     | Detects `scheme://user[:pass]@host` userinfo.                   |

## Appendix B — Replay tuning constants

Defined in `src/main.cpp` (`App`):

| Constant                | Default    |
| ----------------------- | ---------- |
| `kReplayMaxAttempts`  | `5`      |
| `kReplayRemoteMaxAttempts` | `12` |
| `kReplayRetryDelay`   | `5 s`    |
| `kReplaySettlePolls`  | `600`    |
| `kReplayPollInterval` | `100 ms` |
