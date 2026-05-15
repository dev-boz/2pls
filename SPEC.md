# 2pls — Dual Process Life Support

> **Doc scope.** This spec describes the full design, including features beyond what the current implementation delivers. Sections labelled *future work* (incremental checkpoints, adaptive intervals, graceful migration, time namespace, multiplexed relay, etc.) capture the long-term shape of the tool. For an accurate picture of what is actually shipped today — supported FD types, restore limitations, validated flows — see `README.md`. When the README and this spec disagree, the README is the source of truth.

## Problem

Long-running CLI processes (coding agents, REPLs, debug sessions) die when the machine they're running on goes down. The process state — conversation history, in-memory context, debug state — is lost. Some tools have `--resume` flags that recover from saved files, but that recovery is incomplete and slow. The actual process, with its full memory state, is gone.

There is no simple tool that lets you move a running process from one Linux machine to another, or that keeps a backup of a running process ready to restore on a second machine.

## Goal

A tool that continuously mirrors a running process's state to a peer machine. If the process's host goes down, the peer restores the process locally and it keeps running — same memory, same state, same everything. The user reconnects and continues where they left off.

## Design Principle: Build Purpose-Built

2pls is built from raw Linux kernel primitives, not layered on top of existing checkpoint/restore frameworks (CRIU, DMTCP, etc.). Those tools are general-purpose — they handle every possible Linux process state, every exotic file descriptor type, every namespace configuration. That generality costs ~200K lines of C and drags in root requirements, kernel config flags, and architectural constraints that don't fit this use case.

CLI coding agents are simple processes: some memory mappings, a PTY, a few TCP sockets, a few open files. The Linux kernel exposes everything needed to checkpoint and restore them directly — `ptrace`, `/proc`, `process_vm_readv()`, soft-dirty page tracking. A purpose-built tool that handles only what coding agents need is smaller, simpler, has fewer dependencies, and can make architectural choices (like the TCP relay) that general-purpose tools can't.

Use existing tools as inspiration. Read their source to understand the primitives. Then build exactly what you need.

## Assumptions

These must hold for correct operation:

- **Same OS and libraries.** Runner and standby must run the same Linux distribution with the same package versions. File-backed memory mappings (libc, libnode, the agent binary) are re-mapped from the standby's filesystem. If the files differ, the process will crash on restored code from a mismatched library.
- **Same paths.** The agent binary, shared libraries, and working directory must exist at the same filesystem paths on both machines.
- **Compatible CPUs.** Runner and standby must have the same architecture (x86_64 or aarch64) with compatible feature sets. Cross-architecture restore (e.g., AVX-512 registers → non-AVX-512 CPU) is not supported.
- **Network path to relay.** The runner must be able to reach the standby's relay daemon over TCP (directly, via Tailscale, or via tunnel).

For the typical use case — two machines running the same Ubuntu LTS with the same packages — these hold naturally.

## Architecture

Three components in a single binary, plus a minimal LD_PRELOAD shim:

```
┌─────────── Runner ───────────┐       ┌─────────── Standby ──────────┐
│                              │       │                              │
│  ┌─────────┐   ┌──────────┐ │       │ ┌──────────┐  ┌───────────┐ │
│  │ Target  │──▶│ Preload  │ │  TCP  │ │ Relay    │  │ Restorer  │ │
│  │ Process │   │ Shim     │─┼───────┼▶│ Daemon   │  │           │ │
│  └─────────┘   └──────────┘ │       │ └──────────┘  └───────────┘ │
│       │                     │       │       │                     │
│  ┌────┴──────┐              │       │  ┌────┴──────┐              │
│  │Checkpoint │──────────────┼──TCP──┼▶│ Receiver  │              │
│  │  Engine   │              │       │ │ + Store   │              │
│  └───────────┘              │       │ └───────────┘              │
└──────────────────────────────┘       └──────────────────────────────┘
```

### The Checkpoint Engine

Captures process state using kernel interfaces directly.

**Thread handling**: CLI agents (Node.js, Python) use worker threads. The checkpoint engine must freeze all threads for a consistent snapshot:

1. Enumerate all threads via `/proc/PID/task/`
2. `PTRACE_SEIZE` + `PTRACE_INTERRUPT` each TID
3. Wait for all threads to stop before reading any memory
4. Save per-thread state: registers (`PTRACE_GETREGS`, `PTRACE_GETFPREGS` per TID), stack regions, thread-local storage
5. After memory read completes, `PTRACE_CONT` all threads

