# 2pls Spec Review

Full review of SPEC.md. Organized as: issues that could break the design, things the spec doesn't cover that it should, and nitpicks.

---

## Critical Issues

### 1. The shim intercepts libc functions, not syscalls — but the diagram says "Unix socket"

The spec says the shim redirects connections "via Unix domain socket" (line 73), but the relay daemon runs on the **standby machine** (line 80). A Unix domain socket can't cross machines. The shim-to-relay connection during normal operation must be a TCP (or Tailscale) connection to the standby, not a Unix socket.

The Unix socket path only works **after** migration, when the restored process reconnects to the relay on localhost.

**The spec needs to clarify the shim-to-relay transport during normal operation.** It's TCP/Tailscale to the standby, not a Unix socket. The diagram at lines 67-78 is misleading.

This also has a checkpointing implication: the shim holds TCP sockets to the relay. Those sockets are in the process's fd table and will be captured by the checkpoint engine. On restore, those fds are dead (the runner's TCP connection to the relay is gone). The shim detects this and reconnects — but the spec should explicitly state that the shim's **own** relay connections are NOT preserved across migration. Only the relay's connections to external APIs survive.

### 2. The ~1-5ms freeze time estimate is too optimistic

The spec claims "~1-5ms for ptrace seize + dirty page read" (line 136). This breaks down as:

| Operation | Realistic time |
|---|---|
| `PTRACE_INTERRUPT` (freeze) | <1 ms |
| Read `/proc/PID/pagemap` for soft-dirty scan | **5-50 ms** for 200-500 MB virtual address space |
| `process_vm_readv()` for dirty pages | ~0.1-1 ms per MB of dirty data |
| Read `/proc/PID/maps` | <1 ms |
| `PTRACE_GETREGS` / `PTRACE_GETFPREGS` | <1 ms |
| Read `/proc/PID/fd/*` + `/proc/PID/fdinfo/*` | 1-5 ms (readdir + read per fd) |
| `PTRACE_CONT` (unfreeze) | <1 ms |

**The pagemap scan is the bottleneck.** `/proc/PID/pagemap` is an 8-byte entry per page (4 KB). For a 500 MB address space, that's ~128K entries = ~1 MB of pagemap data to read and scan for soft-dirty bits. Sequential read from procfs is not instant — expect 5-50ms depending on kernel overhead and address space fragmentation.

A more realistic freeze time for a 300-500 MB CLI agent is **10-60ms**, not 1-5ms. This doesn't change the viability — it's still invisible during API waits — but the spec should be honest about it. The checkpoint interval table (lines 171-177) may need to be adjusted too, though the bottleneck there is probably transfer time, not freeze time.

**Suggestion**: Benchmark this early with a real Claude Code process. The pagemap scan time is the key number.

### 3. File-backed memory mappings are under-specified

The restorer (line 114) says "for each mapping, call `mmap(MAP_FIXED, ...)` with the correct address, size, permissions, and flags (anonymous vs file-backed, private vs shared)."

