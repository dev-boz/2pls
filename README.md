# 2pls

`2pls` is a Linux-only C11 implementation of the core architecture in `SPEC.md`: checkpoint a running process, replicate full snapshots to a standby, proxy outbound TCP sessions through a relay, and restore the latest checkpoint after the runner disappears.

## Current supported path

- `2pls check` inspects a target and reports restore blockers.
- `2pls run -- COMMAND ...` launches or attaches to a target, captures full `.2pls` archives, and streams them to a standby peer.
- `2pls standby` stores snapshots, runs the relay daemon, and can auto-restore `latest.2pls`.
- `2pls restore --from FILE.2pls` rebuilds supported processes from an archive.
- `2pls status` reads runner or standby state from the status socket or state file, including the current `generation_epoch`.
- `build/2pls-preload.so` intercepts outbound `connect()` / `getpeername()` so restored clients can resume relay-backed TCP sessions.

Validated flows:

- restore of a simple single-threaded C process from a checkpoint archive
- restore of a multi-threaded pthread workload, with the restored worker thread continuing to mutate shared state
- restore of a multi-threaded `epoll` + `eventfd` workload, with the restored event loop continuing to wake and drain events
- standby auto-restore after runner loss
- outbound TCP client survival across failover, with the restored client staying on the original server-side connection

Checkpoint archives contain:

- raw `/proc` metadata (`maps`, `status`, `cmdline`, `environ`)
- per-thread register and floating-point register dumps
- FD metadata and PTY attributes
- readable memory regions
- optional relay socket session metadata

## Limitations

- Linux `x86_64` only
- process-tree restore is still limited to a single process (threads inside that process are supported)
- child-process trees are not restored
- supported FDs currently include regular files, directories, tty-like stdio, deleted-file payloads restored via `memfd`, direct `memfd` payloads, `eventfd`, `epoll`, and relay-backed sockets
- pipes, signalfd, timerfd, generic anon_inode FDs, and similar kernel objects are still rejected
- writable shared file mappings are not restored safely yet
- read-only shared file mappings require the same files to exist on the restore host
- multi-thread restore currently targets pthread-style thread groups in one address space; it restores thread registers, TLS (`fs_base`), signal masks, `clear_child_tid`, and robust futex list pointers, but does not yet rebuild child process trees
- restored tasks resume as a reconstructed `2pls` vessel rather than fully rewriting `comm`/`exe`
- incremental checkpoints and checkpoint chain compaction are still out of scope; every cycle ships a full snapshot
- LZ4 compression of the on-wire snapshot is not implemented yet — snapshots are streamed uncompressed
- no `CLONE_NEWTIME` / monotonic clock restoration yet; CLI agents that depend on absolute `CLOCK_MONOTONIC` values will see a jump on restore
- no graceful `MIGRATE` / `MIGRATE_ACK` flow; planned migrations rely on the unplanned-failover path
- adaptive checkpoint cadence is not implemented; `--interval` is a fixed value (default 1 s, cap 86 400 s)
- the relay uses one TCP session per proxied process socket rather than the spec's eventual multiplexed channel design
- control-plane generation epochs are now persisted on the standby and exposed in status; a runner that reconnects to a standby with a newer epoch stops its local target instead of continuing a stale copy
- the receiver caps incoming frames at 4 MiB (`TWOPLS_MAX_FRAME_PAYLOAD`); larger frames are rejected to avoid runaway allocations

## Build

```sh
make
```

Build artifacts:

- `build/2pls`
- `build/2pls-preload.so`

The two artifacts must stay co-located. `2pls run` locates the preload shim relative to its own `/proc/self/exe` and exports it via `LD_PRELOAD` to the spawned target.

## Quick start

Start a standby with relay and auto-restore:

```sh
build/2pls standby --listen 0.0.0.0:4701 --relay-listen 4702 --restore-dir /tmp/2pls-standby --auto-restore
```

Run a target under checkpointing:

```sh
build/2pls run --peer 127.0.0.1:4701 --interval 1 -- bash
```

Inspect status:

```sh
build/2pls status
build/2pls status --socket /tmp/2pls/status.sock
```

Restore manually from an archive:

```sh
build/2pls restore --from /tmp/2pls-standby/latest.2pls --relay 127.0.0.1:4702
```

Use `TWOPLS_STATUS_SOCK=/path/to/status.sock` when you want runner and standby instances to publish status to different sockets.