**State captured per checkpoint:**

| What | How |
|---|---|
| Freeze all threads | `PTRACE_SEIZE` + `PTRACE_INTERRUPT` on each TID in `/proc/PID/task/` |
| Per-thread registers | `ptrace(PTRACE_GETREGS, tid)`, `ptrace(PTRACE_GETFPREGS, tid)` |
| Memory layout | `/proc/PID/maps` |
| Memory contents | `process_vm_readv()` (bulk, fast, no context switches per page) |
| Dirty page tracking | `/proc/PID/clear_refs` (write `4` to reset soft-dirty), `/proc/PID/pagemap` (read soft-dirty bits) |
| File descriptors | `/proc/PID/fd/`, `/proc/PID/fdinfo/` (includes file positions, epoll watch lists, PTY info) |
| Signal state | `/proc/PID/status` (SigPnd, ShdPnd, SigBlk, SigCgt), `ptrace(PTRACE_GETSIGINFO)` per pending signal |
| PTY state | `tcgetattr()` for termios, `ioctl(TIOCGWINSZ)` for window size, foreground PGID |
| Process metadata | PID, PPID, SID, PGID, umask, cwd, environment |
| Deleted files | Detect `(deleted)` in `/proc/PID/fd/N` symlink targets; read contents via `/proc/PID/fd/N` |
| vDSO/vvar | Capture contents and addresses from `/proc/PID/maps` entries marked `[vdso]`, `[vvar]` |
| Relay connection map | Which FDs are relay-proxied connections (destination host:port per FD) |
| Unfreeze all threads | `PTRACE_CONT` on each TID |

First checkpoint: full dump of all memory pages + metadata. Subsequent checkpoints: only pages with the soft-dirty bit set since the last `clear_refs`. *(Incremental checkpoints are future work; v1 takes a full dump each cycle. Soft-dirty support is detected and reported by `2pls check`.)*

**Freeze duration**: ~10-60ms depending on address space size and dirty page count. The `/proc/PID/pagemap` scan is the bottleneck — 8 bytes per page (4 KB), so a 500 MB address space means ~1 MB of pagemap data to read and scan. This is invisible for CLI workloads that spend seconds waiting on API responses. Benchmark with a real agent early to validate.

**Permissions**: When 2pls spawns the target process (`2pls run -- command`), it is the parent. Linux's default Yama `ptrace_scope=1` allows parents to ptrace their children — no elevated privileges needed. `CAP_SYS_PTRACE` or root is only required for `--pid` mode (attaching to an existing process that 2pls didn't spawn). `CAP_SYS_ADMIN` is only needed if using PID namespace features (`ns_last_pid`).

### The TCP Relay

This is what makes seamless TCP survival possible without kernel-level socket surgery.

**Problem**: When a process migrates, its TCP connections die. The remote server (api.anthropic.com) was talking to an IP that no longer has the process. Reconstructing TCP state (sequence numbers, TLS session keys) from a memory dump is fragile and conflicts with continuous checkpointing.

**Solution**: The process never holds the real TCP connections. A relay daemon does.

```
                  Normal Operation

Target Process (runner)              Relay Daemon (standby)
    │                                     │
    ├── connect("api.anthropic.com")      │
    │   ↓ intercepted by shim            │
    │   ↓ shim connects to relay via TCP  │
    │   ├──── TCP/Tailscale ─────────────▶│
    │   ↓ relay returns connected FD      │
    │   ↓ process uses FD natively        │
    │                                     ├── real TCP+TLS to api.anthropic.com
    │                                     │
    ├── send(data) ──── kernel TCP ──────▶├── forward to API
    │◀──────────── kernel TCP ────────────┤◀── response from API


                  After Restore (process now on standby)

Target Process (standby)             Relay Daemon (standby)
    │                                     │
    │   restorer used dup2() to swap in   │
    │   new relay sockets before unfreeze │
    │   ├──── localhost TCP ─────────────▶│
    │                                     ├── same live TCP+TLS connections
    │                                     │
    ├── send(data) ──── kernel TCP ──────▶├── forward to API
    │◀──────────── kernel TCP ────────────┤◀── response from API
```

The relay daemon runs on the **standby machine** from the start. During normal operation, the shim connects to it over TCP (Tailscale, LAN, whatever — not a Unix socket, since it crosses machines). All real external TCP+TLS sessions live on the standby.

