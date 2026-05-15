# 2pls — Dual Process Life Support

## Problem

Long-running CLI processes (coding agents, REPLs, debug sessions) die when the machine they're running on goes down. The process state — conversation history, in-memory context, debug state — is lost. Some tools have `--resume` flags that recover from saved files, but that recovery is incomplete and slow. The actual process, with its full memory state, is gone.

There is no simple tool that lets you move a running process from one Linux machine to another, or that keeps a backup of a running process ready to restore on a second machine.

## Goal

A tool that continuously mirrors a running process's state to a peer machine. If the process's host goes down, the peer restores the process locally and it keeps running — same memory, same state, same everything. The user reconnects and continues where they left off.

## Design Principle: Build Purpose-Built

2pls is built from raw Linux kernel primitives, not layered on top of existing checkpoint/restore frameworks (CRIU, DMTCP, etc.). Those tools are general-purpose — they handle every possible Linux process state, every exotic file descriptor type, every namespace configuration. That generality costs ~200K lines of C and drags in root requirements, kernel config flags, and architectural constraints that don't fit this use case.

CLI coding agents are simple processes: some memory mappings, a PTY, a few TCP sockets, a few open files. The Linux kernel exposes everything needed to checkpoint and restore them directly — `ptrace`, `/proc`, `process_vm_readv()`, soft-dirty page tracking. A purpose-built tool that handles only what coding agents need is smaller, simpler, has fewer dependencies, and can make architectural choices (like the TCP relay) that general-purpose tools can't.

Use existing tools as inspiration. Read their source to understand the primitives. Then build exactly what you need.

## Architecture

Three components in a single binary, plus an LD_PRELOAD shim:

```
┌─────────── Runner ───────────┐       ┌─────────── Standby ──────────┐
│                              │       │                              │
│  ┌─────────┐   ┌──────────┐ │       │ ┌──────────┐  ┌───────────┐ │
│  │ Target  │──▶│ Preload  │ │       │ │ Relay    │  │ Restorer  │ │
│  │ Process │   │ Shim     │─┼───────┼▶│ Daemon   │  │ (standby) │ │
│  └─────────┘   └──────────┘ │       │ └──────────┘  └───────────┘ │
│       │                     │       │       │                     │
│  ┌────┴──────┐              │       │  ┌────┴──────┐              │
│  │Checkpoint │──────────────┼──TCP──┼▶│ Receiver  │              │
│  │  Engine   │              │       │ │ + Store   │              │
│  └───────────┘              │       │ └───────────┘              │
└──────────────────────────────┘       └──────────────────────────────┘
```

### The Checkpoint Engine

Captures process state using kernel interfaces directly:

| What | How |
|---|---|
| Freeze process | `ptrace(PTRACE_SEIZE)` + `ptrace(PTRACE_INTERRUPT)` |
| Register state | `ptrace(PTRACE_GETREGS)`, `ptrace(PTRACE_GETFPREGS)` |
| Memory layout | `/proc/PID/maps` |
| Memory contents | `process_vm_readv()` (bulk, fast, no context switches per page) |
| Dirty page tracking | `/proc/PID/clear_refs` (write `4` to reset soft-dirty), `/proc/PID/pagemap` (read soft-dirty bits) |
| File descriptors | `/proc/PID/fd/`, `/proc/PID/fdinfo/` |
| Signal state | `ptrace(PTRACE_GETSIGINFO)`, `/proc/PID/status` |
| Unfreeze process | `ptrace(PTRACE_CONT)` |

First checkpoint: full dump of all memory pages + metadata. Subsequent checkpoints: only pages with the soft-dirty bit set since the last `clear_refs`.

Requires `CAP_SYS_PTRACE` (or root). No kernel modules, no `CONFIG_CHECKPOINT_RESTORE`, no CRIU.

### The TCP Relay

This is what makes seamless TCP survival possible without kernel-level socket surgery.