For file-backed mappings (shared libraries, the agent's binary, data files), the file must exist **at the same path** on the standby machine for `mmap()` to succeed. This is a bigger constraint than the spec acknowledges in the Filesystem section (lines 211-219), which only talks about the working directory.

Specifically:
- `/usr/lib/x86_64-linux-gnu/libc.so.6` — libc must be the same version
- `/usr/lib/x86_64-linux-gnu/libnode.so` — Node.js (for Claude Code) must be the same version
- The agent's binary itself — must exist at the same path

If the standby has a different libc version or the agent was installed to a different path, `mmap()` with `MAP_FIXED` will map a **different** file into the same address range. The process will crash immediately when it executes code from the wrong library version.

**The spec should either:**
- Require identical OS/library versions on both machines (most realistic — "run the same distro, same packages")
- Save file-backed mapping contents in the checkpoint too (wastes space but avoids the dependency), at least for private file-backed mappings where the process may have modified the pages

For private file-backed mappings (which includes most library `.text` sections after relocation), the process may have modified the mapped pages. Those modified pages will show up as dirty and be captured. Unmodified pages won't — and if the standby has a different file, restoring those clean pages from the wrong file will corrupt the process.

### 4. Multi-threaded process support is not addressed

The spec says "Single-process or simple process trees" (line 187), but Claude Code is a Node.js application. Node.js uses worker threads (libuv thread pool) for I/O. That means:

- Multiple threads with independent register states
- Thread-local storage (TLS, the threading kind, not the crypto kind)
- Per-thread signal masks
- `futex` state for mutexes/condition variables

The checkpoint engine needs to:
1. Freeze ALL threads (list via `/proc/PID/task/`)
2. Get registers for EACH thread (`PTRACE_GETREGS` on each TID)
3. Restore all threads with the correct register state

The restorer needs to recreate the threads. This is one of the harder parts of process checkpoint/restore — you can't just `pthread_create()` because the restored threads need specific TIDs and stack addresses.

**This needs a section in the spec.** Multi-threaded support is not optional for the target workload. CRIU uses `clone3()` with `CLONE_CHILD_SETTID` and specific stack setups to recreate threads with the right TIDs. The spec should acknowledge this complexity.

### 5. Shim and `epoll` — the hardest interception

The spec lists `epoll_ctl()` in the shim's interception table (line 102). This is the hard one. Node.js (and most event-loop-based agents) uses `epoll` as its I/O multiplexer. The shim needs to:

1. Intercept `epoll_create()` to know which epoll FDs exist
2. Intercept `epoll_ctl(EPOLL_CTL_ADD)` to track which FDs are registered
3. When a proxied FD is registered, substitute the relay socket FD
4. Intercept `epoll_wait()` to map events back from relay FDs to original FDs
5. On restore, when relay sockets are re-established, update all epoll registrations

This is doable but significantly more complex than intercepting `connect()`/`read()`/`write()`. The shim is not "a few hundred lines of C" if it handles epoll correctly. More like 1000-2000 lines.

Also: `io_uring` is explicitly listed as unsupported (line 354), which is fine. But if Node.js ever adopts `io_uring` for its event loop (there are experimental branches), the shim would need updating.

---

## Gaps in the Spec

### 6. PTY restoration

The restorer says "Re-create the PTY" (line 116) but doesn't explain how. This is non-trivial:

- The original PTY slave (`/dev/pts/N`) no longer exists on the standby
- A new PTY master/slave pair needs to be created via `openpty()`
- The new slave will have a different number (`/dev/pts/M`)
- The process's FDs pointing to the old slave need to be redirected to the new one
- Terminal settings (`termios`) need to be saved during checkpoint and restored on the new PTY
- The process needs to have the new PTY as its controlling terminal (`TIOCSCTTY`)
- If the process forked children with inherited PTY FDs, those need updating too

This is one of the areas where CRIU has significant battle-tested code. The spec should outline the PTY restoration strategy, especially since 0pty integration is a goal.

### 7. What happens to in-flight relay data during restore?

Scenario:
1. Agent sends an API request through the relay
2. Checkpoint happens (captures the agent after the `send()` returned)
3. API response comes back — relay receives it and buffers it
4. Runner dies before the response reaches the agent

Now the restored process already thinks it sent the request (checkpoint was after `send()`). The relay has the response buffered. When the shim reconnects:

- Does the relay replay buffered data?
- How does the relay know which channel IDs correspond to the restored shim's expectations?
- If the relay has already forwarded the response to the runner's (now-dead) shim connection, is the data lost?

**The spec needs a channel state reconciliation protocol.** The shim reconnects with its last-known channel ID mappings. The relay needs to match them up and replay any buffered data. Or: the relay should buffer responses until it gets an ACK from the shim, so unacknowledged data can be replayed.

### 8. Checkpoint image format

The spec defines the transport protocol (lines 299-335) but not the checkpoint image format itself. What's inside a CHECKPOINT_FULL or CHECKPOINT_INCR payload? The implementation needs:

- Memory region descriptors (start addr, length, flags, backing file path)
- Page data (compressed, tagged by virtual address)
- Register state (struct per thread)
- FD table (type, path/socket info, position, flags per FD)
- Signal handlers table
- Process metadata (PID, PPID, session ID, process group, umask, cwd, environment)

This doesn't need to be fully specified in a goal-oriented spec, but an outline of the checkpoint image structure would help reviewers evaluate completeness.

### 9. Error recovery during checkpoint streaming

What if the runner takes a checkpoint, starts streaming it to the standby, and the connection drops mid-stream? The standby has a partial checkpoint. On the next cycle:

- Does the runner re-send the same checkpoint?
- Does the runner take a new checkpoint (but the standby missed one in the incremental chain)?
- How does the standby signal "I need you to re-send" or "I need a new full dump because I missed one"?

The transport protocol should include a NACK or RESYNC message for this case.

### 10. Child process handling

"Single process tree — Checkpoints one process (and its children)" (line 358). But the spec only describes checkpointing a single process. For a process tree:

- Need to enumerate children via `/proc/PID/task/` and `/proc/PID/children` (or walk `/proc`)
- Each child has its own memory space, registers, FDs
- Parent-child relationships need to be preserved (wait() expectations, SIGCHLD delivery)
- Pipes between parent and children need to be recreated

Claude Code and Codex spawn subprocesses (shell commands, linters, etc.). Are those checkpointed and restored? Or does the spec mean only the root process is checkpointed, and children are left to die?

If children are not restored, the agent will have dangling PIDs in its child list and `wait()` calls will behave unexpectedly. The spec should clarify the scope.

---

## Minor Issues

### 11. `liblz4-dev` is a build dependency

Line 281 lists `liblz4-dev` as a build dependency, but the old version of the spec was going to bundle LZ4 source (~500 lines, BSD 2-Clause) for zero build dependencies. Worth deciding: link system `liblz4` or bundle? Bundling keeps the "just `make`" story clean.

### 12. Relay adds latency to every API call during normal operation

Not addressed in the spec. During normal operation, every API call goes runner → standby relay → API server. The return path is API → standby relay → runner. This doubles the RTT between the runner and the standby for every API call.

On a LAN: +<1ms. Invisible.
On a tailnet over the internet: +20-100ms per API call. For a 5-second API call, that's nothing. For rapid-fire API calls (streaming token-by-token), the added latency could be noticeable.

Worth acknowledging in the spec, even if it's acceptable for the target workload.

### 13. `soft-dirty` availability on WSL2

The spec says soft-dirty tracking "requires ≥3.18 kernel" (line 294). This is true for mainline Linux, but WSL2 uses Microsoft's custom kernel fork. Microsoft may or may not have enabled `CONFIG_MEM_SOFT_DIRTY`. This needs testing — it's not just a kernel version check.

You can test with: `cat /proc/self/pagemap | xxd | head` — if pagemap is accessible and returns data, soft-dirty should work.

### 14. The protocol version byte placement

Line 304: protocol version is the first byte, before frame length. This means every frame starts with the version byte. More typical is to have the version in a handshake message only, then omit it from subsequent frames. Putting it in every frame wastes 1 byte per frame but makes protocol debugging easier.

Not a bug, just a design choice. If you want to save the byte, move version to the HELLO/handshake only.

---

## Summary

The spec is strong. The relay architecture is a genuinely good design decision that sidesteps the hardest problem in process migration (TCP survival). The three most important things to address before implementation:

1. **Multi-threaded process support** — Node.js agents use threads. This cannot be deferred.
2. **File-backed mapping consistency** — require matching distro/packages or save private mapping contents.
3. **Pagemap scan timing** — benchmark with a real agent to validate freeze time estimates.

The relay's in-flight data reconciliation (issue #7) and PTY restoration (issue #6) are complex but solvable — they just need more detail in the spec or can be figured out during implementation.

---

## Additional Architecture & Implementation Gaps (Antigravity Review)

### 15. vDSO and vvar Mapping Collisions (Critical)
The spec mentions `mmap`ing file-backed pages, but dynamically linked executables also use kernel-injected pages: `[vdso]` (Virtual Dynamically Shared Object) and `[vvar]`. These pages contain fast syscall implementations (like `gettimeofday` and `clock_gettime`).
- The kernel maps these pages at semi-random addresses when the process starts.
- When you restore the process on the standby, the standby's kernel will inject a *new* vDSO at a different address.
- The restored process's memory (libc) still contains function pointers to the *old* vDSO address.
- If you don't map the original vDSO contents at the original vDSO address (and potentially `mremap` the new vDSO out of the way), the first time the agent calls a fast syscall, it will segfault.

### 16. Monotonic Clocks and Time Namespaces (Critical)
Event loops in Node.js (libuv) and Python (asyncio) heavily rely on `clock_gettime(CLOCK_MONOTONIC)` to schedule timers and timeouts.
- Monotonic time is the time since the machine booted.
- The standby machine will have a completely different boot time (uptime) than the runner machine.
- If the runner's monotonic time was 100 days, and the standby's is 1 day, the restored process will see time instantly jump backwards by 99 days. All its timers will break, and the event loop will likely hang forever or crash.
**Suggestion:** You must use Time Namespaces (`CLONE_NEWTIME`) when creating the restored process to set the monotonic clock offset so it perfectly matches what the runner process expected.

### 17. TLS and Security Mischaracterization (Correction)
The Security section (line 339) states: "The relay stream carries API traffic in cleartext (the TLS termination happens at the relay...)."
**This is likely incorrect and undersells your security.**
- If the target process is Node.js or Python, it uses OpenSSL (or similar) to do the TLS handshake.
- The `LD_PRELOAD` shim intercepts at the libc socket level (`send()`, `recv()`). This is *below* the TLS layer.
- By the time `send()` is called, OpenSSL has already encrypted the data. The shim intercepts *encrypted TLS records*.
- Therefore, the relay daemon receives and forwards fully encrypted TLS traffic. It does *not* do TLS termination, and the API traffic is *not* cleartext over the relay stream. This is actually a massive advantage of the shim design that the spec should celebrate, not warn against.

### 18. Golang Binaries Bypass LD_PRELOAD
The spec assumes all known coding agents dynamically link libc (line 359). However, if an agent or one of its critical sub-components is written in Go (e.g., GitHub CLI `gh`, custom Go plugins), it will not use libc by default. Go emits raw `syscall` instructions.
- The `LD_PRELOAD` shim will silently fail to intercept `connect()`.
- The TCP connections for Go binaries will bypass the relay and die upon migration.
**Suggestion:** Acknowledge Go binaries as a known limitation, or mention that Go tools must be compiled with `CGO_ENABLED=1` for the shim to have a chance of working.

---
cursor:
  Here is a concise review of /home/dev-boz/projects/2pls/SPEC.md: what is strong, what is risky or inconsistent, and concrete improvements.

  What reads well

  • Problem → goal → architecture is clear, and the relay vs. TCP migration story is easy to follow and technically motivated.
  • Explicit non-goals (not tmux, not fs sync, not general CRIU) reduce scope creep.
  • Security calls out memory dumps and shim→relay cleartext and pushes tunnels — appropriate.
  • Transport framing is sketched enough to implement without over-specifying.

  Issues and gaps

  1. Multi-threading and async runtimes

  The spec talks about registers, one process tree, and ptrace freeze, but not threads (/proc/PID/task/*, per-thread registers, PTRACE_GETREGSET, stopping all threads before a consistent snapshot). Many CLIs use libuv / thread pools / background workers. Without a thread model, “same memory, same state” is underspecified
  and implementation may be wrong (frozen main thread, running workers mutating memory).

  Suggestion: Add a subsection: enumerate threads, stop all, snapshot order, and how incrementals treat per-thread dirty state (or explicitly scope to single-threaded only).

  2. Cross-machine restore and dynamic linking

  Restoring anonymous mappings + heap/stack is one thing; file-backed executable and library mappings are another. If the standby has different glibc / OpenSSL / libc versions or build IDs, restored code may not match mapped files, or vDSO/loader state may not match the binary the kernel would normally map.

  Suggestion: State assumptions: “same distro + same major library versions,” or “restore only in a container image pinned to the same layers,” or document that mismatched .so layouts are unsupported / best-effort with verification.

  3. ns_last_pid and PID handling

  Using /proc/sys/kernel/ns_last_pid to pick PIDs is fragile, permission-sensitive, and not a stable contract across kernels and user namespaces. It also races with other creators in that pid namespace.

  Suggestion: Prefer “restore in fresh pid namespace; PID numbers need not match except where required” and list what actually requires PID stability (e.g. self-referential /proc/self assumptions). If you keep ns_last_pid, mark it experimental and optional.

  4. Restore mechanics vs. “fork + mmap”

  Step 2–4 imply mapping and filling another process’s address space. Parents cannot mmap(MAP_FIXED) into a child’s map arbitrarily without ptrace-stop, process_vm_writev into the child after exec of a stub, or a cooperative stopped child. The spec reads like one process does all of it; the real control flow needs a
  sentence or diagram (who is tracer, who is tracee, ordering).

  Suggestion: One short “restore control flow” paragraph: e.g. fork stub → PTRACE_TRACEME → stop → parent maps/writes → setregs → detach.

  5. Permissions section

  You require CAP_SYS_PTRACE + CAP_SYS_ADMIN. Linux details vary: /proc/PID/mem and cross-process memory often tie to ptrace relationship / Yama ptrace_scope, not only raw caps. CAP_SYS_ADMIN is a very large hammer; justify each use (mem, namespaces, ns_last_pid, etc.) or users cannot reason about minimal privilege.

  Suggestion: Bullet list: capability or rule per feature; mention Yama and “same user / scope 0” where relevant.

  6. Adaptive interval vs. table

  You floor the interval at 100 ms but the table shows ~55 ms cycle time and ~100 ms max data loss. That is consistent only if “max data loss” ≈ interval, not raw cycle time. Clarify whether max data loss is last completed checkpoint age vs wall time since last successful sync (they differ on network failure).

  Suggestion: Define RPO precisely: e.g. “time since last ACK from standby,” and add backoff behavior when the peer is slow or disk is full.

  7. Build vs. runtime options

  --compress zstd appears in the CLI, but build dependencies only list LZ4. Either add libzstd-dev / optional feature flags or drop zstd from v1.

  8. 2pls status

  “Reads state from running 2pls instance” does not say how (socket path, env var, /run/2pls/..., parent pid). Implementers and operators need a single discovery rule.

  Suggestion: Specify a well-known runtime dir or Unix socket and file format.

  9. LD_PRELOAD limitations (depth)

  Beyond static binaries: direct syscall(), vDSO-only paths, different libcs (musl), and runtimes that open sockets after stripping LD_PRELOAD (e.g. re-exec) deserve one line each. epoll with many fds is notoriously error-prone to proxy correctly (edge-triggered, EPOLLONESHOT, dup of fd).

  Suggestion: Short “known hard cases” list and “warn and continue” semantics for unsupported fd types in epoll.

  10. Relay and TLS

  You state TLS terminates at the relay (good for the story). Also clarify certificate validation (relay as TLS client to API): trust store on standby, SNI, ALPN if any agents use HTTP/2 — so “no TLS renegotiation” stays accurate for typical HTTPS.

  11. Heartbeat vs. checkpoint stream

  Runner death is 1.5 s on heartbeat loss, but checkpoints might be on the same TCP or separate connections. If combined, a stalled checkpoint upload could look like death or block heartbeats; if separate, define two channels and failure modes (relay up, checkpoint down).

  Suggestion: State whether heartbeat shares the checkpoint TCP or a parallel connection, and priority rules.

  12. Minor consistency

  • “Zero runtime dependencies beyond libc” vs LZ4 at runtime if linked dynamically — say “no extra executables” or “statically link LZ4” explicitly.
  • WSL2 as standby: fine; as runner is where ptrace/proc quirks often appear — the table could say “runner: Linux native only (WSL2 TBD)” if that is the intent.

  Suggested structural improvements

  1. Add “Assumptions” (same libc/layout, thread model, network path for relay).
  2. Add “Threat model” one paragraph: who can read checkpoints on disk, relay authn (or “pairing token on first connect”).
  3. Add “Failure matrix”: runner down, standby down, relay down, disk full, version skew (protocol byte).
  4. Version the spec (e.g. “Spec 0.1”) so implementation can track doc drift.

  Overall the document is a strong vision doc; the highest-impact fixes are threads + restore mechanics, cross-host library/layout assumptions, and tightening permissions, status discovery, and RPO/interval definitions so the design is implementable without hidden contradictions.

---
sonnet:
  This is a well-thought-out spec with a clear vision. Here are the issues and suggestions:
  
  Issues
  
  1. Soft-dirty tracking availability
  
  The spec assumes soft-dirty tracking is "standard on all modern distros, enabled by default." This is not always true:
  
  - Requires CONFIG_MEM_SOFT_DIRTY=y at kernel compile time
  - Some cloud/container kernels disable it for security reasons
  - No fallback strategy if soft-dirty is unavailable
  
  Suggestion: Add a fallback to full checkpoints or use /proc/PID/smaps with Referenced field to approximate dirty pages.
  
  2. PID namespace assumption
  
  The spec mentions "Restore into a PID namespace" but doesn't address:
  
  - Requires CAP_SYS_ADMIN in addition to CAP_SYS_PTRACE
  - PID namespaces affect /proc visibility and process relationships
  - Child processes spawned by the target won't automatically be in the namespace
  
  Suggestion: Clarify that PID namespace is optional (for advanced users) and the default restore can use any available PID.
  
  3. PTY restoration complexity
  
  The spec says "Re-create the PTY" but this is non-trivial:
  
  - PTY master/slave pairs have specific relationships
  - Terminal settings (termios) must be preserved
  - Window size (TIOCGWINSZ) must be restored
  - The controlling terminal relationship must be re-established
  
  Suggestion: Add detail on PTY checkpoint data: save /proc/PID/fdinfo/N for PTY FDs, terminal attributes via tcgetattr(), window size, and use TIOCSCTTY to re-establish control.
  
  4. File descriptor position race
  
  The spec says "Re-open files at the same FD numbers with the same positions" but:
  
  - File position can change between checkpoint and restore if another process has the file open
  - Shared file descriptors (via dup() or fork()) have shared positions — restoring them independently breaks this
  
  Suggestion: Document this limitation. For shared FDs, checkpoint needs to track which FDs share the same underlying file description (via /proc/PID/fdinfo/pos and inode matching).
  
  5. Signal delivery during checkpoint
  
  Freezing with ptrace doesn't prevent signals from being queued. Between freeze and unfreeze:
  
  - Signals can arrive and be queued
  - Signal handlers won't run until unfreeze
  - If checkpoint takes too long, signal queue can overflow
  
  Suggestion: Document that checkpoint duration must be kept minimal (<10ms) to avoid signal queue issues. Consider using PTRACE_SETSIGMASK to block signals during checkpoint.
  
  6. Memory-mapped files
  
  The spec mentions "file-backed" mappings but doesn't address:
  
  - MAP_SHARED file mappings can be modified by other processes
  - Restoring stale file-backed pages can cause data inconsistency
  - Large file mappings (e.g., databases) would bloat checkpoints
  
  Suggestion: For MAP_SHARED file-backed mappings, don't checkpoint the pages — just record the mapping and re-mmap on restore. Only checkpoint MAP_PRIVATE or anonymous mappings.
  
  7. Relay daemon single point of failure
  
  If the relay daemon crashes, all TCP connections die. The spec acknowledges this but doesn't provide mitigation:
  
  - No relay redundancy
  - No relay state checkpointing
  - Agent must detect and reconnect
  
  Suggestion: Either document this as an acceptable limitation, or add relay state checkpointing (connection table, buffer state) so a restarted relay can resume.
  
  8. Shim reconnection timing
  
  The spec says the shim "detects dead relay sockets (first send() or poll() returns error)" but:
  
  - This is reactive — the first operation after restore fails
  - The application sees an error and must retry
  - For non-idempotent operations, this could cause issues
  
  Suggestion: Add proactive reconnection: on restore, the shim should detect it's been restored (via a magic environment variable set by the restorer) and immediately reconnect all relay sockets before the application tries to use them.
  
  9. Compression choice
  
  The spec offers lz4|zstd but doesn't guide the choice:
  
  - LZ4 is faster, lower compression
  - Zstd is slower, higher compression
  - The right choice depends on CPU vs. bandwidth bottleneck
  
  Suggestion: Default to LZ4 and auto-switch to zstd if bandwidth is the bottleneck (detected by measuring transfer time >> compression time).
  
  10. Child process handling
  
  The spec says "Single process tree" but doesn't detail how children are handled:
  
  - Are children checkpointed recursively?
  - What if a child exits between checkpoint and restore?
  - What about zombie children?
  
  Suggestion: Clarify that the tool checkpoints the target process and all descendants. On restore, reconstruct the process tree with correct parent-child relationships. Document that processes that exit between checkpoint and restore are lost.
  
  Suggestions for Improvement
  
  11. Add a "dry-run" mode
  
  Before committing to continuous checkpointing, let users test if their process is compatible:
  
  2pls check --pid PID
  
  Reports: soft-dirty support, exotic FDs, static linking, ptrace permissions, estimated checkpoint size.
  
  12. Checkpoint compression statistics
  
  Add to 2pls status:
  
  - Compression ratio achieved
  - Time spent in compression vs. transfer
  - Recommendation to switch compression algorithm if bottleneck detected
  
  13. Graceful degradation for missing features
  
  If soft-dirty tracking is unavailable, fall back to full checkpoints every time (with a warning). If PID namespace creation fails, restore with any PID. Make the tool work in degraded mode rather than fail.
  
  14. Relay connection buffering
  
  The relay should buffer data if the real TCP connection is slow. Otherwise, the shim's send() blocks, which blocks the target process. Add buffer limits and backpressure handling.
  
  15. Checkpoint chain compaction
  
  After 20 incrementals, the spec says "take a new full dump." Consider instead: merge the incrementals into a single full checkpoint in the background. This avoids a large checkpoint pause every 20 cycles.
  
  16. Explicit non-support list
  
  Add a section listing what will NOT work:
  
  - GPU state (CUDA, OpenCL)
  - Kernel-managed state (eBPF, io_uring)
  - Shared memory segments with external processes
  - File locks
  - Timers (POSIX timers, timerfd)
  
  17. Restore validation
  
  After restore, verify the process is actually running correctly:
  
  - Check that the process didn't immediately crash
  - Verify FDs are valid
  - Test a simple operation (e.g., write to PTY)
  
  Report success/failure to the user.
  
  18. Bandwidth throttling
  
  Add --max-bandwidth option to limit checkpoint transfer rate. Useful if the standby is on a metered connection.
  
  19. Checkpoint retention policy
  
  The spec doesn't say how long to keep old checkpoints. Add:
  
  - Keep last N full checkpoints
  - Delete incrementals older than X hours
  - Configurable retention policy
  
  20. Security: checkpoint encryption at rest
  
  Checkpoints contain sensitive data. Add optional encryption for stored checkpoints (not just transport):
  
  --encrypt-at-rest --key-file /path/to/key
  
  Minor Issues
  
  - Line 89: "~1-5ms for ptrace seize + dirty page read" — this is optimistic for large processes. Document that it scales with dirty page count.
  - Line 156: "The user gets a message" — where? The spec doesn't define how the user is notified (stdout, log file, notification?).
  - Line 234: "The tool does not manage filesystem synchronization" — consider adding a --check-filesystem flag that warns if the working directory doesn't exist on the standby.
  - Line 312: "Heartbeat interval: 500ms" — this is aggressive. Consider 1s to reduce network overhead.
  - Line 344: "Do not run 2pls over the open internet without a tunnel" — add a runtime check that warns if the peer is not on a private network or Tailscale.
  
  Overall Assessment
  
  This is a strong, well-researched spec with a clear architectural vision. The purpose-built approach is justified and the relay design is clever. The main gaps are around edge cases (soft-dirty unavailability, shared FDs, child processes) and operational concerns (relay failure, checkpoint retention, restore validation).
  Addressing these will make the implementation more robust.

---

gemini:
✦ I have reviewed the SPEC.md for 2pls. The architecture is incredibly clever—especially the Relay Daemon pattern, which elegantly bypasses the hardest part of process migration (TCP sequence number and state reconstruction) by accepting a latency tradeoff. 

  Here are my findings and suggestions for fixes and improvements, ranging from architectural simplifications to edge-case kernel behaviors.

  1. Major Architectural Simplification: Eliminate read/write/epoll Interception
  The Issue: Intercepting poll, select, and particularly epoll via LD_PRELOAD is notoriously difficult and brittle because the kernel maintains stateful data structures for them.
  The Fix: You only need to intercept connect() (and possibly getpeername()). 
  When the target process calls connect(), the shim connects to the Relay and returns the actual resulting socket FD. The application can run native read, write, and epoll_ctl calls on that FD without any shim interference. 
  When the process migrates to the standby, the Restorer (not the shim) handles reconnection. Before unfreezing the process with PTRACE_DETACH, the Restorer connects to the local Relay and uses dup2() to place the new socket at the exact FD number the process expects. The process wakes up completely oblivious to the network
  swap, and no ongoing syscall interception is needed.

  2. Security/Correctness: TLS Termination
  The Issue: The spec states: "The TLS termination happens at the relay, not in the tunnel between shim and relay." This is likely a conceptual typo. If the Relay terminated TLS, it would need to decrypt the traffic, requiring the target process to send plaintext—which breaks the goal of "no application changes."
  The Fix: Clarify that the Relay is a dumb L4 TCP byte-proxy. The target process (e.g., Node.js or Python) performs the TLS handshake and keeps the TLS state (sequence numbers, session keys) in its own memory. Because the process's memory is checkpointed, and the Relay maintains the external TCP connection, the TLS stream
  resumes flawlessly after migration. The Relay does not terminate TLS. 

  3. Performance: Shadow Memory Merging vs. Sequential Restore
  The Issue: The spec suggests that on restore, you apply the full dump, then sequentially overlay up to 20 incremental dirty-page dumps. Writing identical memory pages multiple times adds latency precisely when the user is waiting for a fast recovery.
  The Fix: Because the Standby receives the checkpoint stream continuously and sits mostly idle, it should merge incrementals into a "shadow" memory image file (e.g., using memfd or a sparse file) as they arrive. When a crash occurs, the Restorer simply maps (mmap) this fully up-to-date image directly into the new process.
  This makes the restore step near-instantaneous, regardless of chain depth.

  4. Compatibility: Go Binaries and LD_PRELOAD
  The Issue: The spec claims "This doesn't affect any known coding agent CLI tool (they all dynamically link libc)." However, tools built in Go (like gh copilot) bypass libc and make raw syscalls directly to the kernel. LD_PRELOAD will completely fail to intercept connect() for these binaries.
  The Fix: Acknowledge this limitation for Go-based agents. You can either document that they fall back to the --no-relay behavior (TCP connections drop and the agent reconnects), or, if you want to support them, mention using ptrace syscall interception (PTRACE_SYSCALL) or seccomp-bpf to intercept network calls instead of
  LD_PRELOAD.

  5. Robustness: PTY Collisions
  The Issue: The Restorer must re-create the PTY at the exact same path (e.g., /dev/pts/3). However, on the Standby machine, /dev/pts/3 might already be actively used by another user's SSH session or terminal.
  The Fix: Have the Runner launch the target process inside a dedicated Mount Namespace with a fresh devpts instance. This ensures the agent always gets /dev/pts/0. The Restorer creates an identical namespace on the Standby, guaranteeing zero PTY collisions.

  6. Robustness: Deleted Temporary Files
  The Issue: The spec notes that file access is the user's problem. While true for standard files, CLI agents frequently create temp files, open them, and immediately unlink() them. They disappear from the filesystem but remain open in memory. If the restorer tries to open a path marked (deleted), it will fail.
  The Fix: Have the Checkpoint Engine check for (deleted) in the symlink targets of /proc/PID/fd/. If found, it should read the file's contents via the /proc/PID/fd/N symlink and include it in the checkpoint. The Restorer can use memfd_create() to recreate an anonymous in-memory file and populate it before placing it at the
  correct FD.

  7. Kernel Constraints: vDSO / vsyscall Pages
  The Issue: The Checkpoint Engine will see [vdso], [vsyscall], and [vvar] regions in /proc/PID/maps. 
  The Fix: Explicitly document that the Checkpoint Engine must skip these pages. They contain kernel-supplied trampolines and data that are highly specific to the host kernel's version and ASLR state. Overwriting them on the Standby will cause an immediate segfault. The Restorer should let the Standby's kernel map its own
  vDSO.

  8. Missing epoll Re-creation Logic
  The Issue: epoll file descriptors don't resume their watched state just by being reopened or duplicated. 
  The Fix: Specify that the Restorer must explicitly parse /proc/PID/fdinfo/N for any epoll file descriptors to read the internal list of watched FDs and their event masks. The Restorer must rebuild them using epoll_create and epoll_ctl.
---

ring:
     Here is my review of the /home/dev-boz/projects/2pls/SPEC.md document. I've organized findings by severity.

     ---

     Design Gaps (Medium-High)

     1. No authentication or access control in the protocol
     The transport protocol section lists message types but has no authentication handshake. A rogue process connecting to the standby's listener would receive full process memory dumps (including API keys, tokens, secrets). The security section delegates to Tailscale/WireGuard/SSH,
     but a defense-in-depth mechanism (e.g., a shared secret or token in the initial handshake) would be prudent, especially since the protocol is a simple framed TCP stream that's easy to reverse-engineer.

     2. PTY restoration is underspecified (line 116)
     "Re-create the PTY" is a single bullet point, but PTY migration is one of the hardest parts of process restore. The PTY has a master side (controlling terminal, potentially held by a remote sshd or tmux) and a slave side (seen by the process). The spec doesn't address:
     - How is the master side preserved or recreated?
     - Does the restored process attach to a new PTY on the standby, or is the original master somehow forwarded?
     - How does the terminal emulator on the user's side reconnect?

     This is critical since the target workload is interactive CLI agents.

     3. No flow control or backpressure on checkpoint stream
     The checkpoint pipeline (runner → standby) is one-directional. If the standby's disk is slow or the runner generates checkpoints faster than the standby can persist them, there's no described backpressure mechanism. This could cause memory pressure on the runner as checkpoint
     buffers accumulate.

     4. No PID visibility after restore (line 123)
     Line 123 mentions PID namespace restore but doesn't address whether the process sees its original PID or a new one post-restore. For CLI agents, the user's shell prompt and the agent itself may reference their own PID (for signal handling, logging, /proc/self paths). Restoring
     the original PID inside a namespace would be ideal but adds complexity.

     ---

     Missing Specifications (Medium)

     5. No checkpoint retention / eviction policy (line 177)
     How many checkpoints are kept on the standby? What happens when the disk fills up? The spec describes incremental chains (line 167: "after 20 incrementals, take a new full dump") but doesn't say what happens to old chains. This is important for operational reliability.

     6. No graceful relay daemon restart path (line 83-88)
     The relay daemon holds all real TCP+TLS connections. If the relay daemon itself crashes or is restarted, all proxied connections die and the restored process loses all external connectivity. There's no mention of relay state persistence or graceful restart.

     7. No version negotiation in the transport protocol (line 301)
     The protocol has a 1-byte version field but no version negotiation. What happens if the runner is version 1 and the standby is version 2? Should there be a minimum version check or graceful rejection?

     8. Initial handshake / discovery protocol is missing
     How does the runner find and connect to the standby? Is it just a raw TCP connect to --peer HOST:PORT? Is there any handshake before the checkpoint stream begins? This seems underspecified relative to the detail level elsewhere in the document.

     9. Pending signal handling during restore (line 117)
     "Restore signal handlers and masks" is mentioned, but what about signals that were pending at the time of checkpoint? If a SIGTERM was queued but not yet delivered, should it be replayed? This could cause unexpected process termination on restore.

     ---

     Minor Issues and Suggestions (Low)

     10. Line 145: The notification message "runner lost — restored from checkpoint (Xms old)" — how is this delivered? Via the PTY? Stderr? A signal? This should be specified since the user's terminal session behavior matters here.

     11. Line 167-179: The checkpoint interval table uses "10 Mbps internet" which feels dated. Consider adding a 100 Mbps or 1 Gbps row, or at minimum noting that these are conservative estimates. Also, for a mostly-idle agent with almost no dirty pages, the incremental chain might
     never accumulate meaningful data — a smarter trigger (e.g., "take full dump when cumulative incremental size > full dump size") could be more efficient than the fixed every-20 policy.

     12. Line 256: --checkpoint-dir defaults to /tmp/2pls/PID. Checkpoints in /tmp are lost on reboot. The runner also persists locally — this should be documented: is this for local recovery on the same machine, or is it purely a staging area before streaming?

     13. Line 265: --auto-restore is described as "vs. prompt/manual" but neither the manual interaction model nor any CLI prompt behavior is described. What does the standby show the user? Is there a 2pls status indication that a restore is pending?

     14. Line 336: Multiplexing all proxied connections over a single TCP stream is a single point of failure. If the relay stream dies, all connections die simultaneously. Consider noting this tradeoff explicitly in the constraints section.

     15. Line 349: "Same security model as 0pty" — 0pty is used without introduction. Either define it or link to it, since this document might be read by people unfamiliar with the tool.

     16. No mention of IPv6 — All address formats use HOST:PORT with no explicit IPv6 support notation ([::1]:PORT).

     ---

     What's Strong (for reference)

     - The architectural separation of concerns (checkpoint engine / relay / shim / restorer) is clear and well-motivated.
     - The TCP relay design elegantly sidesteps the hardest part of process migration (TCP state reconstruction).
     - The adaptive checkpoint interval with the 20-incremental chain limit is pragmatic.
     - The constraints/non-goals section is honest and appropriately scoped.
     - The target workload definition is well-focused.

     Overall this is a solid spec for a focused tool. The main areas to strengthen are: PTY restoration details, authentication, flow control, and checkpoint lifecycle management.
---

minimax:

     Review: Issues and Suggestions

     Critical Issues

     1. ASLR breaks memory restore (Lines 114-116)
     The restorer assumes it can re-map memory at exactly the same virtual addresses from the saved /proc/PID/maps. Modern Linux has ASLR enabled by default. You cannot mmap() at a specific address — the kernel assigns one.
     - Fix: Either disable ASLR in the target process before checkpointing (setarch -R or setuidgid), or map at kernel-chosen addresses and use a level of indirection to make the restored code work at relocated addresses (ELF relocations, PIC). The second approach is much harder.
     Disabling ASLR for the target process is the practical solution.

     2. Restored process has nothing to run after detach (Lines 118-119)
     You fork() a new process, set up memory, then PTRACE_DETACH. But the new process starts at whatever fork() sets its instruction pointer to — typically the fork() return in libc's _start or a copy of the parent's registers at the time of fork(). This is not the target process's
     execution state.
     - Fix: You need the saved instruction pointer (rip/eip) + stack pointer (rsp/esp) + code segment. The restored process must be a copy of the original, meaning you need to replicate its entire register state including rip pointing to wherever the original was when frozen. Using
     clone() with CLONE_VM to share the parent's memory won't work — you need the saved memory image and the saved registers. This requires either a process vmcore-style approach or carefully using gdb/ptrace to inject a restore routine.

     3. Missing file position and termios state (Lines 52, 116)
     /proc/PID/fd/ gives you open FDs and flags, but not:
     - Current file position for regular files (needed — otherwise the restored process reads from offset 0)
     - termios settings for PTY slave FDs
     - Window size (TIOCSWINSZ) for PTY
     - Fix: Before checkpoint, lseek(fd, 0, SEEK_CUR) on regular files. Use tcgetattr() for PTY FDs and ioctl(TIOCGWINSZ) for window size. Store and restore all of these.

     Moderate Issues

     4. Thread state is unaddressed (Line 358)
     "Checkpoints one process (and its children)" — CLI agents use multiple threads (async I/O, language runtimes). Thread registers, stacks, and TLS are not mentioned.
     - Fix: Enumerate threads via /proc/PID/task/. For each thread: freeze via ptrace(PTRACE_SEIZE, tid), save registers + stack region + TLS. On restore, recreate threads with clone() preserving TLS.

     5. PID namespaces may not be available (Line 123)
     unshare(CLONE_NEWPID) requires CAP_SYS_ADMIN and may be restricted by container policies. WSL2 in particular blocks user namespaces.
     - Fix: Document this limitation clearly. Fallback: restore into a different PID than the original if there's a conflict, update the relay mapping accordingly. PID namespaces are a convenience, not a hard requirement.

     6. Yama ptrace_scope blocks attachment (Line 287)
     Most distros set ptrace_scope = 1 (restricted) by default. ptrace(PTRACE_SEIZE) on a process you don't own fails with EPERM.
     - Fix: Document that users need echo 0 | sudo tee /proc/sys/kernel/yama/ptrace_scope or equivalent, or that the binary must run as root.

     7. DNS resolution bypasses the relay (Lines 98-106)
     If the process calls getaddrinfo("api.anthropic.com"), it resolves using the relay machine's DNS (the relay connects to the IP it resolves). But connect() goes through the relay — if DNS differs between machines, trouble.
     - Fix: Intercept getaddrinfo() in the shim and pass the query to the relay, which resolves using its own DNS. The relay returns the IP the runner would have resolved.

     8. getsockname() not handled (Line 103)
     Only getpeername() is intercepted. Code that calls getsockname() on a proxied FD would see the relay's local address, not the expected local port.
     - Fix: Add getsockname() interception to return the original local binding if needed.

     9. Non-blocking / async I/O not addressed
     poll()/epoll_ctl() substitution works for event loop integration, but edge cases: epoll_wait() timeout behavior, EAGAIN handling on non-blocking FDs, shutdown() semantics.
     - Fix: The shim table at lines 96-103 should also cover shutdown(), ioctl(FIONBIO), and fcntl(O_NONBLOCK).

     Minor Issues

     10. Incremental chain gap scenario (Line 121)
     If a page is unmapped between checkpoint N and N+1, and remapped at a different address in N+1, the overlay logic needs to unmap the old address and map the new one. The spec doesn't address this.
     - Fix: Treat the incremental as a full replacement for that region, not just a page overlay. Track unmapped regions separately.

     11. Relay protocol lacks flow control (Lines 325-336)
     The relay multiplexes multiple connections over one TCP stream. If the relay's uplink is slow, it could buffer unboundedly, or the shim's receive buffer could overflow.
     - Fix: Add window/credit-based flow control to the relay protocol, or document a bounded buffer strategy.

     12. Heartbeat after restore (Line 322)
     After the standby restores a process, it takes over as the new runner. The original standby's heartbeat with the new runner starts from scratch. But the original runner's heartbeat to the new standby is dead. This role-switching is not reflected in the transport protocol
     section.
     - Fix: Add a ROLE_REVERSE or RUNNER_HANDOVER message so both sides update their heartbeat peer tracking.

     13. Checkpoint format not specified
     The protocol lists CHECKPOINT_FULL and CHECKPOINT_INCR as message types, but the actual binary layout of the checkpoint payload is not described. Implementors will need this.
     - Fix: Add a section describing the on-disk and on-wire checkpoint format: header (version, timestamp, PID, maps size), then memory pages (address, size, flags, compressed data), then FD table, then register state, etc.

     14. No mention of CPU feature compatibility
     If the runner and standby have different CPUs (e.g., one has AVX-512, one doesn't), saved vector registers (YMM, ZMM) may not be valid after restore.
     - Fix: Before the first checkpoint, detect CPU features via /proc/cpuinfo. Store which vector extensions are safe to restore. On restore, validate the standby's CPU supports the saved feature set, or only save/restore the common subset.

---

codex:

• I found several spec-level blockers.

  Findings

  - High: Relay/TLS model is internally inconsistent. projects/2pls/SPEC.md:74 says the relay holds TCP+TLS, and projects/2pls/SPEC.md:339 says TLS terminates at the relay. But an LD_PRELOAD shim intercepting connect/send/read/write does not move TLS out of the target process. Normal TLS libraries will still run inside the
    target and send encrypted bytes through the relay. Fix: either document the relay as a TCP byte-stream proxy only, or design a real TLS-terminating shim/API layer, which is much larger and library-specific.
  - High: Live TCP survival after rollback needs stream checkpoints. projects/2pls/SPEC.md:82 assumes the process can restore from an older checkpoint while the relay keeps advanced TCP connections alive. If the target sent TLS records or HTTP bytes after the last checkpoint, the remote server may have already consumed them;
    restoring old memory can replay old TLS sequence state and corrupt the stream. Fix: add relay-side buffering, per-channel sequence numbers, delivery ACKs, and checkpoint barriers so outbound bytes are only committed once covered by a checkpoint, and inbound bytes can be replayed after restore.
  - High: ptrace(PTRACE_INTERRUPT) on one PID is not enough for typical agents. projects/2pls/SPEC.md:46 describes freezing “the process”, but most Node/Go/Rust CLI agents have multiple threads. You need to enumerate /proc/PID/task, seize/interrupt every TID, save per-thread registers, TLS, signal masks, robust futex lists,
    rseq, and restart them consistently. Fix: either explicitly support only single-threaded targets, or make thread-group checkpoint/restore a first-class design section.
  - High: restore mechanics are far too optimistic. projects/2pls/SPEC.md:113 says fork() then mmap(MAP_FIXED) mappings back into place. A child executing restore code cannot safely overwrite its own address space without a bootstrap/parasite strategy. You also need to handle brk, stack, guard pages, vDSO/vvar, auxv, TLS,
    thread IDs, credentials, cwd/root, umask, process groups, sessions, and seccomp state. Fix: specify a restore stub design and define which kernel/process state is in scope for v1.
  - Medium: signal restore claims are inaccurate. projects/2pls/SPEC.md:52 lists PTRACE_GETSIGINFO and /proc/PID/status, but those do not capture all signal dispositions, handlers, flags, alternate signal stack, pending signal queues, timers, or per-thread masks. Fix: add explicit rt_sigaction, sigaltstack, pending-signal, and
    timer scope, or declare unsupported pieces.
  - Medium: permission/kernel requirements conflict. projects/2pls/SPEC.md:57 says CAP_SYS_PTRACE or root, while projects/2pls/SPEC.md:287 says CAP_SYS_PTRACE + CAP_SYS_ADMIN. projects/2pls/SPEC.md:123 also mentions ns_last_pid, which may require checkpoint/restore-related kernel support/capabilities, contradicting
    projects/2pls/SPEC.md:285. Fix: create a precise capabilities table by operation.
  - Medium: FD and PTY restore are underspecified. projects/2pls/SPEC.md:116 says re-open FDs and recreate the PTY, but PTYs include controlling terminal state, foreground process group, termios, window size, input/output queues, and session leadership. epoll, pipes, Unix sockets, eventfd/timerfd/signalfd, inotify, and deleted
    files also need explicit behavior. Fix: add an FD support matrix with restore, degrade, and fail checkpoint behavior.
  - Medium: LD_PRELOAD coverage is incomplete. projects/2pls/SPEC.md:96 omits common paths: readv/writev, sendmsg/recvmsg, sendmmsg/recvmmsg, shutdown, dup/dup2/dup3, fcntl, ioctl, getsockopt/setsockopt, getsockname, accept, nonblocking mode, and raw syscalls. Fix: either use real local socketpair FDs and intercept fewer
    calls, or expand the shim contract significantly.
  - Low: dependency claims conflict. projects/2pls/SPEC.md:281 lists liblz4-dev, but projects/2pls/SPEC.md:366 says zero runtime dependencies beyond libc. Fix: say LZ4 is vendored/static, or list liblz4 as a runtime dependency.

  Suggested Direction
  For a realistic v1, narrow the promise:

  - Single process, single thread initially.
  - TCP relay is byte-stream only, not TLS termination.
  - No “same everything”; define exact supported kernel state.
  - Fail fast on unsupported FDs rather than “warn and skip” for state that may break correctness.
  - Add relay/checkpoint epoch coordination before claiming live TCP survival.
  - Make graceful migration the first milestone; unplanned crash with live external I/O is much harder.

  The core idea is still plausible as a constrained experiment, but the current spec overpromises on process restore and especially on network continuity.
---

deepseek:

     Review of SPEC.md

     This is a well-written spec with clear architecture. Here are issues and improvement suggestions:

     Critical Technical Issues

     1. socket() interception missing — The shim table (lines 96-104) lists connect(), send(), recv(), etc., but not socket(). Without intercepting socket(), the shim can't tell which FDs are network sockets to redirect later. Intercept socket() to tag FDs as proxied from creation.

     2. process_vm_writev() during restore is awkward (line 115) — process_vm_writev() is for cross-process writes. The restorer needs to write into its own (or a forked child's) memory before the process runs. Using /proc/PID/mem via pwrite() while the tracee is stopped via ptrace
     is more straightforward. Clarify the mechanism.

     3. Thread handling unspecified — Many CLI agents use threads (async I/O, tokio runtime, etc.). The checkpoint engine must handle per-thread register sets (PTRACE_GETREGS per thread), thread stacks (separate VMA entries with [stack:TID]), and TASK_COMM. The spec only describes
     single-threaded checkpoint.

     4. File-backed mapping restore is underspecified (line 114) — When a file-backed mmap has dirty pages, the memory content has diverged from the file on disk. The restore must: mmap(MAP_FIXED) the file-backed mapping from the original file, then overlay dirty pages from the
     checkpoint. Without this, file-backed regions with modifications are silently wrong.

     5. Signal queue delivery on unfreeze — When ptrace-freezing a process, pending signals are queued and all delivered at once on PTRACE_CONT. A burst of signals can cause unexpected behavior. The checkpoint engine should capture pending signal state via /proc/PID/status (SigPnd/
     ShdPnd) and consider draining or suppressing signal storms on restore.

     6. CAP_SYS_ADMIN justification unclear (line 287) — CAP_SYS_PTRACE covers ptrace and /proc/PID/mem. CAP_SYS_ADMIN is only needed for ns_last_pid writes. Split them in the permissions section so users know they may forego PID namespace support and drop CAP_SYS_ADMIN.

     Architectural / Completeness Gaps

     7. Partial checkpoint recovery — The transport protocol has ACK but no rollback mechanism. If a checkpoint transfer is interrupted mid-stream, the standby has a partial/corrupt checkpoint. Add a sequence number or checksum to each frame so the standby can discard incomplete
     checkpoints and wait for a retransmitted full dump.

     8. False-positive failover — Three missed TCP heartbeats (1.5s) is aggressive. Network congestion or a temporary blip triggers restore on the standby while the runner is still alive, resulting in two running copies of the process. Add a grace mechanism: probe the runner with a
     fresh TCP connection before declaring it dead, or use a quorum/third-party arbitrator.

     9. PTY reconstruction complexity (line 116) — Restoring a PTY requires recreating the controller (master) and reconnecting the process to it, including terminal winsize, termios settings, and line discipline state. This is more involved than "re-create the PTY." Consider
     documenting the specific ioctl calls needed (TIOCSWINSZ, TCSETS, TIOCSPTLCK, etc.).

     10. DNS caching asymmetry — DNS resolution for api.anthropic.com happens on the runner. After migration to the standby, the relay re-resolves DNS. If the standby resolves a different IP (different region, different DNS server), this is actually fine — but if the shim intercepts
     connect() before DNS, it must pass the hostname, not the resolved IP, to the relay so the relay can resolve fresh. The spec should clarify this.

     11. Checkpoint of shared memory (anon) with other processes — The process may have shared anonymous mappings (MAP_SHARED | MAP_ANONYMOUS). These can't simply be mmap(MAP_FIXED) on restore since the peer process doesn't exist on the standby. The spec should mention these are
     converted to MAP_PRIVATE | MAP_ANONYMOUS copies on restore.

     12. Multiple simultaneous processes unsupported — The standby mode description suggests a single runner at a time. For users running multiple agents, the standby needs per-process state tracking (separate relay daemon instances, or channel demux for both relay and checkpoint
     streams).

     Minor / Style Issues

     13. Relay and transport framing differ (lines 303, 328) — Transport uses version(1) + length(4) + type(1) + payload. Relay uses channel_id(4) + type(1) + length(4) + payload. Consider unifying the framing (e.g., relay reuses transport framing with an added channel_id in payload)
      to reduce code surface.

     14. /tmp as default checkpoint dir (line 256) — On most distros, /tmp is tmpfs and cleaned on reboot. If the standby machine restarts, stored checkpoints are lost. Default to /var/tmp/2pls/ or a user-configurable persistent path.

     15. No config file — With 10+ CLI flags across 3 subcommands, a 2pls.toml or 2pls.json in the project root (or ~/.config/2pls/config) would improve ergonomics. Not a blocker but worth considering.

     16. ACK message type is one-way (line 316) — ACK from standby to runner says "received and stored." But there's no NAK or error message type. If the standby rejects a checkpoint (disk full, corruption), the runner assumes ACK without confirmation. Add an ERROR message type the
     standby can send back.
---

hy3:

     I've reviewed the SPEC.md for 2pls. Here are the issues and suggestions:

     Issues Found

     1. Missing Thread Handling

     The checkpoint engine uses ptrace(PTRACE_INTERRUPT) but doesn't address multi-threaded processes. All threads must be frozen simultaneously. The spec should clarify that PTRACE_SEIZE + PTRACE_INTERRUPT is applied to each thread via /proc/PID/task/.

     2. FD Duplication Not Handled

     The LD_PRELOAD shim table (lines 96-104) doesn't intercept dup(), dup2(), or fcntl(F_DUPFD). If the target process duplicates a proxied FD, the shim won't track it.

     3. PTY Restoration Underspecified

     Line 116 mentions "re-create the PTY" but PTYs have complex state: master/slave pair, window size (TIOCSWINSZ), terminal attributes (TCGETS/TCSETS), and foreground process group. The spec needs detail on which PTY attributes are preserved.

     4. Race Condition in Unplanned Failure

     Between lines 140-146: if the runner dies while transferring a checkpoint, the standby may restore from a stale checkpoint. No mechanism described for the standby to detect incomplete/corrupt checkpoints.

     5. File-backed Memory Pages Ambiguous

     Line 114 mentions mmap(MAP_FIXED, ...) for file-backed mappings, but doesn't specify whether file contents are restored from checkpoint or re-read from disk. If restored from checkpoint, private dirty pages might diverge from current file state on standby.

     6. Adaptive Interval Floor Too Aggressive

     Line 166: 100ms floor means freezing every 100ms. For active processes, this could cause noticeable stutter. Consider 250-500ms floor with a note about tuning.

     7. No Checkpoint Chain Validation

     Line 167 mentions chaining up to 20 incrementals but doesn't address: what if one incremental in the chain is corrupt? Should there be checksums (CRC32/xxHash) for each checkpoint frame?

     8. /proc/PID/mem Access Unclear

     Line 287 lists CAP_SYS_ADMIN for /proc/PID/mem access, but since Linux 3.2, ptrace(PTRACE_ATTACH) + PTRACE_MODE_ATTACH is sufficient. The CAP_SYS_ADMIN requirement may be outdated or overly broad.

     9. WSL2 Soft-dirty Uncertainty

     Line 294 mentions WSL2 "needs validation" but soft-dirty tracking in WSL2's virtualized kernel may not work correctly. This should be a known limitation, not just "needs validation."

     10. Relay Protocol Missing Error Handling

     Lines 326-335 describe the relay protocol but don't define behavior for: channel ID collisions, what happens when the relay can't connect to the original destination, or how backpressure is handled.

     11. No Cleanup on Failed Restore

     If restore fails (e.g., can't reopen FDs, mmap fails), there's no mention of cleanup — the standby may be left in an inconsistent state.

     12. Undefined "0pty" References

     Lines 348 and 352 reference "0pty" without defining it. Readers won't know what this is.

     ───────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────────

     Suggestions

     Area                Suggestion
     Thread handling     Add: "For multi-threaded targets, enumerate /proc/PID/task/ and seize each thread; interrupt all before checkpoint"
     FD duplication      Add dup/dup2/fcntl(F_DUPFD) to the shim table with appropriate mapping updates
     PTY state           Document that window size, termios attrs, and foreground PGID are saved/restored
     Corrupt checkpoint  Add CRC32 or xxHash checksum to each checkpoint frame; standby rejects corrupt frames
     Graceful migration  Clarify that runner sends MIGRATE message before stopping process, so standby knows to restore immediately
     File-backed pages   Specify: "Private file-backed pages restored from checkpoint; shared pages re-mapped from standby's filesystem"
     Security            Consider adding optional token-based auth for the transport protocol (independent of tunnel)
     kill -9 edge case   Note that if runner is SIGKILL'd, the final checkpoint can't be sent — data loss bounded by interval

     The spec is well-written overall. The core architecture (relay daemon separating TCP state from process) is sound.
---

glm:

This is an exceptionally well-written specification. It identifies a real, painful problem, makes a pragmatic architectural choice (purpose-built vs. CRIU), and clearly defines the boundaries of the project.

However, building a checkpoint/restore tool from raw kernel primitives is notoriously difficult, and there are several deep technical pitfalls in the spec, ranging from self-modifying code execution during restore to subtleties with event loops and network latency.

Here are the issues and suggestions for fixes/improvements, categorized by severity.

🚨 Critical Issues (Will cause crashes or data corruption)
1. The Restorer will crash / execute garbage code

The Issue: The spec says: "Create process: fork() + set up the process... call mmap(MAP_FIXED)... Write saved pages... Restore registers... PTRACE_DETACH"
Why it fails: If the 2pls standby process fork()s a child, that child is running the 2pls binary. When you mmap(MAP_FIXED) over the child's .text (code) segment with the target process's memory, you overwrite the instructions the CPU is currently executing. The process will instantly segfault. You cannot safely overwrite the memory of a running process from within that same process.
The Fix: You must use an external process to perform the restoration. The standby process should:
Create a minimal "dummy" child process that immediately calls pause() or sigwait().
The parent (standby process) uses process_vm_writev() or /proc/CHILD_PID/mem to overwrite the dummy's address space.
The parent uses ptrace(PTRACE_SETREGS) to set the registers (including the instruction pointer) to the target process's saved state.
The parent calls ptrace(PTRACE_DETACH), and the child resumes execution at the new instruction pointer, running the restored code.
2. Multi-threaded processes will corrupt memory

The Issue: The spec describes freezing a process with PTRACE_SEIZE + PTRACE_INTERRUPT, but only mentions the process as a single entity. Coding agents (Node.js, Python) heavily use multiple threads (GC threads, background workers).
Why it fails: If you only freeze the main thread, other threads can continue writing to memory while you are reading it via process_vm_readv(). Your checkpoint will contain torn/inconsistent memory states (e.g., half of an object updated, half not).
The Fix: The Checkpoint Engine must seize and interrupt every thread in the process. You must iterate /proc/PID/task/, attach to each thread ID, and wait for them all to stop before reading memory.
3. Heartbeat starvation during large checkpoints

The Issue: The transport protocol sends checkpoints as a single framed message (up to potentially 500MB for a full dump). The heartbeat relies on the same TCP connection, with a 1.5s timeout.
Why it fails: If the Runner streams a 500MB full dump over a 10Mbps connection, it will take ~400 seconds. The Standby will not receive any Heartbeats during this time, will assume the Runner is dead, and trigger an unplanned restore from an incomplete checkpoint.
The Fix: Checkpoints must be chunked. Do not send a 500MB frame. Send the checkpoint as a stream of 64KB-256KB CHECKPOINT_DATA frames. This allows the multiplexer to interleave HEARTBEAT frames within the data stream.
⚠️ Architectural & Design Issues (Major trade-offs or blind spots)
4. The Relay adds double network latency (The "Dogleg" Problem)

The Issue: The spec mandates the Relay runs on the Standby. So, if the Runner is in NYC and the Standby is in SF, an API call from the agent goes: NYC -> SF (Relay) -> Virginia (API).
Why it matters: LLM coding agents heavily rely on streaming tokens. Adding 60-80ms of network "dogleg" latency on every token will make the agent feel noticeably sluggish compared to a native connection.
Suggestion: Acknowledge this trade-off explicitly in the spec. Consider adding a --local-relay mode where the Relay runs on the Runner, and the Standby simply tracks the TCP state. (This sacrifices seamless TCP survival—agents would have to reconnect on failover—but restores native API latency). At minimum, the spec should state: "TCP survival via the relay guarantees no broken connections, at the cost of added network latency per API call equal to the round-trip time between the Runner and Standby."
5. The LD_PRELOAD epoll complexity is underestimated

The Issue: The spec says: "On proxied FDs, substitute the relay socket FD" and estimates the shim at "a few hundred lines of C".
Why it matters: Node.js (Claude Code) and Python (Codex) rely heavily on epoll for their event loops. Intercepting epoll_ctl and substituting FDs is notoriously difficult because you have to manage epoll data structures, handle EPOLL_CTL_MOD, and intercept epoll_wait to translate events back. This alone could easily be 2,000 lines of complex, bug-prone C code. If you get it wrong, the event loop blocks forever.
Suggestion: Investigate if you can avoid intercepting epoll entirely. If the shim redirects connect() to a local Unix domain socket, the event loop can natively epoll that Unix socket. You'd need a local "Runner Relay Agent" that multiplexes all local Unix sockets over the TCP connection to the Standby Relay. This moves the complexity out of the shared library and into a userspace daemon, which is much easier to debug.
6. Filesystem State Divergence will cause Agent Hallucinations

The Issue: The spec states: "File access is the user's problem."
Why it matters: Coding agents write code. If an agent writes foo.py on the Runner, checks it into Git, and then the Runner crashes 5 seconds before the next checkpoint, the Standby restores the memory of the agent planning to write foo.py, but the file foo.py doesn't exist on the Standby. The agent will immediately try to read the file, fail, and get confused or hallucinate that it was deleted.
Suggestion: While you don't need to build a distributed filesystem, you should provide a hook or integration. e.g., Guarantee that right before a checkpoint, 2pls optionally runs a user-provided script (--pre-checkpoint-hook "git add -A && git commit -m '2pls-sync'"). Alternatively, strongly document that agents should be paired with a live-sync tool like mutagen or syncthing to keep the filesystem in lockstep with the memory state.
🔧 Minor Issues & Polish
7. Privileges / ptrace_scope

The Issue: The spec says Requires elevated privileges... CAP_SYS_PTRACE + CAP_SYS_ADMIN or root.
Suggestion: On modern Linux, kernel.yama.ptrace_scope defaults to 1. If 2pls run spawns the target process, 2pls is the parent, and it can ptrace the child without root/CAP_SYS_PTRACE. You only strictly need root if you are attaching to an existing process (--pid PID). Update the spec to clarify this—it makes the tool much more appealing if users don't need root to spawn new agents!
8. Security: Unencrypted Memory Warning

The Issue: The spec warns about the relay stream being cleartext, and suggests using Tailscale. However, the Checkpoint Stream also contains raw memory (API keys, tokens).
Suggestion: Add a startup check to 2pls. If it detects the network interface for --peer is not a known VPN/WireGuard interface (e.g., tailscale0, wg0), it should print a massive red warning: "WARNING: Streaming process memory over unencrypted network. Use a VPN." Or, implement basic NaCl/ChaCha20-Poly1305 encryption with a pre-shared key (--psk). It's ~500 lines of code to add and prevents catastrophic credential leaks.
9. Process Epochs / Split-Brain Prevention

The Issue: What happens if the Runner loses network but doesn't die? The Standby restores the process. Now you have two agents running simultaneously, both writing to the same API endpoints and Git repos.
Suggestion: The spec needs a "Generation ID" or "Epoch" concept. Every time a failover occurs, the epoch increments. The Runner must be forced to kill its local process if it detects the Standby has assumed control (e.g., the Standby writes a "I am alive" record to a shared store, or the Runner detects an ACK from the Standby that implies a takeover occurred).
10. Ptrace freeze times

The Issue: The spec estimates freeze times at ~1-5ms.
Suggestion: This is highly optimistic for multi-threaded processes. PTRACE_INTERRUPT requires the thread to reach a safe scheduling point. If a thread is in a tight CPU loop without syscalls, the kernel might take 10-50ms to force a trap. Adjust the spec language to "1-50ms depending on thread state" to set realistic expectations.
Summary of Recommended Spec Updates
Restorer Logic: Change from fork()+mmap() to fork()+pause()+parent_overwrites_mem_via_procfs.
Checkpoint Engine: Explicitly mention iterating /proc/PID/task/ to freeze all threads.
Transport: Break large checkpoints into chunked sub-frames to allow heartbeat interleaving.
Relay Architecture: Add a clear trade-off note about the latency penalty of the Standby-side relay.
LD_PRELOAD: Add a warning about epoll interception complexity and consider a local-proxy architecture to bypass it.
Security/Privs: Update permissions to reflect that spawning doesn't require root; add a plaintext warning/prominent PSK option.