**TLS stays in the process.** The relay is a dumb L4 byte proxy. The target process (Node.js, Python) does its own TLS handshake via OpenSSL in userspace. The shim intercepts at the socket level — *below* TLS. By the time `send()` is called, OpenSSL has already encrypted the data. The relay only sees encrypted TLS records. It does not terminate TLS, and API traffic is not cleartext over the relay stream. This is a security advantage of the architecture.

When the runner dies:

1. The process restores on the standby
2. Before unfreezing, the restorer connects to the local relay daemon and uses `dup2()` to place new relay sockets at the original FD numbers
3. The process wakes up with working sockets — it has no idea they changed
4. The relay still holds the live TCP+TLS connections to external APIs
5. From the API server's perspective, **nothing happened**

No IP change issues. No TCP state reconstruction. No TLS renegotiation. The connection ownership was separated from the process from the start.

**Latency tradeoff**: The relay adds round-trip latency between runner and standby to every API call. On a LAN this is <1ms — invisible. Over the internet via Tailscale it's 20-100ms. For LLM API calls that take 2-30 seconds, this is negligible.

**In-flight data**: Data that was in the runner's kernel TCP receive buffer at the time of crash is lost (the relay sent it, the kernel received it, but the process hadn't read it yet). The agent sees a timeout on any in-flight request and retries — same behavior as a network interruption.

### The LD_PRELOAD Shim

A shared library injected into the target process via `LD_PRELOAD`. The shim is minimal — it only intercepts `connect()`:

| Syscall | Action |
|---|---|
| `connect()` | If destination is external (not loopback/unix), connect to the relay daemon instead. Pass original destination as out-of-band metadata so the relay knows where to connect. Return the real socket FD to the process. |
| `getpeername()` | On relay-proxied FDs, return the original destination address instead of the relay's address. |

That's it. The process gets back a real socket FD connected to the relay. All subsequent I/O — `read()`, `write()`, `send()`, `recv()`, `poll()`, `select()`, `epoll_ctl()` — uses that FD natively through the kernel. No interception needed. No epoll translation. No edge-triggered/EPOLLONESHOT nightmares.

The shim records which FDs were redirected and their original destinations. This mapping is stored in a well-known location (e.g., a shared memory segment or file in `/var/tmp/2pls/`) so the checkpoint engine can capture it.

The shim is ~200 lines of C. Reconnection after restore is handled by the **restorer**, not the shim (see below).

### The Restorer

Rebuilds the process from a checkpoint. The restorer runs as the **parent process** — it never executes inside the address space it's restoring.

**Control flow:**

1. **Create vessel**: `fork()` a child process. The child immediately calls `raise(SIGSTOP)` (or uses `PTRACE_TRACEME` + stop). The child is now a stopped, empty vessel.
2. **Overwrite memory**: The parent reads the saved `/proc/PID/maps` snapshot and writes into the stopped child via `/proc/CHILD_PID/mem`:
   - For each anonymous mapping: `mmap(MAP_FIXED)` in the child (via `ptrace` syscall injection or pre-arranged stub), then write saved pages via `/proc/CHILD_PID/mem`
   - For each file-backed mapping: `mmap(MAP_FIXED)` the file from the standby's filesystem, then overlay any dirty (COW) pages from the checkpoint
   - For `[vdso]` and `[vvar]`: restore the saved contents at the original addresses via `MAP_FIXED`. The standby kernel's own vDSO mapping (at a different address) is left alone.
3. **File descriptors**: Re-open files at the same FD numbers (`dup2()` to place them correctly) with saved positions (`lseek()`) and flags (`fcntl()`).
4. **Deleted files**: For FDs that pointed to `(deleted)` files, use `memfd_create()` to create anonymous in-memory files, populate them with the saved contents, and `dup2()` to the correct FD numbers.
5. **PTY restoration**:
   - Create a new PTY master/slave pair via `openpty()`
   - Restore terminal attributes via `tcsetattr()` from saved termios
   - Restore window size via `ioctl(TIOCSWINSZ)` from saved winsize
   - `dup2()` the new slave FD onto the original PTY FD numbers
   - Establish as controlling terminal via `ioctl(TIOCSCTTY)`
   - Restore foreground process group