**Problem**: When a process migrates, its TCP connections die. The remote server (api.anthropic.com) was talking to an IP that no longer has the process. Reconstructing TCP state (sequence numbers, TLS session keys) from a memory dump is fragile and conflicts with continuous checkpointing.

**Solution**: The process never holds the real TCP connections. A relay daemon does.

```
Target Process                    Relay Daemon
    │                                 │
    ├── connect("api.anthropic.com")  │
    │   ↓ intercepted by shim        │
    │   ↓ redirected to relay        │
    │   ├──── Unix socket ───────────▶│
    │                                 ├── real TCP+TLS to api.anthropic.com
    │                                 │
    ├── send(data) ──────────────────▶├── forward to API
    │◀─────────────────── recv(data)──┤◀── response from API
```

The relay daemon runs on the **standby machine** from the start. The runner's shim connects to it over the network (Tailscale, LAN, whatever). All real external TCP+TLS sessions live on the standby.

When the runner dies:

1. The process restores on the standby
2. The restored process's Unix socket FDs are dead
3. The shim detects the dead sockets and reconnects to the relay — which is now on localhost
4. The relay still holds the live TCP+TLS connections
5. From the API server's perspective, **nothing happened**

No IP change issues. No TCP state reconstruction. No TLS renegotiation. The connection ownership was separated from the process from the start.

### The LD_PRELOAD Shim

A shared library injected into the target process via `LD_PRELOAD`. Intercepts:

| Syscall | Action |
|---|---|
| `connect()` | If destination is external (not loopback/unix), redirect to relay via Unix domain socket. Pass original destination as metadata so relay knows where to connect. |
| `send()` / `write()` | On proxied FDs, forward through relay socket |
| `recv()` / `read()` | On proxied FDs, read from relay socket |
| `close()` | On proxied FDs, notify relay to tear down the real connection |
| `poll()` / `select()` / `epoll_ctl()` | On proxied FDs, substitute the relay socket FD |
| `getpeername()` | On proxied FDs, return the original destination address |

The shim maintains a mapping of `fake FD → relay socket FD → original destination`. On restore, it detects dead relay sockets (first `send()` or `poll()` returns error) and transparently reconnects to the local relay, re-establishing the mapping.

The shim is small — a few hundred lines of C. It only intercepts network calls; everything else passes through to libc unmodified.

### The Restorer

Rebuilds the process from a checkpoint:

1. **Create process**: `fork()` + set up the process to become the restored target
2. **Memory mappings**: Parse the saved `/proc/PID/maps` snapshot. For each mapping, call `mmap(MAP_FIXED, ...)` with the correct address, size, permissions, and flags (anonymous vs file-backed, private vs shared)
3. **Memory contents**: Write saved pages into the mappings via `process_vm_writev()` or direct write to `/proc/PID/mem`
4. **File descriptors**: Re-open files at the same FD numbers with the same positions and flags. Re-create the PTY. Reconnect to the relay daemon.
5. **Signal state**: Restore signal handlers and masks
6. **Registers**: `ptrace(PTRACE_SETREGS)`, `ptrace(PTRACE_SETFPREGS)`
7. **Resume**: `ptrace(PTRACE_DETACH)` — the process runs

**Incremental restore**: When restoring from a chain of incrementals, apply the full dump first, then overlay each incremental's dirty pages in order. The memory state converges to the exact state at the last checkpoint.

**PID handling**: Restore into a PID namespace to avoid conflicts with existing processes on the standby. Write to `/proc/sys/kernel/ns_last_pid` to get the desired PID within the namespace if needed for process-tree consistency.

## How It Works

Two Linux machines. One runs the process (the **runner**). The other holds a copy of the process state (the **standby**). If the runner dies, the standby becomes the runner.

### Normal Operation

