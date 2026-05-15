# 2pls Spec Review — Arbitration

Every model that reviewed the spec was asked the same question. This document deduplicates their feedback, gives a verdict on each issue, and recommends what (if anything) changes in the spec.

Verdicts: **MUST FIX** (spec is wrong or will cause a crash), **ADD TO SPEC** (real gap, needs a section or paragraph), **ACKNOWLEDGE** (add a sentence or note), **IMPLEMENTATION** (real concern but belongs in code, not spec), **REJECT** (wrong or overthinking it).

---

## 1. Restorer will crash — can't overwrite your own address space

**Raised by**: First reviewer (#glm critical 1), Cursor (#4), Codex (high), Minimax (#2)

**The issue**: The spec says fork() a child, then mmap(MAP_FIXED) over its memory. But the child is running 2pls code. If you overwrite its .text segment, the CPU is executing instructions that just got replaced. Instant segfault.

**Verdict: MUST FIX**

This is real and every reviewer who caught it is correct. The restorer can't be the process it's restoring. The fix is straightforward:

1. Fork a child that immediately stops itself (e.g., `raise(SIGSTOP)` or `PTRACE_TRACEME` + stop)
2. The **parent** (2pls standby process) overwrites the child's address space from the outside using `/proc/CHILD_PID/mem` or `process_vm_writev()`
3. The parent sets registers via `ptrace(PTRACE_SETREGS)` on the stopped child
4. The parent detaches — child resumes at the restored instruction pointer

The child never executes any restore logic. It's just a vessel.

---

## 2. Multi-threaded processes — Node.js uses threads

**Raised by**: First reviewer (#4), GLM (#2), Cursor (#1), Codex (high), Deepseek (#3), Minimax (#4), Hy3 (#1), Gemini (implicitly)

**The issue**: Claude Code is Node.js. Node.js uses libuv worker threads. The spec only describes single-thread checkpointing. If you only freeze the main thread, worker threads keep mutating memory during the checkpoint → torn state → corruption.

**Verdict: MUST FIX**

This is the most-raised issue across all reviews, and it's correct. The checkpoint engine must:

1. Enumerate all threads via `/proc/PID/task/`
2. `PTRACE_SEIZE` + `PTRACE_INTERRUPT` each TID
3. Wait for all threads to stop before reading memory
4. Save per-thread registers (`PTRACE_GETREGS` on each TID)
5. On restore, recreate threads with `clone()` + correct stack addresses + TLS

This needs its own section in the spec.

---

## 3. File-backed mapping version mismatch across machines

**Raised by**: First reviewer (#3), Cursor (#2), Codex (medium), Deepseek (#4)

**The issue**: If the standby has a different libc or Node.js version, file-backed memory mappings (shared libraries) will map the wrong code at the right address. Silent corruption.

**Verdict: ADD TO SPEC — as an Assumptions section**

The fix is simple: require the same distro and package versions on both machines. For the target use case (your Dell and your desktop both running Ubuntu 24.04), this is natural. The spec should state this explicitly as a hard requirement, not leave it implied.

For private file-backed mappings (where the process may have modified pages via copy-on-write), the dirty pages will be captured by the checkpoint engine since they become anonymous-like after COW. Clean pages are the concern — they're re-read from the file on the standby. If the file differs, those pages are wrong.

**Action**: Add an "Assumptions" section: "Runner and standby must have identical OS, libraries, and agent binaries installed at the same paths."

---

## 4. vDSO / vvar mapping handling

**Raised by**: Antigravity (#15), Gemini (#7)

**The issue**: The kernel injects `[vdso]` and `[vvar]` pages at random addresses. The restored process has pointers to the old vDSO address. Two reviewers disagree: Antigravity says you must remap the old vDSO contents at the old address. Gemini says skip them and let the standby's kernel provide its own.

**Verdict: ADD TO SPEC — Gemini is closer to right, but it's subtle**

The vDSO is a tiny kernel-provided shared library (~2 pages) that accelerates certain syscalls (clock_gettime, gettimeofday). Libc caches a function pointer to the vDSO's entry on startup. If you let the standby kernel map a new vDSO at a different address, libc's cached pointer is stale → segfault.

The practical fix: save the vDSO contents from the runner. On the standby, `mmap(MAP_FIXED)` the saved vDSO at the original address. The standby's kernel will also map its own vDSO somewhere else — that's fine, it'll just be unused. The saved vDSO contents are ABI-stable enough across same-distro kernels to work. If the kernels differ significantly, it may not — but the "same distro" assumption covers this.

**Action**: Add to the restorer section: "vDSO/vvar pages are captured and restored at their original addresses. The standby's kernel-injected vDSO is left unmapped or ignored."

---

## 5. Monotonic clock / time namespace issue

**Raised by**: Antigravity (#16)

**The issue**: `CLOCK_MONOTONIC` measures time since boot. Different machines have different boot times. If the runner had 100 days uptime and the standby has 1 day, all event loop timers will see a massive time jump backward and hang or break.

**Verdict: MUST FIX — this is a great catch**

This one only Antigravity caught and it's the most dangerous because it's silent. The event loop doesn't crash — it just hangs forever waiting for timers that are now "99 days in the future."

The fix: use `CLONE_NEWTIME` (Linux 5.6+) when restoring the process. Time namespaces let you set an offset for `CLOCK_MONOTONIC` so the restored process sees continuous monotonic time matching what it had on the runner.

**Action**: Add to the restorer section. This also adds a kernel version floor of 5.6 (Ubuntu 20.04+, so no impact on the target).

---

## 6. Shim-to-relay transport during normal operation — Unix socket vs TCP

**Raised by**: First reviewer (#1)

**The issue**: The spec says "Unix socket" in the relay diagram, but the relay runs on the standby. Unix sockets can't cross machines. During normal operation, the shim-to-relay connection is TCP (or Tailscale). Unix socket only applies after restore when the relay is localhost.

**Verdict: MUST FIX — the diagram is misleading**

Simple spec fix. During normal operation: shim → TCP/Tailscale → relay on standby. After restore: shim → localhost TCP or Unix socket → relay on same machine.

---

## 7. Freeze time estimate is too optimistic

**Raised by**: First reviewer (#2), GLM (#10), Codex (implicitly), Hy3 (#6)

**The issue**: The spec says ~1-5ms. The pagemap scan alone is 5-50ms for a 500MB process. Realistic freeze time is 10-60ms.

**Verdict: MUST FIX — update the number**

The 1-5ms claim is wrong. The pagemap read is the bottleneck. Fix the spec to say "~10-60ms depending on address space size and dirty page count." This doesn't affect viability — CLI agents wait seconds for API responses. But the spec should be honest.

**Action**: Update freeze time estimate and add "benchmark with a real agent early" as a development note.

---

## 8. Relay adds latency to every API call ("dogleg problem")

**Raised by**: First reviewer (#12), GLM (#4)

**The issue**: During normal operation, API calls go runner → standby (relay) → API server. On a LAN this is invisible. On an internet Tailscale link, it adds 20-100ms per request.

**Verdict: ACKNOWLEDGE**

This is real but acceptable for the target workload. LLM API calls take 2-30 seconds. An extra 20ms of relay latency is invisible. Token streaming adds the latency per-chunk, but each chunk is tiny and the human reading speed is the bottleneck.

**Action**: Add one sentence acknowledging the latency tradeoff: "The relay adds round-trip latency between runner and standby to every API call. On a LAN this is <1ms. Over the internet it's 20-100ms — negligible for LLM API calls that take seconds."

---

## 9. Gemini's simplification — only intercept connect(), not read/write/epoll

**Raised by**: Gemini (#1), GLM (#5 — similar idea)

**The issue**: Instead of intercepting all I/O syscalls in the shim, only intercept `connect()`. The shim redirects the connection to the relay, and the returned FD is a real socket FD that the process can use natively with read/write/epoll. On restore, the restorer (not the shim) uses `dup2()` to swap in new relay-connected sockets at the same FD numbers before unfreezing the process.

**Verdict: MUST FIX — this is a dramatically better architecture**

This eliminates the entire epoll interception problem that five reviewers flagged as the hardest part of the shim. If the process gets a real socket FD back from `connect()`, all subsequent I/O is native kernel I/O. No interception needed. No epoll translation. No edge-triggered/EPOLLONESHOT nightmares. The shim drops from ~2000 lines to maybe 200.

The key insight: the *restorer* handles reconnection, not the shim. Before unfreezing the restored process, the restorer:
1. Identifies which FDs were relay-proxied connections (from checkpoint metadata)
2. Connects to the local relay daemon
3. `dup2()`s the new relay sockets onto the old FD numbers
4. The process wakes up with working sockets at the FDs it expects

**Action**: Rewrite the shim section. The shim only intercepts `connect()` (and `getpeername()` for completeness). Everything else is native. Move the reconnection logic to the restorer.

---

## 10. TLS termination claim is wrong — the relay is a byte proxy

**Raised by**: Antigravity (#17), Gemini (#2), Codex (high), Cursor (#10)

**The issue**: The spec says "TLS termination happens at the relay." This is incorrect. The target process (Node.js/Python) does its own TLS handshake in userspace (OpenSSL). The shim intercepts at the socket level — below TLS. The relay sees encrypted bytes. It's a dumb L4 byte proxy.

**Verdict: MUST FIX — and this is actually great news**

The spec's security section warns about cleartext relay traffic, but the traffic is already encrypted by the application's TLS layer. The relay never sees plaintext API traffic. This is a security *advantage* of the architecture that the spec should celebrate, not warn against.

The checkpoint stream still contains raw memory (including TLS keys), so the tunnel recommendation still applies for that channel. But the relay channel itself is TLS-encrypted end-to-end by the application.

**Action**: Fix the Security section. The relay is a byte proxy. Application TLS protects API traffic through the relay. Only the checkpoint stream needs tunnel protection.

---

## 11. Split-brain — runner loses network but doesn't die

**Raised by**: GLM (#9), Deepseek (#8), Ring (implied)

**The issue**: Runner loses connectivity to standby but keeps running. Standby declares it dead and restores. Now two copies of the process are running, both hitting the same APIs.

**Verdict: ADD TO SPEC**

This is a real distributed systems problem. The spec needs a generation/epoch ID. When the standby restores, it increments the epoch. If the original runner reconnects, it sees the epoch has advanced and must kill its local process.

For v1, the simplest approach: on failover, the standby writes a "I am the runner now" message. If the original runner's network comes back and it reconnects to the standby, it sees the takeover and kills its local process. There's a window where both run, but for CLI agents the worst case is a duplicate API call — not catastrophic.

**Action**: Add a "Split-brain prevention" paragraph with epoch/generation ID.

---

## 12. Heartbeat starvation during large checkpoint transfer

**Raised by**: GLM (#3), Ring (#11), Cursor (#11)

**The issue**: A 500MB full dump over a 10Mbps link takes ~400 seconds. If heartbeats share the TCP connection, the standby won't see heartbeats during the transfer and will declare the runner dead.

**Verdict: ADD TO SPEC**

Two options: (a) chunk checkpoints into small frames and interleave heartbeats, or (b) heartbeats on a separate connection. Chunking is simpler and also enables progress reporting.

**Action**: Add to transport protocol: "Checkpoints are streamed as a sequence of CHECKPOINT_CHUNK frames (≤256KB each). Heartbeats are interleaved between chunks."

---

## 13. PTY restoration details

**Raised by**: First reviewer (#6), Sonnet (#3), Ring (#2), Hy3 (#3), Codex (medium), GLM (#9)

**The issue**: "Re-create the PTY" is a single bullet point. PTY restoration requires: creating a new master/slave pair, restoring termios attributes, window size, controlling terminal relationship, foreground process group.

**Verdict: ADD TO SPEC**

This is the most-raised gap after threading. The spec needs to outline the strategy:

1. During checkpoint: save termios via `tcgetattr()`, window size via `TIOCGWINSZ`, foreground PGID
2. During restore: `openpty()` to create a new pair, `tcsetattr()` to restore terminal state, `TIOCSWINSZ` for window size, `TIOCSCTTY` for controlling terminal
3. The FD numbers of the new slave are `dup2()`'d onto the original FD numbers

**Action**: Add a PTY restoration subsection to the restorer.

---

## 14. Deleted/unlinked temp files

**Raised by**: Gemini (#6)

**The issue**: Agents create temp files, open them, then `unlink()` them. The FD is valid but the path is `(deleted)`. The restorer can't re-open a deleted file.

**Verdict: ADD TO SPEC — good catch**

The checkpoint engine should detect `(deleted)` in `/proc/PID/fd/N` symlink targets. For those FDs, read the file contents via the `/proc/PID/fd/N` path (still works while the FD is open) and include them in the checkpoint. The restorer uses `memfd_create()` to create an anonymous in-memory file and `dup2()`s it to the right FD number.

**Action**: Add to checkpoint engine section.

---

## 15. Go binaries bypass LD_PRELOAD

**Raised by**: Antigravity (#18), Gemini (#4)

**The issue**: Go makes raw syscalls, bypassing libc entirely. The LD_PRELOAD shim won't intercept Go's `connect()`. If Claude Code spawns a Go subprocess (like `gh`), that subprocess's connections bypass the relay.

**Verdict: ACKNOWLEDGE**

This is a real limitation. With Gemini's simplified shim (only intercept `connect()`), it only affects the initial connection setup. The main process (Node.js) is fine. Go child processes lose TCP relay coverage but still get checkpointed/restored — they just reconnect on their own.

For v1, this is acceptable. If it becomes a problem later, `seccomp-bpf` or `ptrace(PTRACE_SYSCALL)` can intercept at the kernel level regardless of language.

**Action**: Add to LD_PRELOAD limitations: "Go binaries make raw syscalls bypassing libc. Their TCP connections won't be proxied through the relay. They fall back to their own reconnection logic after migration."

---

## 16. Relay in-flight data reconciliation

**Raised by**: First reviewer (#7), Codex (high)

**The issue**: Agent sends request → checkpoint happens → API response arrives at relay → runner dies. The restored process already thinks it sent the request. Where's the response?

**Verdict: IMPLEMENTATION — with Gemini's architecture this is simpler**

With the simplified "only intercept connect()" approach, the relay holds real TCP connections. Data flows through real kernel sockets. On restore, the restorer `dup2()`s new sockets connected to the relay at the old FD numbers. The relay's side of the connection still has any buffered data. When the restored process reads from the socket, it gets whatever the relay has.

The edge case is data that was in the kernel's TCP receive buffer on the runner when it died — that data is lost. The relay sent it, the runner's kernel received it, but the process hadn't read it yet and the checkpoint didn't capture kernel TCP buffers. The next read after restore will get whatever arrives *after* the reconnection.

For HTTP APIs with request/response semantics, this means the response to the last in-flight request may be lost. The agent will time out and retry. This is the same behavior as a network interruption.

**Action**: Add one sentence: "Data in the kernel's TCP receive buffer at the time of crash is lost. The agent sees a timeout on any in-flight request and retries."

---

## 17. Checkpoint integrity — checksums

**Raised by**: Hy3 (#7), Ring (#4), Deepseek (#7)

**The issue**: No checksums on checkpoint data. A corrupt checkpoint silently produces a broken restore.

**Verdict: ADD TO SPEC — one line**

Add a CRC32 or xxHash to each checkpoint frame. The standby rejects corrupt frames and requests a new full dump.

---

## 18. NACK / RESYNC in transport protocol

**Raised by**: First reviewer (#9), Ring (#16), Deepseek (#7), Hy3 (#4)

**The issue**: If a checkpoint transfer is interrupted, the standby has a broken incremental chain. No mechanism to say "I need a new full dump."

**Verdict: ADD TO SPEC**

Add ERROR/NACK message type. If the standby detects a gap or corruption, it sends NACK and the runner falls back to a full dump.

---

## 19. ASLR breaks restore

**Raised by**: Minimax (#1)

**Verdict: REJECT**

`mmap(MAP_FIXED)` overrides ASLR. That's what `MAP_FIXED` does — it maps at the exact address you specify, regardless of ASLR. ASLR only affects the kernel's *default* address selection. When you say "put this at 0x7f4a00000000", the kernel does it. CRIU, DMTCP, and every checkpoint/restore tool uses MAP_FIXED for this reason.

---

## 20. `socket()` interception missing

**Raised by**: Deepseek (#1)

**Verdict: REJECT (with Gemini's architecture)**

With the simplified shim that only intercepts `connect()`, we don't need to intercept `socket()`. The process creates a socket normally. When it calls `connect()`, the shim substitutes the destination. The returned FD is the real socket. No tracking needed.

---

## 21. DNS resolution — hostname vs IP

**Raised by**: Ring (#10), Minimax (#7)

**The issue**: The shim intercepts `connect()` which receives a `struct sockaddr` with an IP address. DNS resolution already happened. The relay needs the hostname to resolve DNS locally (for geographic routing etc).

**Verdict: IMPLEMENTATION — minor**

With Gemini's architecture, the shim intercepts `connect()` and redirects to the relay. The relay receives the resolved IP. This is fine — the relay connects to that IP. If DNS returns a different IP in a different region, that's actually what you want — the relay was always connecting to the IP the process intended.

If the relay needs to re-resolve after restart, it can intercept at the `getaddrinfo()` level instead. But for v1, passing the IP through is correct.

---

## 22. Shadow memory merging on standby

**Raised by**: Gemini (#3)

**The issue**: Instead of replaying 20 incrementals during restore, the standby should merge them into a single memory image as they arrive. Restore becomes a single mmap.

**Verdict: IMPLEMENTATION — good optimization**

This is a great performance optimization but doesn't need spec language. The standby maintains a merged image in memory/tmpfs. Implementation detail.

---

## 23. CPU feature compatibility

**Raised by**: Minimax (#14)

**The issue**: If runner has AVX-512 and standby doesn't, restored vector registers may be invalid.

**Verdict: ACKNOWLEDGE**

Add to assumptions: "Runner and standby should have compatible CPU architectures and feature sets. Cross-architecture restore (e.g., AVX-512 → non-AVX-512) is not supported."

---

## 24. /tmp for checkpoint dir

**Raised by**: Ring (#14)

**The issue**: `/tmp` is tmpfs, cleared on reboot. Checkpoints vanish.

**Verdict: MUST FIX**

Change default to `/var/tmp/2pls/PID` (survives reboot) or `~/.local/state/2pls/PID`.

---

## 25. zstd in CLI but not in build deps

**Raised by**: Cursor (#7)

**Verdict: MUST FIX — minor**

Either add `libzstd-dev` to build deps or drop zstd from v1 and just ship LZ4. LZ4-only for v1 is simpler.

---

## 26. liblz4 — link dynamically or vendor it?

**Raised by**: First reviewer (#11), Codex (low)

**The issue**: "Zero runtime dependencies beyond libc" conflicts with linking liblz4.

**Verdict: MUST FIX — just vendor it**

LZ4 is ~500 lines of BSD-licensed C. Vendor it into the project. Static link. The "zero deps" claim holds.

---

## 27. `2pls check` dry-run mode

**Raised by**: Sonnet (#11)

**Verdict: ADD TO SPEC — good idea**

`2pls check --pid PID` reports: soft-dirty support, thread count, exotic FDs, static linking, ptrace permissions, estimated checkpoint size. Cheap to build, huge for UX.

---

## 28. Pre-checkpoint hooks

**Raised by**: GLM (#6)

**The issue**: `--pre-checkpoint-hook "git add -A && git commit"` to sync filesystem state with process state.

**Verdict: ACKNOWLEDGE — good idea for v2**

Not essential for v1 but worth a sentence: "Future: optional pre-checkpoint hooks for filesystem sync."

---

## 29. 0pty references undefined

**Raised by**: Hy3 (#12), Ring (#15)

**Verdict: MUST FIX — minor**

Add a one-line definition: "0pty is a companion tool for remote terminal management."

---

## 30. Protocol version in handshake vs every frame

**Raised by**: First reviewer (#14)

**Verdict: IMPLEMENTATION**

Move to handshake only. Saves a byte per frame, cleaner design. Implementation detail.

---

## 31. Yama ptrace_scope — don't need root for own children

**Raised by**: GLM (#7), Minimax (#6), Cursor (#5)

**The issue**: If 2pls *spawns* the process (not --pid), it's the parent. Yama ptrace_scope=1 allows parents to ptrace children without root.

**Verdict: MUST FIX — this is great news**

The spec should say: "When spawning a new process (`2pls run -- command`), no elevated privileges are needed — parents can ptrace their children by default. Root or `CAP_SYS_PTRACE` is only required for `--pid` mode (attaching to an existing process)."

This makes the tool much more accessible for the common case.

---

## 32. Config file

**Raised by**: Ring (#15)

**Verdict: REJECT for spec**

Not needed for v1. The CLI flags are sufficient.

---

## 33. Multiple simultaneous processes

**Raised by**: Ring (#12)

**Verdict: REJECT for v1**

Explicitly out of scope. The spec already says "single process tree."

---

## 34. Bandwidth throttling

**Raised by**: Sonnet (#18)

**Verdict: REJECT for v1**

Premature optimization. The adaptive interval already backs off when bandwidth is constrained.

---

## 35. Checkpoint encryption at rest

**Raised by**: Sonnet (#20)

**Verdict: REJECT for v1**

The checkpoints live in /var/tmp with standard file permissions. If you need at-rest encryption, use dm-crypt/LUKS. Not 2pls's job.

---

## Summary — Changes Needed

### MUST FIX (spec is wrong)
1. Restorer architecture — parent writes to stopped child, not self-overwrite
2. Multi-threaded process support — enumerate /proc/PID/task/, freeze all TIDs
3. Shim simplification — only intercept connect(), restorer handles reconnection via dup2()
4. TLS claim — relay is a byte proxy, not TLS terminator (this is a security advantage)
5. Shim-to-relay transport — TCP during normal operation, not Unix socket
6. Freeze time estimate — 10-60ms, not 1-5ms
7. Monotonic clock — use CLONE_NEWTIME on restore
8. Default checkpoint dir — /var/tmp/2pls/, not /tmp
9. zstd — drop from v1, LZ4 only, vendored
10. Permissions — no root needed when spawning (Yama scope allows parent→child ptrace)
11. Define 0pty

### ADD TO SPEC (real gaps)
1. Assumptions section — same OS, same libraries, same paths, compatible CPU
2. vDSO handling — capture and restore at original address
3. Split-brain / epoch IDs
4. Heartbeat interleaving with chunked checkpoint frames
5. PTY restoration details
6. Deleted/unlinked file handling (memfd_create)
7. Checkpoint frame checksums
8. NACK/RESYNC message type
9. `2pls check` dry-run mode
10. In-flight data loss note

### ACKNOWLEDGE (add a sentence)
1. Relay latency tradeoff
2. Go binary limitation
3. CPU feature compatibility
4. Pre-checkpoint hooks (future)

### REJECT
1. ASLR breaks restore (MAP_FIXED overrides ASLR)
2. socket() interception needed (not with simplified shim)
3. Config file (v1 doesn't need it)
4. Multiple processes (out of scope)
5. Bandwidth throttling (adaptive interval handles it)
6. At-rest encryption (use LUKS)