6. **Relay reconnection**: For each FD marked as a relay-proxied connection (from the saved relay map), connect to the local relay daemon. The relay matches the connection to its existing external TCP session using the original destination host:port. `dup2()` the new relay socket onto the original FD number. The process will wake up with working sockets at the FDs it expects.
7. **Epoll reconstruction**: Parse saved `/proc/PID/fdinfo/N` for any epoll FDs to read the watch list (watched FDs and event masks). Create new epoll instances via `epoll_create()` and rebuild the watch lists via `epoll_ctl()`.
8. **Time namespace** *(future work)*: Create a time namespace via `CLONE_NEWTIME` (Linux ≥5.6) and set the `CLOCK_MONOTONIC` offset so the restored process sees continuous monotonic time matching the runner's clock at the moment of checkpoint. Without this, event loop timers will hang or break due to monotonic clock discontinuity between machines with different boot times. v1 restores into the standby's existing time namespace; for the typical CLI agent workload (idle-on-network) this is acceptable but breaks workloads that observe absolute `CLOCK_MONOTONIC` values.
9. **Thread recreation**: For multi-threaded processes, recreate each thread with `clone()` using the saved stack addresses and TLS pointers. Set per-thread registers via `ptrace(PTRACE_SETREGS, tid)`.
10. **Signal state**: Restore signal handlers, masks, and alternate signal stacks.
11. **Registers**: Set the main thread's registers via `ptrace(PTRACE_SETREGS)`, `ptrace(PTRACE_SETFPREGS)`.
12. **Resume**: `ptrace(PTRACE_DETACH)` on all threads — the process runs from exactly where it was frozen.

**PID handling**: v1 restores the process with whatever PID the standby kernel allocates; the original PID is preserved only in the snapshot manifest, not in the live task. Restoring into a PID namespace (which would let the restored process keep its original PID) is future work and requires `CAP_SYS_ADMIN`.

## How It Works

Two Linux machines. One runs the process (the **runner**). The other holds a copy of the process state (the **standby**). If the runner dies, the standby becomes the runner.

### Normal Operation

1. The runner spawns the target process with the LD_PRELOAD shim (or attaches to an existing PID)
2. The relay daemon starts on the standby, listening for proxied connections from the shim
3. The checkpoint engine periodically freezes all threads, reads dirty pages, grabs per-thread register/FD state, unfreezes
4. Each checkpoint is compressed (LZ4) and streamed to the standby over TCP as a sequence of chunked frames (≤256 KB each), with heartbeats interleaved between chunks
5. The standby stores checkpoints on local disk and maintains a merged memory image for fast restore
6. The target process keeps running normally. The checkpoint briefly freezes it (~10-60ms for ptrace seize + pagemap scan + dirty page read) then unfreezes. This is invisible for typical CLI workloads.

### Runner Goes Down (unplanned)

1. The standby detects the runner is gone (TCP heartbeat timeout, ~1.5s)
2. The standby increments its generation epoch (see Split-Brain Prevention)
3. The restorer rebuilds the process from the latest checkpoint, reconnecting relay sockets via `dup2()` before unfreezing
4. External TCP+TLS connections survive — the relay held them the whole time
5. The process resumes with full state intact
6. The user gets a notification via the PTY: `"runner lost — restored from checkpoint (Xms old)"`
7. Any work between the last checkpoint and the crash is lost (bounded by the checkpoint interval)

### Graceful Migration (planned)

1. The user triggers migration (e.g., before a server reboot)
2. The runner sends a MIGRATE message, then takes a final checkpoint and streams it to the standby
3. The runner stops the process
4. The standby restores the process
5. Zero data loss — the final checkpoint captures the exact state at migration

### Migrating Back

When the original runner comes back online, start it in standby mode pointed at the current runner. The roles reverse. Trigger a graceful migration to move the process back.

### Split-Brain Prevention

If the runner loses network connectivity but doesn't die, the standby will declare it dead and restore the process. Now two copies are running.

2pls uses a generation epoch to resolve this. Each failover increments the epoch. If the original runner's network recovers and it reconnects to the standby, it sees the epoch has advanced and immediately kills its local process. There is a brief window where both copies run — for CLI agents the worst case is a duplicate API call, not data corruption.

## Checkpoint Interval

The interval between checkpoints determines the maximum data loss on an unplanned crash. Max data loss is defined as the time since the last checkpoint ACK'd by the standby.

*v1 uses a fixed interval set by `--interval` (default 1 s).* The adaptive design below is future work.

The tool does not use a fixed interval. It measures the system and checkpoints as fast as the hardware allows:

- **Measure**: time to checkpoint (thread freeze + pagemap scan + dirty page read), compressed checkpoint size, bandwidth to peer, peer's available disk/RAM
- **Calculate**: minimum cycle time = checkpoint time + transfer time
- **Set interval**: cycle time + 20% headroom, floored at 100ms
- **Chain management**: After 20 incremental checkpoints, take a new full dump and reset the chain. This bounds restore time (never more than 20 incrementals to replay) while keeping individual checkpoints small.
- **Backoff**: If the standby reports low disk space or high write latency, increase the interval. If the peer connection is lost, pause checkpointing and retry connection.

What this means in practice for CLI agents (~200-500MB RSS, mostly idle):

| Scenario | Checkpoint size (compressed) | Cycle time | Max data loss |
|---|---|---|---|
| LAN, agent idle | ~50 KB | ~80 ms | ~100 ms |
| LAN, agent active | ~500 KB | ~100 ms | ~120 ms |
| 10 Mbps internet, agent idle | ~50 KB | ~120 ms | ~150 ms |
| 10 Mbps internet, agent active | ~500 KB | ~500 ms | ~600 ms |
| Slow link, heavy file I/O | ~5 MB | ~4 s | ~5 s |

CLI agents spend ~90% of their time idle (waiting on API responses). During idle periods, almost no memory changes, so incremental checkpoints are tiny and fast.

If hardware and bandwidth can support it, the tool pushes toward sub-second checkpoint intervals — approaching true seamless migration with near-zero data loss. If it can't, it gracefully backs off to whatever the hardware supports. The user sees the achieved interval in the status output and can make their own tradeoff (faster machine, better network, or accept more data loss).

## Target Workload

This tool is designed for **CLI agent processes**: Claude Code, Codex CLI, GitHub Copilot CLI, Cursor, and similar. These are:

- Single-process or simple process trees (with worker threads)
- Mostly text I/O over a PTY
- Mostly idle (waiting on network API calls)
- ~200-500 MB RSS
- Low memory churn during idle periods
- Dynamically linked against libc (the LD_PRELOAD shim works)
- Already handle network errors gracefully (API connections break and reconnect — but 2pls's relay means they don't have to)

The tool is not designed for GPU workloads, databases, or processes with complex IPC (shared memory segments, Unix domain sockets to local services). It may work for those, but they're not the priority.

## External Connections After Restore

The relay architecture makes this straightforward:

| Scenario | TCP connections survive? | Why |
|---|---|---|
| Any migration with relay | ✅ Yes | Relay holds the real connections; restorer swaps in new sockets via dup2() |
| Relay daemon crashes | ❌ No | Real connections die with the relay; agent reconnects on next API call |
| Direct connections (no shim) | ❌ No | No relay involved; behaves like a normal process migration |

**The relay is the default.** Processes launched through `2pls run` always get the shim. The relay always runs on the standby. TCP survival is the normal case, not a special configuration.

If the user runs `2pls run --pid PID` to attach to an already-running process that wasn't launched with the shim, TCP connections won't survive migration. The agent falls back to its own reconnection logic. This is the degraded path, not the happy path.

## Filesystem

The restored process expects its working directory and files to exist at the same paths on the standby machine. This is the user's responsibility. Practical approaches:

- **Same repo cloned on both machines** (most likely for coding agents — the user already has the repo on their laptop and server)
- **sshfs / NFS mount** of the runner's filesystem on the standby
- **syncthing / mutagen** for live bidirectional sync
- **Accept missing files** — the agent can usually handle "file not found" more gracefully than losing its entire conversation state

The tool does not manage filesystem synchronization. It migrates the process. File access is the user's problem.

## Interface

Single binary: run, standby, restore, check, and status modes.

```
2pls run [OPTIONS] -- COMMAND [ARGS...]
```

Spawn a process (with LD_PRELOAD shim) and continuously checkpoint it. Stream checkpoints to a peer.

```
2pls standby [OPTIONS]
```

Receive checkpoints from a runner. Run the relay daemon. Restore the process locally if the runner dies.

```
2pls restore --from FILE.2pls [--relay HOST:PORT] [--keep-temp]
```

Manually restore a process from a local checkpoint archive. `--relay` tells the restorer which relay endpoint to point recovered TCP sockets at (defaults to `127.0.0.1:4702`). `--keep-temp` preserves the extracted snapshot tree for inspection after restore.

```
2pls check [--pid PID]
```

Compatibility check. Reports: soft-dirty support, thread count, exotic FDs, static linking detection, ptrace permissions, estimated checkpoint size. Run this before committing to continuous checkpointing.

```
2pls status [--socket PATH]
```