1. The runner spawns the target process with the LD_PRELOAD shim (or attaches to an existing PID)
2. The relay daemon starts on the standby, listening for proxied connections from the shim
3. The checkpoint engine periodically freezes the process, reads dirty pages, grabs register/FD state, unfreezes
4. Each checkpoint is compressed (LZ4) and streamed to the standby over TCP
5. The standby stores checkpoints on local disk (or tmpfs for speed)
6. The target process keeps running normally. The checkpoint briefly freezes it (~1-5ms for ptrace seize + dirty page read) then unfreezes. This is invisible for typical CLI workloads.

### Runner Goes Down (unplanned)

1. The standby detects the runner is gone (TCP heartbeat timeout, ~1.5s)
2. The restorer rebuilds the process from the latest checkpoint
3. The shim in the restored process reconnects to the local relay daemon
4. External TCP+TLS connections survive — the relay held them the whole time
5. The process resumes with full state intact
6. The user gets a message: `"runner lost — restored from checkpoint (Xms old)"`
7. Any work between the last checkpoint and the crash is lost (bounded by the checkpoint interval)

### Graceful Migration (planned)

1. The user triggers migration (e.g., before a server reboot)
2. The checkpoint engine takes a final checkpoint and streams it to the standby
3. The runner stops the process
4. The standby restores the process
5. Zero data loss — the final checkpoint captures the exact state at migration

### Migrating Back

When the original runner comes back online, start it in standby mode pointed at the current runner. The roles reverse. Trigger a graceful migration to move the process back.

## Checkpoint Interval

The interval between checkpoints determines the maximum data loss on an unplanned crash. The tool does not use a fixed interval. It measures the system and checkpoints as fast as the hardware allows:

- **Measure**: time to checkpoint (ptrace freeze + dirty page read), compressed checkpoint size, bandwidth to peer, peer's available disk/RAM
- **Calculate**: minimum cycle time = checkpoint time + transfer time
- **Set interval**: cycle time + 20% headroom, floored at 100ms
- **Chain management**: After 20 incremental checkpoints, take a new full dump and reset the chain. This bounds restore time (never more than 20 incrementals to replay) while keeping individual checkpoints small.

What this means in practice for CLI agents (~200-500MB RSS, mostly idle):

| Scenario | Checkpoint size (compressed) | Cycle time | Max data loss |
|---|---|---|---|
| LAN, agent idle | ~50 KB | ~55 ms | ~100 ms |
| LAN, agent active | ~500 KB | ~60 ms | ~100 ms |
| 10 Mbps internet, agent idle | ~50 KB | ~90 ms | ~100 ms |
| 10 Mbps internet, agent active | ~500 KB | ~500 ms | ~500 ms |
| Slow link, heavy file I/O | ~5 MB | ~4 s | ~5 s |

CLI agents spend ~90% of their time idle (waiting on API responses). During idle periods, almost no memory changes, so incremental checkpoints are tiny and fast.

If hardware and bandwidth can support it, the tool pushes toward sub-second checkpoint intervals — approaching true seamless migration with near-zero data loss. If it can't, it gracefully backs off to whatever the hardware supports. The user sees the achieved interval in the status output and can make their own tradeoff (faster machine, better network, or accept more data loss).

## Target Workload

This tool is designed for **CLI agent processes**: Claude Code, Codex CLI, GitHub Copilot CLI, Cursor, and similar. These are:

- Single-process or simple process trees
- Mostly text I/O over a PTY
- Mostly idle (waiting on network API calls)
- ~200-500 MB RSS
- Low memory churn during idle periods
- Standard libc calls (the LD_PRELOAD shim works)
- Already handle network errors gracefully (API connections break and reconnect — but 2pls's relay means they don't have to)

The tool is not designed for GPU workloads, databases, or processes with complex IPC (shared memory segments, Unix domain sockets to local services). It may work for those, but they're not the priority.

## External Connections After Restore

The relay architecture makes this straightforward:

| Scenario | TCP connections survive? | Why |
|---|---|---|
| Any migration with relay | ✅ Yes | Relay holds the real connections; process reconnects to relay |
| Relay daemon crashes | ❌ No | Real connections die with the relay; agent reconnects on next API call |
| Direct connections (no shim) | ❌ No | No relay involved; behaves like a normal process migration |

**The relay is the default.** Processes launched through `2pls run` always get the shim. The relay always runs on the standby. TCP survival is the normal case, not a special configuration.

If the user runs `2pls run --pid PID` to attach to an already-running process that wasn't launched with the shim, TCP connections won't survive migration. The agent falls back to its own reconnection logic. This is the degraded path, not the happy path.

## Filesystem

The restored process expects its working directory and files to exist at the same paths on the standby machine. This is the user's responsibility. Practical approaches:

- **Same repo cloned on both machines** (most likely for coding agents — the user already has the repo on their laptop and server)
- **sshfs / NFS mount** of the runner's filesystem on the standby
- **Accept missing files** — the agent can usually handle "file not found" more gracefully than losing its entire conversation state

The tool does not manage filesystem synchronization. It migrates the process. File access is the user's problem.

## Interface

Single binary, two primary modes plus status and restore:

```
2pls run [OPTIONS] -- COMMAND [ARGS...]
```

Spawn a process (with LD_PRELOAD shim) and continuously checkpoint it. Stream checkpoints to a peer.

```
2pls standby [OPTIONS]
```

Receive checkpoints from a runner. Run the relay daemon. Restore the process locally if the runner dies.

```
2pls restore --from DIR
```

Manually restore a process from a local checkpoint directory.

```
2pls status
```

Show current state: checkpoint interval, chain depth, peer connection, last checkpoint age, bandwidth usage, relay connections.

### Options

```
run:
  --peer HOST:PORT        Standby to stream checkpoints to
  --interval SECONDS      Override adaptive interval (0 = fully adaptive)
  --compress lz4|zstd     Compression algorithm (default: lz4)
  --checkpoint-dir DIR    Local checkpoint storage (default: /tmp/2pls/PID)
  --pid PID               Attach to existing process instead of spawning
                          (no LD_PRELOAD shim — TCP connections won't survive)
  --no-relay              Skip the relay/shim (process manages its own connections)
  --chain-depth N         Max incremental checkpoints before new full dump (default: 20)

standby:
  --listen ADDR:PORT      Listen for runner connections
  --restore-dir DIR       Where to store received checkpoints
  --auto-restore          Restore automatically on runner death (vs. prompt/manual)
  --relay-listen PORT     Port for relay daemon (default: auto)

restore:
  --from DIR              Checkpoint directory to restore from

status:
  (no options — reads state from running 2pls instance)
```

### Attach to Existing Process

`2pls run --pid PID --peer HOST:PORT` attaches to a process that's already running — started by 0pty, tmux, or anything else. Since the process wasn't launched with the LD_PRELOAD shim, the relay can't intercept its connections. TCP connections won't survive migration; the agent uses its own reconnection logic. Everything else (memory, registers, FD state, PTY) migrates normally.

## Dependencies

**Build time**: C11 compiler, `liblz4-dev`

**Runtime**: None beyond libc. The checkpoint engine uses only `/proc`, `ptrace`, and standard syscalls. No external binaries, no kernel modules.

**Kernel**: Linux ≥3.18 with soft-dirty page tracking (standard on all modern distros, enabled by default). No `CONFIG_CHECKPOINT_RESTORE` needed — that's a CRIU requirement, not ours.

**Permissions**: `CAP_SYS_PTRACE` + `CAP_SYS_ADMIN` (for ptrace and `/proc/PID/mem` access) or root.

## Platform Support

| Platform | Role | Status |
|---|---|---|
| Linux (native) | Runner or standby | Primary target |
| WSL2 (Windows) | Standby | Should work — no special kernel config needed. Soft-dirty tracking requires ≥3.18 kernel (WSL2 ships 5.15+). Needs validation. |
| macOS | Standby | Via Linux VM (Lima, Colima). Lower priority. |