Show current state: peer connection, last checkpoint id, snapshot count, generation epoch, and (on the standby) restored pid. The runner and standby each spawn a tiny Unix-socket server under `$XDG_RUNTIME_DIR/2pls/` (or `/tmp/2pls/` when `XDG_RUNTIME_DIR` is unset). Override the socket path with `--socket PATH` or `TWOPLS_STATUS_SOCK=PATH`. If the live server is unreachable, `2pls status` falls back to the on-disk `status.txt` co-located with the socket.

### Options

```
run:
  --peer HOST:PORT        Standby to stream checkpoints to
  --interval SECONDS      Snapshot interval. v1 uses a fixed interval (default: 1 s,
                          capped at 86400 s). Adaptive cycle-time tuning is future work.
  --checkpoint-dir DIR    Local checkpoint storage (default: /var/tmp/2pls/PID)
  --pid PID               Attach to existing process instead of spawning
                          (no LD_PRELOAD shim — TCP connections won't survive)
  --no-relay              Skip the relay/shim (process manages its own connections)
  --chain-depth N         Reserved for incremental snapshot chains; accepted but
                          ignored in v1 (full dumps only).

standby:
  --listen ADDR:PORT      Listen for runner connections (default: 0.0.0.0:4701)
  --restore-dir DIR       Where to store received checkpoints (default:
                          /var/tmp/2pls-standby)
  --auto-restore          Restore automatically when the runner connection drops
  --relay-listen PORT     Port for the local relay daemon (default: 4702)

restore:
  --from FILE.2pls        Snapshot archive to restore from
  --relay HOST:PORT       Relay endpoint to which resumed sockets reconnect
                          (default: 127.0.0.1:4702)
  --keep-temp             Keep the extracted archive directory after restore

check:
  --pid PID               Check an existing process (default: self-check system support)

status:
  --socket PATH           Override status socket path (also via TWOPLS_STATUS_SOCK)
```

### Attach to Existing Process

`2pls run --pid PID --peer HOST:PORT` attaches to a process that's already running — started by [0pty](https://github.com/nickclaw/0pty) (a remote terminal management tool), tmux, or anything else. Since the process wasn't launched with the LD_PRELOAD shim, the relay can't intercept its connections. TCP connections won't survive migration; the agent uses its own reconnection logic. Everything else (memory, registers, FD state, PTY) migrates normally.

## Dependencies

**Build time**: C11 compiler. LZ4 compression of the on-wire snapshot is future work; v1 ships uncompressed snapshots.

**Runtime**: None beyond libc. The checkpoint engine uses only `/proc`, `ptrace`, and standard syscalls. No external binaries, no kernel modules.

**Build artifacts**: `build/2pls` (the main binary) and `build/2pls-preload.so` (the LD_PRELOAD shim). The `run` subcommand locates the shim relative to its own `/proc/self/exe`, so the two artifacts must stay co-located in the same directory.

**Kernel**: Linux ≥5.6 (for `CLONE_NEWTIME` time namespace support) with soft-dirty page tracking (`CONFIG_MEM_SOFT_DIRTY=y`, standard on most distros). If soft-dirty tracking is unavailable, 2pls falls back to full checkpoints every cycle (with a warning about increased size and bandwidth).

**Permissions**: When spawning a new process (`2pls run -- command`), no elevated privileges are needed — Yama `ptrace_scope=1` (the default) allows parents to ptrace their children. Root or `CAP_SYS_PTRACE` is only required for `--pid` mode (attaching to an existing process). `CAP_SYS_ADMIN` is only required for PID namespace creation and `ns_last_pid` — optional features.

## Platform Support

| Platform | Role | Status |
|---|---|---|
| Linux (native) | Runner or standby | Primary target |
| WSL2 (Windows) | Standby | Likely works. `CONFIG_MEM_SOFT_DIRTY` may or may not be enabled in Microsoft's kernel fork — test with `cat /proc/self/pagemap`. Falls back to full checkpoints if unavailable. |
| macOS | Standby | Via Linux VM (Lima, Colima). Lower priority. |

The runner must be Linux — ptrace and `/proc` are Linux-specific. The standby also needs a Linux kernel.

## Transport Protocol

TCP connection between runner and standby. Handshake on connect establishes protocol version and generation epoch. Subsequent messages use a simple framed format:

```
[4 bytes]  frame length (big-endian, includes 1-byte type)
[1 byte]   message type
[N bytes]  payload (frame_length - 1 bytes)
```

Receivers must reject frames whose declared length exceeds 4 MiB (cap defined as `TWOPLS_MAX_FRAME_PAYLOAD` in `include/2pls/transport.h`) to bound memory consumption.

Message types (numeric values in `enum twopls_frame_type`):

| Type | Value | Direction | Purpose | Status |
|---|---|---|---|---|
| HELLO | 1 | Both | Handshake: protocol version, relay port, generation epoch | Implemented |
| SNAPSHOT_BEGIN | 2 | Runner → Standby | Start of a full snapshot. Payload carries `id=`, `size=` (text key=value lines). | Implemented |
| SNAPSHOT_CHUNK | 3 | Runner → Standby | A chunk of snapshot bytes. Payload is `[8-byte big-endian offset][data bytes]`. Chunks ≤256 KB. | Implemented |
| SNAPSHOT_END | 4 | Runner → Standby | Snapshot fully transferred. Payload is the snapshot id. | Implemented |
| ACK | 5 | Standby → Runner | Snapshot received, fsynced, and atomically renamed to `latest.2pls`. | Implemented |
| NACK | 6 | Standby → Runner | Snapshot rejected (parse, write, or finalize failure). Connection is closed; runner reconnects. | Implemented |
| HEARTBEAT | 7 | Both | Liveness check. Currently echoed by the standby; the runner does not actively probe. | Implemented (echo only) |
| MIGRATE | reserved | Runner → Standby | Graceful migration trigger. | Reserved (not implemented) |
| MIGRATE_ACK | reserved | Standby → Runner | Graceful migration completed. | Reserved (not implemented) |
| STATUS | reserved | Standby → Runner | Peer-side disk/RAM/relay state for adaptive interval tuning. | Reserved (not implemented) |