The runner must be Linux — ptrace and `/proc` are Linux-specific. The standby also needs a Linux kernel.

## Transport Protocol

TCP connection between runner and standby. Simple framed messages:

```
[1 byte]   protocol version (currently 1)
[4 bytes]  frame length (big-endian)
[1 byte]   message type
[N bytes]  payload
```

Message types:

| Type | Direction | Purpose |
|---|---|---|
| CHECKPOINT_FULL | Runner → Standby | Full checkpoint (memory + metadata) |
| CHECKPOINT_INCR | Runner → Standby | Incremental (dirty pages + metadata) |
| ACK | Standby → Runner | Checkpoint received and stored |
| STATUS | Standby → Runner | Disk free, RAM free, relay state |
| HEARTBEAT | Both | Liveness check |
| MIGRATE | Runner → Standby | Final checkpoint — take over the process |
| MIGRATE_ACK | Standby → Runner | Restored successfully |

Heartbeat interval: 500ms. Runner declared dead after 3 missed heartbeats (1.5s).

### Relay Protocol

Separate TCP connection (or Tailscale) between the runner's shim and the standby's relay daemon. Simple multiplexed channel:

```
[4 bytes]  channel ID (one per proxied connection)
[1 byte]   message type (CONNECT, DATA, CLOSE, ERROR)
[4 bytes]  payload length
[N bytes]  payload
```

CONNECT carries the original destination (host:port). The relay opens the real TCP connection. DATA shuttles bytes both ways. CLOSE tears down one channel. Multiple proxied connections share one relay TCP stream, multiplexed by channel ID.

## Security

The checkpoint stream contains raw process memory — API keys, tokens, conversation history, file contents. The relay stream carries API traffic in cleartext (the TLS termination happens at the relay, not in the tunnel between shim and relay).

**This traffic must be encrypted in transit.** 2pls does not implement its own encryption. Run it over:

- **Tailscale** (recommended — encrypted, authenticated, handles IP mobility)
- **WireGuard**
- **SSH tunnel**
- **A trusted LAN you control**

Do not run 2pls over the open internet without a tunnel. Same security model as 0pty.

## Constraints and Non-Goals

- **Not a terminal multiplexer.** 2pls does not manage windows, panes, or sessions. Use 0pty or tmux for that.
- **Not a filesystem sync tool.** The user is responsible for having the working directory available on the standby machine.
- **Not a general-purpose checkpoint tool.** It handles the process states that CLI agents produce. Exotic FD types (inotify watches, fanotify, io_uring rings, eBPF maps) are not supported. If a process uses them, checkpoint will warn and skip them.
- **Not encrypted.** Bring your own tunnel.
- **Linux only.** ptrace and `/proc` are Linux-specific.
- **Requires elevated privileges.** ptrace needs `CAP_SYS_PTRACE`. No way around this — you're reading another process's memory.
- **Single process tree.** Checkpoints one process (and its children). Not designed for checkpointing multiple unrelated processes.
- **LD_PRELOAD limitations.** Statically linked binaries or processes that make raw syscalls (bypassing libc) won't be intercepted by the shim. TCP connections for those processes won't survive migration. This doesn't affect any known coding agent CLI tool (they all dynamically link libc).

## Success Criteria

1. `2pls run -- bash` + `2pls standby` on two machines. Kill the runner. Bash continues on the standby with shell variables, history, and working directory intact.
2. Same test with `claude --resume`. Kill the runner. Claude continues on the standby with full conversation context. TCP connections to the API survive via relay — no reconnection needed, no error in the agent's output.
3. Checkpoint interval ≤1s on a LAN with a typical CLI agent.
4. Graceful migration with zero data loss and zero broken connections.
5. Total recovery time from unplanned crash: <3s (detection + restore).
6. Zero runtime dependencies beyond libc.