Heartbeat-based timeout, adaptive intervals, and graceful migration are documented above as goals; the current implementation relies on TCP disconnect (runner's connection drops) as the dead-runner signal. See the README for the current end-to-end behavior.

### Relay Protocol

The shim establishes a separate TCP connection to the relay daemon for every proxied socket. There is one relay TCP session per proxied process socket — multiplexing multiple proxied sockets over a single relay stream is **future work**; v1 keeps the design simple and uses a session-per-socket model.

Each relay session opens with a packed handshake header (see `include/2pls/relay_proto.h`):

```
struct twopls_relay_header {
    char     magic[8];        // "2PLSRLY\0"
    uint8_t  version;         // TWOPLS_RELAY_PROTOCOL_VERSION (1)
    uint8_t  mode;            // OPEN (1) or RESUME (2)
    uint16_t family_be;       // sockaddr family, big-endian
    uint16_t addr_len_be;     // length of address payload, big-endian
    char     session_id[32];  // hex-encoded random 16-byte session id
};
```

After the header the shim writes the raw `sockaddr` bytes of the original destination (length given by `addr_len_be`, capped at `sizeof(struct sockaddr_storage)`). The relay replies with a single status byte (`0` = success, non-zero = failure).

| Mode | Direction | Purpose |
|---|---|---|
| OPEN | Shim → Relay | New proxied connection. Relay opens the real TCP+TLS-bearing socket to the destination. |
| RESUME | Restorer → Relay | After restore, the new process reconnects with the saved session id; the relay rebinds the existing external socket to this new shim fd. |

Once the handshake completes, the relay daemon pipes bytes verbatim between the shim socket and the upstream socket — no further framing. Reads on a detached session are buffered up to 1 MiB; if a client fails to resume within ~30 s the relay tears the session down.

DNS resolution: the shim performs DNS using libc inside the target process, so the relay receives a fully resolved `sockaddr`. The relay does not resolve names.

## Security

The checkpoint stream contains raw process memory — API keys, tokens, conversation history, file contents. This is the sensitive channel.

The relay stream carries API traffic that is already TLS-encrypted by the application (Node.js/Python does TLS in userspace; the shim intercepts below the TLS layer). The relay sees only encrypted bytes. This is a security advantage of the byte-proxy design — the relay never has access to plaintext API traffic.

**The checkpoint stream must be encrypted in transit.** 2pls does not implement its own encryption. Run it over:

- **Tailscale** (recommended — encrypted, authenticated, handles IP mobility)
- **WireGuard**
- **SSH tunnel**
- **A trusted LAN you control**

Do not run 2pls over the open internet without a tunnel.

## Constraints and Non-Goals

- **Not a terminal multiplexer.** 2pls does not manage windows, panes, or sessions. Use [0pty](https://github.com/nickclaw/0pty) or tmux for that.
- **Not a filesystem sync tool.** The user is responsible for having the working directory available on the standby machine.
- **Not a general-purpose checkpoint tool.** It handles the process states that CLI agents produce. Exotic FD types (inotify watches, fanotify, io_uring rings, eBPF maps) are not supported. If a process uses them, checkpoint will warn and skip them — but skipping stateful FDs may break correctness. `2pls check` reports these before you commit.
- **Not encrypted.** Bring your own tunnel for the checkpoint stream.
- **Linux only.** ptrace and `/proc` are Linux-specific.
- **Single process tree.** Checkpoints one process (and its children/threads). Not designed for checkpointing multiple unrelated processes.
- **LD_PRELOAD limitations.** Statically linked binaries or processes that make raw syscalls (bypassing libc) won't be intercepted by the shim. This includes Go binaries, which emit raw `syscall` instructions — tools like `gh` bypass the relay. Their TCP connections won't survive migration; they fall back to their own reconnection logic. Go tools must be compiled with `CGO_ENABLED=1` for shim coverage. This limitation does not affect the primary target (Node.js and Python agents, which dynamically link libc).

## Success Criteria

1. `2pls run -- bash` + `2pls standby` on two machines. Kill the runner. Bash continues on the standby with shell variables, history, and working directory intact.
2. Same test with `claude --resume`. Kill the runner. Claude continues on the standby with full conversation context. TCP connections to the API survive via relay — no reconnection needed, no error in the agent's output.
3. Checkpoint interval ≤1s on a LAN with a typical CLI agent.
4. Graceful migration with zero data loss and zero broken connections.
5. Total recovery time from unplanned crash: <3s (detection + restore).
6. Zero runtime dependencies beyond libc (LZ4 vendored).

## Future Considerations

Things that don't need to be in v1 but are worth tracking:

- **Pre-checkpoint hooks.** `--pre-checkpoint-hook "git add -A && git commit -m '2pls-sync'"` to keep filesystem state in lockstep with process state. Useful for agents that write files between checkpoints.
- **Shadow memory merging.** The standby could merge incrementals into a single memory image in the background as they arrive, making restore a single mmap rather than replaying a chain. Good optimization for recovery time.
- **Config file.** With 10+ flags across subcommands, a `~/.config/2pls/config.toml` would improve ergonomics for persistent setups.
- **Multiple simultaneous processes.** Per-process state tracking on the standby (separate relay instances or channel demux). Currently out of scope.
- **Relay redundancy.** The relay is a single point of failure for external connections. Relay state checkpointing or graceful restart could prevent connection loss if the relay crashes independently.
- **Transport authentication.** A pre-shared key or token-based handshake for the transport protocol, independent of the tunnel. Defense-in-depth against rogue connections.
- **Bandwidth throttling.** `--max-bandwidth` for metered connections. The adaptive interval partially handles this, but an explicit cap would be cleaner.
- **Checkpoint retention policy.** Configurable retention: keep last N full checkpoints, delete incrementals older than X. Currently, old chains are discarded when a new full dump starts.
- **`seccomp-bpf` fallback for Go binaries.** Intercept `connect()` at the kernel level via seccomp, bypassing LD_PRELOAD entirely. Would cover Go, Rust (if statically linked), and any other raw-syscall binary.
- **Restore validation.** After restore, verify the process is actually running (didn't immediately crash), FDs are valid, PTY responds. Report success/failure before declaring the restore complete.
- **`io_uring` awareness.** If Node.js or Python runtimes adopt `io_uring` for their event loops, the shim and checkpoint engine will need updates. Currently listed as unsupported.
- **IPv6.** All address parsing should handle `[::1]:PORT` notation. Not a blocker for v1 (Tailscale abstracts this) but worth adding.
- **Checkpoint encryption at rest.** Checkpoints contain raw memory (API keys, tokens). On-disk encryption via `--encrypt-at-rest` with a key file. For v1, users can rely on dm-crypt/LUKS.
- **Mount namespace for PTY isolation.** Launch the target in a dedicated mount namespace with a fresh `devpts` instance so the PTY is always `/dev/pts/0`. Eliminates PTY number collisions on the standby. Currently, `openpty()` allocates the next available number.
- **Relay-side buffering and ACK coordination.** For stronger guarantees on in-flight data survival, the relay could hold outbound data until it's covered by a checkpoint, and replay inbound data after restore. Adds complexity but eliminates the in-flight data loss window.
