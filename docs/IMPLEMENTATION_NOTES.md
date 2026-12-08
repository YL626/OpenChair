# OpenChair Implementation Notes

Supplement to `DESIGN.md`. `DESIGN.md` is authoritative; if the two disagree, `DESIGN.md` wins and this file is corrected. These notes hold low-level detail removed from the design document. Everything here is **[REVIEW]**: the architecture is team-agreed, but byte-level and API-level details await technical review by the owning and consuming partner. **Implementation status.** Host-tested on Linux with SIMULATED inputs: the sample codec (S1), the ADS1115 light reader (S2, against a fake I2C bus), the IPC control codec and transport (S3A), and the hub receiver and per-source state machine (S3B), and a three-process SIMULATED run of hub plus two reader roles over real sockets (S3C, section 9a), and the SIMULATED hub-to-`oc_store` capture (M3-A, section 9b). The VL6180X reader and its adapter (host-tested against a fake sensor; completed in section 9n), and the LIVE input backends for both readers (M3-B, section 9c; host-tested against fakes only). The spawn primitive for the supervisor (`oc_spawn`, S4 slice 1, section 9d; host-tested), its fallback log (`oc_fallback_log`, S4 slice 2, section 9e; host-tested), and the control-channel message codec (`oc_ctl_msg`, S4 slice 3, section 9f; host-tested). the control-channel transport, child integration and the supervisor role (S4 slice 4, section 9g; host-tested, SIMULATED), the recovery policy (S4 slice 5A, section 9h) and reader crash/hang recovery (S4 slice 5B, section 9i; host-tested, SIMULATED), hub crash/hang recovery with re-authorization of surviving readers (S4 slice 5C, section 9j; host-tested, SIMULATED), reconciliation, critical lifecycle logging and protocol-failure policy (S4 slice 5D, section 9k; host-tested, SIMULATED), orderly shutdown with SHUTDOWN and bounded escalation, parent-death handling and test-harness process cleanup (S4 slice 6, section 9l; host-tested, SIMULATED). The S5 optical analysis (sections 11-12; host-tested, synthetic only), its position-gated use in the hub through `oc_fusion` and `oc_position` (S6, sections 14-15; SIMULATED fusion-test path only), the controller registry, diagnostic decision and persistent result store (S7, sections 17-18), the UI model and its hub adapter with host text backends (S8-S9, sections 20-22), and the supervised application, data-plane fixes, instrumentation, soak tooling and evaluation harnesses (S10, sections 24-34); all host-tested with SIMULATED or SYNTHETIC input. Consolidated with `main` (#50 storage-health corrections, #32 review fixes, #58, #59) on `YL626-integration` by a Strategy B merge. Not implemented: a verified controller profile (automatic LIVE diagnosis stays disabled), the PiTFT/GPIO UI backends, and the deployed application. Nothing here has been measured or verified on the Raspberry Pi hardware; passing host tests shows logic only. **[MEASURE]** marks values that need hardware data.

## 1. oc_sample wire format

Raw counts only; derived values are never sent. A sample is 24 bytes, little-endian, produced and parsed by explicit encode/decode functions (never a struct `memcpy`) with a compile-time size assertion:

| Offset | Size | Field | Notes |
|---|---|---|---|
| 0 | 8 | `t_mono_ns` | `CLOCK_MONOTONIC` when the I2C read returns. The ADS1115 conversion finished earlier; the offset is bounded by the data rate **[MEASURE]** |
| 8 | 4 | `seq` | Per source and instance, from 0, +1 per sample attempt |
| 12 | 1 | `source` | 1 LIGHT, 2 DISTANCE |
| 13 | 1 | `origin` | 1 LIVE, 2 SIMULATED, 3 REPLAYED |
| 14 | 1 | `status` | 1 OK, 2 SATURATED, 3 NACK, 4 TIMEOUT, 5 RANGE_ERR, 6 STALE, 7 IO_ERR (approved by Kacper as a shared status in the PR #52 review, 2026-12-07 UTC) |
| 15 | 1 | reserved | Must be 0 |
| 16 | 4 | `value` | i32: signed ADC counts, or millimetres. 0 when `status` is not OK |
| 20 | 4 | `aux` | u32: ADS1115 config word, or raw VL6180X status code **[MEASURE]** |

Every IPC message has a 4-byte envelope: version u8, type u8, payload length u16. Types: HELLO, HELLO_ACK, HELLO_REJECT, SAMPLE, BYE. A SAMPLE message is 28 bytes. **Status 7, IO_ERR (S2, issue #14; shared change, approved by Kacper in the PR #52 review; his VL6180X driver also uses it).** A read failed for a reason that is neither a NACK nor a timeout (EIO, EBUSY, arbitration loss, config readback mismatch). Values 1-6 are unchanged. `OC_PROTO_VERSION` stays 1 during this development phase, so a decoder built without IO_ERR support rejects status 7 as malformed (`-EBADMSG`) and is incompatible with this sender; all builds must be updated together. A version bump is a team decision to revisit before any release or soak. As with every non-OK status, `value` must be 0.

The receiver rejects and counts unknown enum values, a nonzero reserved byte, a wrong length, and an unsupported version (closing the connection on the last).

**Control messages (S3A, `include/oc_ipc_msg.h`).** Same envelope (version 1, type, payload length u16 LE) and the same explicit little-endian encoding. Each type has exactly one legal payload length and a datagram must be exactly `4 + payload_len` bytes. Every reserved byte must be 0. The largest defined datagram is 28 B (SAMPLE).

| Type | Payload | Layout (offset: field) |
|---|---|---|
| HELLO (1) | 20 B | 0: `source` u8 (1 LIGHT, 2 DISTANCE); 1: `origin` u8 (1 LIVE, 2 SIMULATED, 3 REPLAYED); 2-3: reserved; 4: `session_id` u64 (nonzero); 12: `instance` u32; 16: `pid` u32 (declared) |
| HELLO_ACK (2) | 16 B | 0: `session_id` u64 (echo); 8: `instance` u32 (echo); 12: `source` u8 (echo); 13-15: reserved |
| HELLO_REJECT (3) | 8 B | 0: `reason` u16; 2-3: reserved; 4: `detail` u32 (0 for now) |
| BYE (5) | 4 B | 0: `reason` u16 (1 NORMAL, 2 SHUTDOWN, 3 ERROR); 2-3: reserved |

REJECT reasons: 1 MALFORMED, 2 BAD_SOURCE, 3 BAD_ORIGIN, 4 SESSION_MISMATCH, 5 PEER_CRED, 6 DUPLICATE_SOURCE, 7 STALE_INSTANCE, 8 NOT_READY. Values 6 and 7 are defined on the wire but need hub state, so they are first produced by the S3B hub, not by the stateless check. The existing `oc_msg_header_decode` still accepts any length for these types; the exact lengths are enforced by `oc_ipc_msg_decode`, which is what the transport uses.

**Receive errors.** A datagram of the wrong length (`-EMSGSIZE`), unknown type, wrong payload length for its type, nonzero reserved byte or illegal enum (`-EBADMSG`) is consumed whole and counted; the connection stays synchronized and usable. An unsupported version (`-EPROTONOSUPPORT`, checked first and for any size) is connection-fatal: the receiver closes without a reply.

## 2. Session and instance handling

- The supervisor draws a random 64-bit `session_id` with `getrandom` at startup and gives each spawned child an `instance` number from a per-session counter, passed on the command line.
- The child sends both in HELLO, with its source, input mode (`origin`: LIVE, SIMULATED or REPLAYED) and its own pid; the protocol version is in the envelope. The hub rejects any sample whose `origin` differs from the declared mode (checked per connection in S3B).
- The stateless HELLO check (`oc_ipc_hello_check`) compares, in this order: peer uid and, when enabled, the declared pid against `SO_PEERCRED` (PEER_CRED); `session_id` (SESSION_MISMATCH); the source is known and permitted (BAD_SOURCE); the origin equals the one expected for that source (BAD_ORIGIN). The expected origin is configured **per source**, so a development session may mix origins (for example LIVE light with SIMULATED distance). A mixed-origin session cannot count as M3's two-LIVE-sensor evidence. `SO_PEERCRED` shows which local process connected; it does not show that the data is a genuine sensor measurement.
- `session_id` 0 is reserved and rejected. `instance` 0 is a legal value (the per-session counter may start at 0). Whether an instance is stale, a duplicate or a restart is decided by the hub from its per-source state (S3B).
- A sample is identified by `(session_id, source, instance, seq)`.
- A new `instance` for a source means the reader restarted. The hub resets that source's filter and baseline state, abandons any in-progress capture, and records the discontinuity.
- A `seq` gap within one instance means loss, including samples dropped while the hub was away. The hub counts the gap and rejects a capture that spans it.

## 3. IPC connection lifecycle

1. The hub's runtime directory (mode 0700, created by the caller) must be owned by the effective uid with no group/other write bit. `oc_ipc_server_open` creates a `SOCK_SEQPACKET|SOCK_CLOEXEC|SOCK_NONBLOCK` listening socket there (chmod 0600) and records the socket file's device and inode. An existing path is only replaced if it is a socket owned by us with no listener (a connect probe returns `ECONNREFUSED`); a live server gives `-EADDRINUSE`; any other file type, including a symlink, is refused and never unlinked. On close the path is unlinked only if it is still that same socket file. The supervisor runs one hub at a time.
2. A reader connects (nonblocking; a full backlog gives `-EAGAIN`, an in-progress connect is completed with `poll` and `getsockopt(SO_ERROR)`, and the peer's uid must be ours) and sends HELLO. The hub checks the version, framing, `SO_PEERCRED`, session, source, origin and instance, then replies HELLO_ACK or HELLO_REJECT with a reason code. The reader's `oc_ipc_client_handshake` applies one `CLOCK_MONOTONIC` deadline to completing the connect, sending HELLO and receiving the reply, succeeds only for a HELLO_ACK that echoes its `session_id`, `instance` and `source`, reports a REJECT with its reason, and closes the connection on any failure.
3. The reader sends SAMPLE messages with `MSG_DONTWAIT|MSG_NOSIGNAL`. If the socket is full or disconnected, it drops the sample, increments `tx_dropped` exactly once, and keeps its I2C loop on schedule. There is no userspace queue. The bound on unread data is the sender's `SO_SNDBUF` (requested 16 KiB, so 32 KiB effective [MEASURE]): the kernel refuses a send once it is full, so at most `SO_SNDBUF / 28 + 1` samples are ever queued (the real count is far lower because of per-datagram kernel overhead); the library does not rely on `net.unix.max_dgram_qlen` for the bound, though a smaller sysctl could lower the capacity further. Control messages are never dropped silently: a full buffer returns `-EAGAIN` to the caller. On the development kernel (Linux 6.18, WSL2) 43 samples were accepted before `-EAGAIN`.
4. On EOF or `ECONNRESET` the reader reconnects with backoff (100 ms doubling to 2 s) and sends a new HELLO with the same instance. `seq` keeps counting, so the gap is visible to the hub.
5. When a reader exits or its connection closes, the hub marks that source disconnected and the system degraded. The supervisor restarts the reader with a new instance; the new connection resets the source (section 2).
6. When the hub restarts, readers see EOF and follow step 4.

### Hub rules (S3B, `include/oc_hub.h`, `include/oc_hub_seq.h`)

**Source states.** UNAUTHORIZED -> (authorize) -> AWAITING -> (valid HELLO, ACK sent) -> ACTIVE -> (EOF, reset, BYE, abuse, version error) -> DISCONNECTED -> (HELLO, same instance, ACK sent) -> ACTIVE. Authorizing a higher instance moves ACTIVE or DISCONNECTED to AWAITING and closes an active connection (SUPERSEDED). A source is **available** only in ACTIVE; the hub is **degraded** while any authorized source is not ACTIVE (a startup grace period is policy for S4/UI). A source becomes ACTIVE only after its HELLO_ACK was sent successfully; if that nonblocking send fails the connection is closed and the source, tracker and generation stay as they were.

**Authorization.** The supervisor runs in another process, so it sends the hub an AUTHORIZE command over the control channel (format in section 9f; the hub-side handling is slice 4); the hub process then calls `oc_hub_authorize(source, instance)` locally. A HELLO is accepted only if its instance equals the authorized one (otherwise STALE_INSTANCE, whether lower or higher); an unauthorized source answers NOT_READY. Authorizing the same instance again is a no-op, a lower one than any authorized before is `-ESTALE`, instance 0 is valid. The tracker is reset only when the first HELLO of a new instance is ACKed (`generation` + 1); until then the old history stays readable.

**HELLO check order.** `oc_ipc_hello_check` (peer, session, source, origin), NOT_READY, STALE_INSTANCE, DUPLICATE_SOURCE, then ACK. Duplicate resolution is bounded: the incumbent connection is serviced only within its own remaining per-step budget; if it is then conclusively closed the newcomer is admitted, otherwise it is rejected with DUPLICATE_SOURCE and retries later. REJECT `detail` stays 0.

**Sequence accounting (per source and instance).** Sequence numbers count every sample *attempt*, so a failed acquisition arrives as a sample with a non-OK status and consumes its number; a sample the reader could not transmit leaves a gap. Comparisons use modular u32 distance `d = seq - (last + 1)`: `d = 0` in order; `0 < d < 2^31` GAP (accepted, `d` numbers added to `lost`); `seq == last` DUPLICATE; anything else behind REGRESSION. Rejected samples are counted and change nothing else. A first sample with a nonzero seq makes that many numbers `unobserved_prefix`, which is not confirmed loss (a restarted hub meets a running reader). A u64 `logical_last` extends the position across wraps so that `accepted + lost + unobserved_prefix == logical_last + 1` always holds.

**Timestamps.** For accepted samples only, a `t_mono_ns` smaller than the previous accepted sample's is flagged (`ts_backwards` in the callback, counted per instance); the sample is not altered or rejected and is not a strike. Equal values are not backward. The state resets with a new instance and survives a same-instance reconnect (`CLOCK_MONOTONIC` is system-wide). Analysis must reject any capture during which `lost`, `ts_backwards` or the generation changed.

**Abuse score.** Per connection: +1 for a malformed or oversized datagram, a sample whose source or origin differs from the HELLO, a duplicate or regressed seq, or a message type not allowed in the state; -1 (floor 0) per 64 valid datagrams; at 8 the hub sends BYE(ERROR) and closes. A gap, a non-OK status or a backward timestamp is never a strike. An unsupported version closes the connection at once with no reply.

**Scheduling.** Single-threaded `poll`. Each step reads at most `batch` datagrams per connection, starting at a rotating slot, so a noisy reader delays another by at most one batch; POLLHUP does not lift the budget, and for EOF/reset every queued datagram is read and delivered before SOURCE_DOWN (not for SUPERSEDED, SHUTDOWN, ABUSE, or data queued behind a BYE, which are discarded unread). ACTIVE means a valid connection, not that usable data is flowing: a reader restarted without a new instance has its samples rejected as regressions and is cut off after 8 strikes; `seq.regressions` and ABUSE closes are the evidence. A hub with no source authorized is not reported degraded. At most 4 connections wait for HELLO (each for `hello_timeout_ms`) and 2 are active; further connections are accepted and closed at once (shed). Callbacks run inside the hub's calls, may not call back into it (`-EDEADLK`), and are the only way samples leave: the hub keeps no queue and issues no diagnostic result.

## 4. Descriptor handling across fork and exec

- The supervisor opens every descriptor with `CLOEXEC`/`O_CLOEXEC`.
- For each child it creates a control `socketpair(AF_UNIX, SOCK_SEQPACKET|SOCK_CLOEXEC)`. After `fork`, the child puts its end on fd 3 without `CLOEXEC` (`dup2`, or an explicit `fcntl` clear when that end already is fd 3; section 9d), closes all other descriptors above 3 (`close_range` where available, otherwise a `/proc/self/fd` sweep), then calls `exec`.
- A child therefore starts with exactly fds 0, 1, 2 and 3, and opens its own sensor, socket and file descriptors afterwards. The supervisor closes its end of the pair when it reaps the child.
- The control channel carries the 1 Hz heartbeat (RSS, counters, state) and events from child to supervisor, and AUTHORIZE (hub only) and SHUTDOWN from supervisor to child; message formats in section 9f.
- Test: after `exec`, a child lists `/proc/self/fd` and the set must equal {0,1,2,3}; across 100 restarts the supervisor's own descriptor count must not grow.

## 5. Storage layout

Initial layout, owned by Kacper and changeable under the `DESIGN.md` interface.

- **Streams:** evidence (4 MiB segments, at most 16 = 64 MiB cap) and trace (2 MiB segments, at most 16 = 32 MiB ring). Names `NNNNNNNN.seg` in a directory per stream.
- **Segment:** header (magic, format version, segment id, first record seq); records; footer once sealed (record count, last record seq).
- **Record:** magic, type, version, payload length, record seq (contiguous across segments), payload, CRC32 over header and payload. All little-endian. Types: EVENT, HEARTBEAT, RESULT, SAMPLES (a batch from one source and instance).
- **Provenance block** at the start of each payload: `kind` (SENSOR, DERIVED, SYSTEM), `origin` (LIVE, SIMULATED, REPLAYED, MIXED, NONE), `session_id`, `instance`, emitter.
- **New segment protocol:** write header, `fdatasync`, `fsync` the directory, then append. **Sealing:** write footer, sync, then open the next segment. Deleting a segment is followed by a directory sync.

## 6. oc_store API

Single-writer, not thread-safe, used by the hub only. Data states: *buffered* (process memory), *written* (`write()` returned), *durable* (sync succeeded), *uncertain* (sync failed).

| Call | Behavior |
|---|---|
| `open(cfg, &report)` | Opens or creates streams and runs recovery (section 7). Report: records kept, torn bytes dropped, damaged segments, last durable seq. |
| `append(stream, type, prov, payload, len, flags, &seq)` | Copies the payload, assigns the record seq; the record is buffered. `FORCE_SYNC` writes and syncs before returning. Returns an error once FAILED. |
| `tick(now)` | Called by the hub at least every 100 ms; writes and `fdatasync`s when 32 records or 500 ms have accumulated, advancing records to written, then durable. |
| `sync(&durable_seq)` | Writes and syncs everything pending; on success every record ≤ `durable_seq` is durable. |
| `status(&st)` | State (OK or FAILED), counts of buffered, written, durable and uncertain records, last errno. |
| `read(stream, from_seq, visit)` | Calls `visit` for each record in order; the record is valid only during the call. |
| `close()` | Syncs, seals the active segment, records the final state. |

*Hub responsibilities:* check every return; treat `append` success as buffered only; pass `FORCE_SYNC` for results, faults, heartbeats and startup records; call `tick` regularly; on FAILED, report via the fallback log, tell the UI results are unsaved, and keep sensing. *`oc_store` responsibilities:* never report durable early; own its copies and bound its memory; block no longer than one sync; report errno and state precisely.

## 7. Recovery procedure

1. List segments per stream in id order; validate each header.
2. For each segment, read records in order, checking magic, length, CRC32 and contiguous record seq.
3. **Newest segment:** truncate at the first invalid record; if its header is not intact, delete it (it was never durably created).
4. **Older sealed segment:** if a record or the footer fails validation, it was damaged, not torn. Keep it unmodified, mark it damaged, and continue with the next segment.
5. Report records kept, bytes dropped, damaged segments, and sequence gaps. Recovery never fabricates records.
6. **After a failed sync:** mark every record not confirmed durable as uncertain, enter FAILED, acknowledge nothing further as durable, and do not retry that descriptor and treat the retry as success. The hub retries `open` with backoff; recovery decides which uncertain records are valid. Nothing is resubmitted silently.

## 8. Batching and fallback log

- **Batching:** `fdatasync` after 32 records or 500 ms, whichever first **[MEASURE]**; `FORCE_SYNC` records sync immediately.
- **Fallback log:** supervisor-owned plain text, independent of `oc_store` code. One line per event, appended with `O_APPEND`, `fdatasync`ed per line, rate-limited to 10 **events**/s (burst 10) with a suppressed-count line, rotated at 4 MiB across at most 4 files **including the active one** (hard bound 16 MiB). **[REVIEW: deviation from the earlier wording "10 lines/s".]** The bookkeeping lines (SUPPRESSED, LOG_OPEN, LOG_CLOSE) are not counted against the limit, so the physical rate is up to about 20 lines/s sustained (section 9e). DESIGN.md §4 only requires "rate-limited", so this needs partner agreement, not a design change; a strict 10 lines/s would require bookkeeping lines to spend tokens, delaying the SUPPRESSED accounting. If writing fails the line goes to stderr. Lines carry the same provenance fields as store records, in text. Implemented as `oc_fallback_log` (section 9e).

## 9. M3 live-capture procedure

1. Start with both readers in LIVE mode; start live-capture mode for 60 s (target; maximum 10 min).
2. The hub persists every received sample from both readers, including non-OK statuses, into the trace stream via `oc_store`, then flushes and syncs.
3. Read back through `read`. For each source check: stored count equals received count; all `seq` gaps are accounted for by drop counters; timestamps are non-decreasing; origin is LIVE.
4. `kill -9` the hub, restart it, confirm `STORE_RECOVER` is reported and repeat the read-back check.
5. Copy the raw files off with a checksum; never edit them. SIMULATED or REPLAYED runs may exercise the path but are labeled as such and cannot satisfy M3.

## 9a. S3C: multiprocess SIMULATED integration

**Scope.** Three real Linux processes (`openchair --role hub|light|distance`) over the S3A transport into the S3B hub. All samples are SIMULATED (deterministic synthetic values from `oc_sim_source`; origin SIMULATED). Not covered, by design: supervisor, fd-3 control channel and authorization messages, automatic restart, heartbeats, hardware, storage, fusion, analysis. The hub's session id and authorized instances are command-line *test configuration* (`--unsupervised-test`), never supervisor authorization.

**Reader counters** (process lifetime; a reconnect never resets them or the sequence): `attempted` equals `sent + unsent_disc + bp_drop + send_fail`, every attempt having exactly one outcome (`unsent_disc`: no open connection, so not handed to the IPC layer; `bp_drop`: `-EAGAIN`; `send_fail`: any other error). `overruns` are ticks that were due but not attempted because the loop was late; they consume no seq and are never counted as samples or drops.

**Reconnect.** 100 ms doubling to 2 s, reset only after a connection stayed up for 1 s (so a hub that ACKs and then cuts a reader off cannot pin it at 100 ms). Permanent HELLO rejects (MALFORMED, BAD_SOURCE, BAD_ORIGIN, SESSION_MISMATCH, PEER_CRED) end the reader with exit 3; NOT_READY, STALE_INSTANCE and DUPLICATE_SOURCE are retried.

**Interruptibility.** One `poll()` waits on a signalfd (signals blocked before it is created), the connection, and the nearest deadline. Shutdown works in every state, including reconnect backoff. **Exception:** `oc_ipc_client_handshake` cannot be interrupted, so a shutdown request arriving during a handshake waits up to `OC_READER_HANDSHAKE_MS` (250 ms); sampling is likewise paused for at most that long, after which late ticks are counted as `overruns`.

**Hub accept errors.** `oc_hub_dispatch` accepts only when the listener's `revents` is set, and a failing accept (EMFILE) leaves the connection in the kernel backlog, so poll would report the listener forever. The runner therefore sets the listener's pollfd to -1 for 50 ms doubling to 1 s after `stats.accept_errors` grows, while established connections and the signalfd are still served; the delay resets after a successful accept. No change to `oc_hub`. Wider recovery stays with S4.

**Evidence channel.** `READY`, `SUMMARY` and the final `SRC` lines use a bounded retry and failure makes the process exit 4; routine `STAT`/`SRC`/`EVENT` lines are one nonblocking write each and are dropped and counted (`log_dropped`) if the pipe is full. No queue exists on either side beyond the pipe itself.

**Limitations (documented, not hidden).**
- *Same-instance respawn.* S3B accepts a HELLO for the authorized instance even from a new process whose sequence restarted at 0. The samples then count as regressions and the connection is cut off after 8 strikes, but nothing keeps the process out permanently: once its own seq passes the hub's `last_seq`, the next sample is an ordinary GAP and is accepted (observed in T7). **S4 must allocate a fresh instance for every spawn.**
- Samples queued behind a BYE, and at SUPERSEDED/SHUTDOWN/ABUSE closes, are discarded unread (S3B behaviour, unchanged).
- Samples that a reader fails to send *after* its last delivered sample leave no gap at the hub.
- A reader's stdout pipe being closed by the collector turns critical reports into failures (exit 4) by design.

**Tests.** `tests/test_multiproc.c` (core, in `make test` / `make asan`): T1 no-hub backoff; T2 handshakes, distinct pids; T3 two separately counted streams; T4 backpressure with `SIGSTOP` on the hub; T5 same-process reconnect (`SIGUSR1`); T6 `SIGKILL` of one reader; T9 shutdown with exact accounting (hub accepted == reader sent); T11 shutdown during backoff. `tests/test_multiproc_stress.c` (separate): T7 same-instance respawn; T8 descriptor exhaustion. No assertion depends on a kernel queue capacity; waits are predicates under monotonic deadlines scaled by `OC_TEST_TIME_SCALE`; CPU and exact descriptor-count checks are skipped under Valgrind (`OC_TEST_UNDER_VALGRIND`).

**Observed on the development machine (WSL2, Linux 6.18, GCC 15; SIMULATED; single runs unless noted; not hardware).** Wall time: core suite about 7 s, stress about 13 s, `make asan` about 27 s, `make memcheck-multiproc` about 11 s. T1: 5 connect attempts in 1.6 s with no hub (ladder 100/200/400/800 ms), reader CPU 0-1 ticks. T4: 57-60 `bp_drop` before the hub resumed (the queue depth is a kernel detail and is not asserted). T8: 28-29 hub loop iterations and 3 accept errors in a 1 s window while exhausted; with the listener mask deliberately removed (mutation check) the same window showed 542,990 iterations and 100 CPU ticks, which is what the test is designed to catch. T9: hub `accepted` equalled the reader's `sent` exactly after an orderly stop. Mutation checks confirmed that restarting seq on reconnect, dropping an outcome counter, removing the listener mask, and ignoring signals during backoff each make the suites fail.

**Placeholders / unmeasured.** Handshake timeout (250 ms), stable-connection threshold (1 s), accept backoff constants and the default periods are chosen values, not tuned. Nothing here was measured on the Raspberry Pi.

## 9b. M3-A: hub-to-`oc_store` capture (SIMULATED, software-only)

**Scope.** The hub's accepted samples are stored through the real `oc_store` (Kacper's code, unchanged) in `OC_STREAM_TRACE`, then verified by read-back. SIMULATED input only: this exercises the integration that LIVE M3 will use and is **not M3 evidence**. Not covered: LIVE sensors, the VL6180X reader, the supervisor and its fallback log, ext4/SD-card behaviour, power cuts.

**Record layout** (`include/oc_capture_fmt.h`). One `OC_REC_SAMPLES` record per sample. Payload: `u8 fmt=1, u8 source, u16 count` (little-endian, explicit shifts), then `count` x the 24-byte `oc_sample_encode` output; M3-A writes `count == 1`, the decoder accepts 1..32. Provenance: `kind SENSOR`, `origin` = the samples' origin, `emitter` 1 (light reader) or 2 (distance reader), `flags 0`, `instance` and `session_id` of the reader. The decoder cross-checks header source, sample source/origin, kind, emitter and flags against each other. `oc_store` assigns a **u64 record seq** per stream; each sample carries its reader's **u32 sample seq** (wraps). They are different numbers and are never mixed; every comparison of sample seqs is wrap-safe (`d = cur - prev` in u32, valid if `0 < d < 2^31`).

**Window.** `ARMED` until both sources have had `SOURCE_UP` (and no later `DOWN`) *and* sent a sample within `fresh_ms` (default 1000 ms, configurable; a policy value, not a measured rate). The window then opens at that sample and lasts `duration_ms` (default 60 000, maximum 600 000). Arming times out after `arm_timeout_ms` (default 30 000). Samples outside the window are counted as `pre_window`/`post_window` and never stored.

**Accounting.** Inside the window `accepted_window = append_ok + append_fail + accepted_not_stored`. `oc_store_tick` and `oc_store_sync` failures are counted separately (`tick_fail`, `sync_fail`), not as append failures. After a failure the consumer stops calling the store, keeps receiving, and counts every further sample as `accepted_not_stored`; nothing is retried and uncertain records are never reported durable.

**PASS requires:** no failed or skipped storage attempt; both sources up, fresh, **never silent for longer than `fresh_ms` inside the window** (measured from the window start, between samples, and to the window end; `SOURCE_STALLED` otherwise, so a connected but stalled sensor cannot pass on one sample), steady (one session/instance, no `SOURCE_DOWN` in the window) and with non-decreasing timestamps; final `status`: durable == stored, nothing uncertain, `durable_seq` at the last stored record; and two read-backs (same handle after sync, then after close + reopen) that each find exactly `append_ok` samples per source, contiguous record seqs, only this capture's records (reads start at this capture's first record seq, so earlier records in a reused directory are excluded), identical provenance, increasing wrap-safe sample seqs whose skipped numbers equal the hub's reported gaps, and the same FNV-1a content digest. The digest is a cross-check, not a proof of equality; the tests compare decoded fields and encoded bytes directly.

**Event loop.** The consumer is synchronous and unqueued. `oc_store_append` is a bounded copy into `oc_store`'s 256 KiB buffer, but an append can write when that buffer fills or roll a segment over, and `oc_store_tick` can `fdatasync` every 32 records or 500 ms (`DESIGN.md` §4); the hub loop runs `oc_capture_tick` at least every 50 ms, also with no data. While the hub is blocked in the filesystem the readers keep sending without blocking and may drop samples: visible as hub `lost`/gaps and reader `bp_drop`, and **no claim is made that every transmitted sample is received during a stall**. Callback, append, tick and the finish step are timed (`CAPLAT`: max, total and counts over 1/10/100 ms). A rollover is part of the append that triggers it and cannot be isolated from outside `oc_store`; the append maximum includes it. If measured Pi stalls exceed reader headroom, a separate store process becomes the next step; it needs the team's agreement and is not implemented.

**Limitations.** (1) `oc_store_open` mutates files during recovery, so the verification reopen, and any restart, is itself a recovery event; two reports need not match. (2) Storage stops at the window end; the hub keeps running and receiving afterwards, and later samples are only counted as `post_window`. (2b) Freshness at arming must come from a sample of the *current* connection: `SOURCE_UP`/`SOURCE_DOWN` discard earlier credit. (3) The hub does not reopen the store after a failure; that, and the fallback log, are S4. (4) The temp-file test directories are deleted only if the harness created them and a marker file is still present; the capture directory is kept when a run fails.

**Tests.** `test_capture_fmt` (codec), `test_capture` (in-process, real `oc_store`, synthetic hub callbacks with a fake clock: exact read-back by fields and bytes, wrap through `UINT32_MAX`, gaps, non-OK samples, arming and timeout, source loss, instance change, backwards time, foreign records injected into the trace, tick schedule, reused directory, open failure), `test_capture_faults` (link-time wrappers: tick, append and final-sync failures, no retry, no durable claim), and the dedicated multiprocess suite `test_multiproc_capture` (M1 normal capture; M2 reader killed mid-capture; M3 arming timeout; M4 real `EFBIG`; M5 hub `SIGKILL`: records up to the last durable watermark the harness observed are verified from the recovered store, then the hub is restarted on the same directory). The independent verifier opens the store itself and checks every record against the readers' deterministic generator.

**Observed on the development machine (WSL2, tmpfs `/tmp`, Linux 6.18; SIMULATED; single runs; not hardware).** M1: 5 s window, 1500 records stored (light 1000, distance 500 of which 50 non-OK), durable 1500, both read-backs 1500, PASS. M5: the harness saw durable watermark 315 with 329 records appended; after `SIGKILL` recovery kept exactly records 0..315 (torn bytes 0) and the restarted capture started at seq 316 and passed. M4: with a real 100 000-byte file limit the store failed with `EFBIG` on a tick; later samples were counted as not stored, the hub kept receiving, and recovery kept 1562 records of which 1552 had been durable. Latencies on tmpfs (callback max roughly 50-130 us across runs, append about 40 us, tick about 80 us) say nothing about an SD card; **[MEASURE]** on the Pi.

## 9c. M3-B: LIVE input backends in the reader processes (host-tested; not run on the Pi)

**Scope.** `openchair --role light|distance --input live` reads the real ADS1115 (`oc_light`) or VL6180X (`oc_distance`) through `oc_i2c_linux`, replacing `oc_sim_source` as the sample source; everything downstream (IPC, hub, `oc_capture`, `oc_store`) is unchanged. `--input sim` and the `--simulate` alias behave as before. **No LIVE reading has been taken on the Pi.** M3 evidence still needs the procedure in section 9 on the assembled hardware.

**Backend** (`include/oc_reader_backend.h`). One per reader process, opened before the first connection, kept across reconnects, closed on every exit. It owns the sample sequence: the adapters already assign `seq` (one per attempt, success or failure) and the SIM backend keeps its own counter, so the reader loop has none and cannot overwrite an adapter's `seq`. Origin and timestamp also come from the backend (`bus.origin`, copied at init; timestamp after the attempt). The I2C descriptor is opened once per reader lifetime (`O_CLOEXEC`) and is released by `finish()` on every path after the open; a zeroed or closed backend never closes fd 0.

**Errors.** A sensor failure is a non-OK sample (NACK / TIMEOUT / IO_ERR / RANGE_ERR, value 0), sent and counted like any other (`non_ok=` in STAT/SUMMARY). The VL6180X adapter re-runs its setup after any failed attempt (unplug/replug recovery). Only a failed clock ends the process (exit 4): a sample without a timestamp is not fabricated. A LIVE input that cannot be opened (missing device, not an I2C adapter) is exit 3 before connecting; there is no fallback to simulation at any point.

**Origin.** The mode is mandatory on every role. The hub sets the expected origin for both sources, the capture's `expected_origin` and its per-sample check from `--input`; readers put the backend's origin in HELLO. A mismatch is a permanent `BAD_ORIGIN` rejection (reader exit 3). READY/STAT/EVENT/SUMMARY and the hub's SRC/CAPTURE/CAPRESULT/STORE_FAIL lines carry `origin=LIVE` or `origin=SIMULATED` accordingly; LIVE readers also print `i2c_dev=` in READY. Fault injection (`--fault-every`, `--drop-conn-on-sigusr1`, `--test-fd-headroom`, `--test-fsize-limit`) is rejected with `--input live`.

**Periods.** Defaults: light 20 ms (a single-shot 128 SPS conversion takes about 8 ms, [MEASURE]), distance 150 ms in LIVE mode (a measurement takes up to about 55 ms and the deadline is 100 ms, [MEASURE]); simulated defaults are unchanged (20 / 50 ms). A blocking sensor call can delay signal handling and the loop; late ticks are counted as `overruns`, never faked.

**Tools.** `tools/light_probe.c` (`make probe-light`, `docs/light_probe.md`) is the ADS1115 counterpart of `distance_probe`: raw CSV, no IPC.

**Tests.** `test_role_args` (modes, conflicts, restrictions), `test_reader_backend` (selection, seq ownership across failures and recovery, origin from the bus, clock failure, no descriptor left after a failed open; fakes only), and `test_multiproc_live`: L1 LIVE hub rejects a SIMULATED reader; L2/L3 LIVE reader refuses a missing or non-I2C device; L4 labels; L5/L6 run the real reader loop (`oc_role_reader_run_backend`) over a **fake** bus whose origin is set to LIVE **only to exercise enforcement mechanics**: accepted by a LIVE hub, reconnect keeps the adapter and sequence, a scripted NACK stream stays honest, and a LIVE-labelled capture passes. Nothing in these tests is hardware evidence.

## 9d. S4 slice 1: `oc_spawn` (host-tested; no supervisor yet)

**Scope.** The fork/exec primitive the supervisor will use (`include/oc_spawn.h`, `src/oc_spawn.c`, `src/oc_fd_sys.c`). It implements section 4 for one child. It does not decide what to launch, restart policy, heartbeats or control messages; it has no caller in `openchair` yet. The manual `--role hub|light|distance` entry points are unchanged.

**Sequence.** Check that fds 0-2 are open (`-EBADF`, stage STDIO); `socketpair(AF_UNIX, SOCK_SEQPACKET|SOCK_CLOEXEC)`; an `O_CLOEXEC` exec-status pipe; block all signals; `fork`; restore the parent's mask. Child, async-signal-safe only: control end onto fd 3 without `FD_CLOEXEC`; close every fd >= 4 except the status pipe; default dispositions and an empty mask; `execv`. Parent: read the status pipe to EOF.

**Descriptor collisions.** The child receives the lower-numbered socketpair end, so with fd 3 free that end *is* fd 3. `dup2(3, 3)` would leave `SOCK_CLOEXEC` set and exec would close the channel, so that case clears `FD_CLOEXEC` with `fcntl`. If the parent holds an unrelated fd 3, `dup2` replaces it in the child only. The status pipe's write end is always >= 6 when 0-2 are open (socketpair then pipe2 take the lowest free slots); the child would move it to >= 5 otherwise, a defensive guard that does not run in practice. Before sweeping, the child closes its copy of the parent's end and, if it was not fd 3, the original socket number, so the fallback's `open("/proc/self/fd")` has a free slot whenever the parent could create its four descriptors. It also clears `FD_CLOEXEC` on 0-2, so a caller that set it still gives the child open stdio.

**Closing inherited descriptors.** `close_range(2)` through a raw syscall (glibc only wraps it from 2.34; Raspberry Pi OS releases differ). On any failure, including `ENOSYS` on kernels before 5.9, a `getdents64` sweep of `/proc/self/fd` (no `opendir`: it allocates), repeated until a pass releases nothing, at most 8 passes (`-ELOOP` beyond). Only a `close` that released a descriptor counts (anything but `EBADF`), so a descriptor an instrumentation tool protects cannot spin the loop. Both close descriptors inherited without `CLOEXEC` and descriptors above a lowered `RLIMIT_NOFILE`, which a loop up to the limit would miss. If `/proc` cannot be opened the spawn fails (stage CHILD_SETUP) rather than leaking.

**What success means.** `oc_spawn` returns 0 on EOF from the status pipe with no failure record: `execv` succeeded (its write end was closed by exec), or the child died from a signal before it could exec or report (external `SIGKILL`, OOM, a signal pending when its mask is cleared). The two cannot be told apart at that point, as with glibc's `posix_spawn`; the second shows up immediately as a signal death in `oc_spawn_wait`. Success does not mean the program initialized or is alive; a child that exits immediately is a successful spawn, seen later through `oc_spawn_wait` and control EOF. Startup health is supervisor policy (a later slice).

**Startup failures.** Negative errno plus `struct oc_spawn_result {stage, err, status}`. Stages: ARGS, STDIO, SOCKETPAIR, PIPE, SIGMASK, FORK (no child exists), CHILD_SETUP and EXEC (the child wrote `{stage, errno}` and `_exit(127)`; `oc_spawn` has reaped it, `status` is its wait status), REPORT (the status pipe was unreadable or held a short record; the child's state is unknown, so it is `SIGKILL`ed and reaped). On every failure no descriptor, child or zombie remains and the caller's mask is unchanged.

**Ownership.** On success the caller owns `pid` (must reap it exactly once; `oc_spawn` never reaps a successful child) and `ctl_fd` (parent end: `SOCK_SEQPACKET`, `FD_CLOEXEC`, blocking; release with `oc_spawn_close_ctl`, which never retries `close`). The caller's own descriptors are never modified in the parent. `oc_spawn_wait` retries `EINTR`, reports termination only, and rejects pid <= 0.

**Limits.** Single-threaded callers only: a fork by another thread during `oc_spawn` would inherit the status pipe and, if it did not exec, block `oc_spawn` forever. Nothing else may reap these children (`SIGCHLD` set to `SIG_IGN`, a `waitpid(-1)` handler). The parent blocks until the child execs or fails, bounded by exec time unless the child is stopped from outside before exec (no timeout). Linux-specific. Parent stdio is inherited as is.

**Tests.** `tests/test_spawn.c` (real fork/exec of `tests/spawn_helper`, which reports over fd 3 its post-exec fd list excluding its own enumeration fd, `FD_CLOEXEC` flags, fd 3's socket type, blocked and ignored signals): exact {0,1,2,3}; unrelated non-`CLOEXEC` descriptors at 100 and 250 plus a `CLOEXEC` one; collision with the child end already at fd 3; the parent holding an unrelated fd 3; `ENOENT` and `EACCES` exec failures (status 127, no zombie, no fd change); exec success followed by immediate exit (EOF, status 7); a real `SIGALRM` without `SA_RESTART` interrupting `oc_spawn_wait`; `WNOHANG` and `-ECHILD` after reaping; bidirectional echo over fd 3; 100 spawn cycles with no parent descriptor growth; real `EMFILE` at socketpair (no free slot) and at pipe2 (two free slots: the socketpair is closed again); an fd above a lowered `RLIMIT_NOFILE`; bad arguments; closed stdin; signal mask and disposition reset with the parent's state preserved. `tests/test_spawn_faults.c` (`--wrap=fork,waitpid,oc_fd_sys_close_range`): fork `EAGAIN` (fds and mask restored); `EINTR` from `waitpid` in `oc_spawn_wait` and in the exec-failure reap; `close_range` forced to `ENOSYS` (a marker pipe proves the wrapper ran in the child; fd 500 above a lowered limit is still closed) and to `EINVAL`; exec failure reported correctly under the fallback sweep. After the fresh-context review: stdio with `FD_CLOEXEC` in the caller (child still gets open 0-2); an unreadable status pipe (`--wrap=read`, stage REPORT: the child is `SIGKILL`ed and reaped); `EINTR` on the status pipe, for success and for an exec failure; a child-side `dup2` failure (stage CHILD_SETUP, status 127); the fallback sweep with exactly four free descriptors below the limit. `test_spawn` parks an inherited fd 3 for the run and restores it, and closes only descriptors it opened. RLIMIT scenarios are skipped under Valgrind. Every spawn test run is bounded by `timeout` (120 s; 480 s under Valgrind) because `oc_spawn` itself has none. Targets: `test-spawn`, `asan-spawn`, `memcheck-spawn`; both binaries are part of `make test` and `make asan`.

**Mutation checks (development machine).** Each of these made the suites fail: not clearing `FD_CLOEXEC` when the child end is fd 3; no descriptor sweep; no signal reset; no `EINTR` retry in `oc_spawn_wait`; leaking the socketpair when pipe2 fails; the fallback sweep closing the status pipe; the fallback sweep disabled; not reaping after a failed exec; leaking fds when fork fails; not restoring the parent's mask; (after review) not killing the child on the REPORT path; not clearing `FD_CLOEXEC` on stdio; not closing the extra socket ends before the fallback sweep.

**Raspberry Pi.** Not run on the Pi. The code uses only Linux syscalls present on the Pi's 32- and 64-bit kernels (`close_range` since 5.9, with the sweep below that; `getdents64`; `/proc`) and no architecture-specific types. No ARM or 32-bit toolchain was available on the development machine, so this is reasoning from the code, not a test result. **Required before relying on it:** run `make test-spawn` (and `make asan-spawn` if the Pi toolchain has ASan) on the Raspberry Pi and keep the raw output.

**Carried forward to later slices (noted, not implemented).**
- *Synchronous fallback logging can block.* An `fdatasync` per line on an SD card can stall for tens or hundreds of milliseconds **[MEASURE]**; on the supervisor's event loop that delays child-death handling and heartbeat checks. Slice 2 must bound or measure it, and slice 5 must not let a slow log turn into missed detections.
- *Authorization ordering.* The hub must hold a reader's (session, instance) authorization before that reader's HELLO arrives, or it answers NOT_READY / STALE_INSTANCE (both retried). Slice 4 orders spawn hub → authorize → spawn readers, and re-sends current authorizations after a hub restart before readers reconnect.
- *Monotonic deadlines.* Heartbeat, backoff, restart-window and grace timers must use `CLOCK_MONOTONIC` absolute deadlines that re-evaluate after `EINTR` (as `oc_ipc` does), never wall time.
- *Startup grace period.* A successful spawn is not recovery: a child counts as recovered only after its first heartbeat (and, for a reader, the hub reporting its source ACTIVE with a fresh sample). The grace period before a missing first heartbeat counts as a failure is a policy value **[REVIEW]**.
- *Kernel-blocked processes.* A child in uninterruptible sleep (for example inside an I2C transfer) cannot be killed until the call returns. Approved policy: send `SIGKILL`, enter KILL_PENDING, keep supervising the other children, keep the system degraded, and do not restart until `waitpid` confirms termination.
- *Parent death.* Children currently learn of supervisor death only through control EOF; whether to add `PR_SET_PDEATHSIG` is slice 6. *(Resolved in slice 6: `PR_SET_PDEATHSIG(SIGTERM)` next to control EOF, section 9l.)*
- *`oc_spawn` can block the supervisor.* The parent reads the exec-status pipe with no timeout. A child stuck before exec (stopped from outside, or in uninterruptible sleep during exec) would therefore stall the supervisor's whole loop, including detection for the other children. Slices 4/5 must evaluate this against the responsiveness and recovery requirements (DESIGN.md §2 detection targets) and decide whether a bounded wait (e.g. `poll` with a deadline, then `SIGKILL` + KILL_PENDING) is needed. Not redesigned in slice 1.
- *No reported exec failure is not readiness.* `oc_spawn` returning 0 must never be logged or treated as RECOVERED; readiness needs the child's own evidence (first heartbeat, and for a reader an ACTIVE source with a fresh sample).

## 9e. S4 slice 2: `oc_fallback_log` (host-tested; no supervisor yet)

**Scope.** The supervisor's plain-text event log of section 8 (`include/oc_fallback_log.h`, `src/oc_fallback_log.c`). Library only; nothing calls it yet (slice 4). It depends on libc alone: no `oc_store` or hub code or types (checked with `nm -u`: only libc symbols). Provenance is passed as validated text tokens.

**Line format.** `OCFL1 seq= mono= wall= sess= ev= comp= inst= pid= kind= origin= inj= msg=`, one line per event, at most 512 bytes including `\n`. `seq` counts every formatted line (file, stderr, or LOST, which leaves a visible gap; including the log's own LOG_OPEN / SUPPRESSED / LOG_CLOSE lines) and restarts at each open; identity is `(sess, seq)` with the supervisor's per-run session id, unique only with a nonzero session and one open per session. When a write succeeds but its `fdatasync` fails, the line is in the file and also on stderr with the same `seq` (outcome STDERR); evaluation must de-duplicate by `(sess, seq)`. `mono` is the monotonic clock (`-` if it failed), `wall` the real-time clock (`-` if it failed; possibly unsynchronized on the Pi, never used for decisions). Token fields must match `[A-Za-z0-9_.-]{1,32}` or the event is rejected (`-EINVAL`, counted, nothing written). `msg` has every byte outside 0x20..0x7e replaced by `?`, so caller text cannot end a line or forge one; an over-long line is cut to exactly 512 bytes ending in `...[trunc]`.

**Rate limit and suppressed accounting.** Token bucket on the monotonic clock only (capacity 10, 10 tokens/s, in units of 1e-9 token so refill is exact). A suppressed event is counted (`suppressed_pending`, `suppressed_total`) with its first and last monotonic time, gets no `seq`, and is written nowhere. The next admitted event is preceded by `SUPPRESSED count= first_mono= last_mono= total=`; close flushes a pending count the same way. If the SUPPRESSED line is itself LOST its count stays pending for the next one. LOG_OPEN, SUPPRESSED and LOG_CLOSE bypass the bucket, so the bucket limits events, not physical lines. **Physical bound** over T seconds: admitted events <= burst + rate x T; SUPPRESSED lines <= admitted events; LOG_OPEN <= 1 + rotations + successful reopens (reopens at most one per retry delay, rotations at most one per `max_file_bytes` - 1 KiB written); LOG_CLOSE <= 1. At the defaults that is about 20 lines/s sustained; measured on the development machine: 2008 lines in 100 s with 100 events/s offered (1009 events, 998 SUPPRESSED, 1 LOG_OPEN; bound 2021), every offered event accounted for as written or suppressed. `rate_per_s` and `burst` are limited to 1,000,000 so the exact refill (`full_ns = burst x 1e9 / rate`; shorter gaps add `dt x rate < 1e15`) cannot overflow. A failed monotonic clock admits the event (never lost to a clock fault) and leaves the bucket unchanged.

**Files and the disk bound.** `max_files` (default 4) counts the active file: `fallback.log`, `.1` (newest rotated) ... `.3` (oldest). Rotation is decided before a line is formatted, using the 512-byte maximum (at open, two lines' worth), so the active file never exceeds `max_file_bytes` (default 4 MiB) and a rotation header never takes a `seq` out of order. Rotation renames `.k -> .k+1` downwards (renaming onto the oldest name discards it), then `fallback.log -> .1`, creates a new file with `O_EXCL`, and fsyncs the directory. Bound: every file the log writes stays within `max_file_bytes`, and the managed files within `max_files x max_file_bytes` = 16 MiB by default. Exception: a managed file already larger than `max_file_bytes` when the log opens (earlier configuration) is never truncated; it is rotated out unmodified within `max_files - 1` rotations. Other names (including `.k` for `k >= max_files` left by an older configuration) are never touched and are outside the bound. At the 20 lines/s worst case and the 512-byte maximum line, 16 MiB holds about 16 MiB / 10 KiB/s = 1638 s, roughly **27 minutes** of continuous worst-case logging; far longer at the expected event rate **[MEASURE]**. The fallback log is therefore NOT a complete 48-hour evidence archive (see the carry-forward list).

**Failure handling.** Writes continue after partial writes and retry `EINTR`; a zero-byte write counts as `EIO` and `EAGAIN` is a failure (no spinning). Every line is `fdatasync`ed; OC_FLOG_FILE means write and sync both succeeded. Creating a file fsyncs the directory. Any failure of open, write, `fdatasync`, rename, directory sync, `fstat` or the torn-tail read closes the descriptor (a failed sync is never retried on the same descriptor), marks the file side FAILED, writes one notice to stderr (`op`, `errno`, path), and sends that line and later ones to stderr. A reopen is attempted on a later event once the retry delay has passed (1 s doubling to 60 s, monotonic). The delay resets only when a LOG_OPEN line reaches the file, so a file that opens but cannot be written (`ENOSPC`) keeps backing off (1, 3, 7, 15 s ...). The reopened file starts with `LOG_OPEN reason=reopen` (or `reason=rotate via=reopen`) carrying the failure counters; LOG_OPEN `start` is emitted exactly once. Files are opened with `O_NOFOLLOW` (a symlink in place of the log is `ELOOP`, not followed); names are limited to `[A-Za-z0-9_.-]` and the directory path is sanitized in the stderr notice. `stderr_fd = 0` means fd 2, so a zeroed configuration never writes to stdin. A failed rename does not append (keeping the bound). On reopen, a file whose last byte is not `\n` gets a synced one first, so a line torn by a crash or a failed write cannot merge with the next, even if a rotation follows at once. `oc_flog_open` returns 0 even if the file cannot be opened (the log runs on stderr and keeps retrying); it fails only for bad configuration or an unopenable directory, and then holds nothing.

**SIGPIPE.** If stderr is a pipe whose reader has exited, a write would raise SIGPIPE and, by default, kill the supervisor. Each stderr write blocks SIGPIPE in the thread's mask for its duration only; on `EPIPE`, a SIGPIPE it generated (none pending before) is consumed with a zero-timeout `sigtimedwait`; the mask is then restored. The process-wide disposition is never changed, a caller's already-pending SIGPIPE stays pending, and a caller's handler is not invoked by the log's writes. Caller contract for slice 4: this covers only the log's own writes; the supervisor must still block SIGPIPE for its own writes (as `oc_signalfd_open` does) and use `MSG_NOSIGNAL` on sockets.

**No recursion.** The log's own failures go to stderr and counters only, never back through the log. A failed stderr write is counted (`stderr_fail`; the line is counted as `lost_lines`, outcome LOST) and not reported further.

**Blocking.** Every emitted line does synchronous I/O: `write` + `fdatasync` (and sometimes renames and a directory fsync), or a blocking write to stderr, which stalls if stderr is a full pipe. On an SD card a sync can take tens to hundreds of milliseconds or more **[MEASURE]**. No latency bound is claimed; the supervisor's responsiveness with this log in its loop must be measured in slices 4/5 (see the section 9d carry-forward).

**Tests.** `tests/test_fallback_log.c`, one binary with injected fake clocks (the production `cfg.clock` hook, no test-only code in the module) and pass-through `--wrap` seams for `write`, `fdatasync`, `fsync`, `openat`, `renameat`: exact line format; sanitization (an embedded newline and a forged `OCFL1` prefix stay inside `msg`) and truncation to exactly 512 bytes; invalid tokens; burst, suppression, SUPPRESSED line contents and position, `seq` contiguous across a suppressed run, capped refill after a 5 s and a 1 h idle, flush at close; clock failure; rotation with the disk bound checked after every event, `max_files` including the active file, oldest discarded, unrelated files untouched, `seq` contiguous across files; torn tail and full file at open; write failure (stderr notice, fd released, no reopen before the retry time, reopen with LOG_OPEN reason=reopen); reopen backoff at 1, 3, 7, 11, 15 s with a 4 s cap; short writes and `EINTR`; `fdatasync` failure not retried on the same descriptor; rename failure keeps the bound and recovers; directory fsync failure; file and stderr both failing (LOST, no recursion); a real `EFBIG` from `RLIMIT_FSIZE`; bad configuration, a zeroed never-opened log, idempotent close, no descriptor left. After the fresh-context review (seams added for `fstat`, `pread` and `__pread_chk`): backoff with opens succeeding and every write failing; the failed `fdatasync` descriptor proven closed and a successful `openat` proven to precede the next sync; the file/stderr duplicate with the same `seq`; a pre-existing oversized file; a single LOG_OPEN when the first one fails; rate/burst limits and exact refill at both extremes; capped partial refill; SUPPRESSED and LOG_CLOSE each starting a new file after one filled to exactly `max_file_bytes`; directory fsync failure during rotation; a failed rename of an older file; `fstat` and `pread` failures at open; `stderr_fd = 0`; a LOST SUPPRESSED line; the torn-tail newline synced before a rotation; name validation and `O_NOFOLLOW`. Focused checks before commit: SIGPIPE from a reader-less stderr pipe in three forked cases (default disposition unblocked: the process survives; the caller's SIGPIPE blocked and pending: still pending afterwards; a caller handler: not invoked, still installed); the physical line bound under 100 events/s for 100 s. Each scenario starts with a clean stderr capture and fault state. Targets `test-flog`, `asan-flog`, `memcheck-flog`; part of `make test` and `make asan`.

**Mutation checks (development machine).** 33 mutants, each made the test fail (3 for SIGPIPE: not blocking, not consuming, consuming the caller's pending signal; the 11 added after the review cover: the backoff reset on open, both new room checks, the rotation directory fsync, a failed rename of an older file, the torn-tail sync, `O_NOFOLLOW`, the LOST SUPPRESSED count, a duplicate LOG_OPEN, the exact full-refill threshold, `stderr_fd = 0`). The original 19: no `fdatasync`; a failed `fdatasync` treated as success; no `EINTR` retry; a partial write treated as complete; no sanitization; never rotating; rotation not shifting older files; no SUPPRESSED line on resume; no flush at close; rate limiting on the wall clock; no backoff doubling; reopen without waiting; torn tail not terminated; a rename failure ignored; refill not capped; a clock failure suppressing; the descriptor kept after a failure; no directory fsync after create; suppressed events consuming `seq`. Three survived at some point and led to added assertions (capped incremental refill, twice; `seq` across a suppressed run).

**Raspberry Pi.** Not run on the Pi. Only POSIX/Linux file calls; 64-bit quantities are formatted with `PRIu64` / `PRId64` over explicitly `uint64_t` constants (a `-Werror` format failure on x86-64 caught a constant typed `unsigned long long`, which would have been silently right on 32-bit ARM and wrong on 64-bit). The module also builds clean at `-O2` and `-O3` (the review found a `-Wformat-truncation` failure there, now fixed); note that `src/oc_ipc.c` still fails `-O2 -Werror` the same way, outside this slice. **Required:** run `make test-flog` on the Pi and keep the output; the `fdatasync` latency there is the number slices 4/5 need.

**Carried forward (noted, not implemented in slice 2).**
- Run `make test-spawn` and `make test-flog` on the Raspberry Pi and keep the raw output.
- Measure real `fdatasync` latency on the Pi's SD card (distribution, not one number) before deciding whether synchronous logging is acceptable inside the supervisor loop; if not, slices 4/5 must move it off the detection path.
- `oc_spawn` blocks on the exec-status pipe with no timeout (section 9d).
- `src/oc_ipc.c` fails `-O2 -Werror` (`-Wformat-truncation`, 4 errors on GCC 15, pre-existing). Track it for optimized-build verification; not fixed here because it is unrelated IPC code.
- The rotating fallback log keeps about 27 minutes at its worst-case rate and is not a complete 48-hour evidence archive. Integration and soak work must: preserve full evidence through `oc_store`'s evidence stream (DESIGN.md §4) with the fallback log as backup only; keep critical lifecycle events (child death, restart, degraded, recovered, injected fault, shutdown) visible even during suppression, for example through a reserved budget or a separate unsuppressed path, since today they can be suppressed like any other event (counted, never silently lost); and avoid an `fdatasync` per heartbeat (heartbeats belong in the evidence stream's batching, not in per-line synced fallback writes).

## 9f. S4 slice 3: control-message codec `oc_ctl_msg` (host-tested; no transport yet)

**Scope.** The byte format of the supervisor <-> child control channel on fd 3 (`include/oc_ctl_msg.h`, `src/oc_ctl_msg.c`). Pure codec: no socket I/O, no supervisor or child loop, no restart policy (slice 4 and later). The sensor-data plane (`oc_ipc`, `oc_ipc_msg`, `oc_sample`) and the manual `--role` entry points are unchanged; nothing existing calls the new code yet.

**Conventions.** Same as `oc_ipc_msg`: the 4-byte envelope (version u8, type u8, payload length u16 LE), explicit little-endian shifts at fixed offsets (no struct is ever copied to the wire), exactly one legal payload length per type, every reserved byte 0, version checked first for any non-empty datagram, including oversized ones through the receive rule below (`-EPROTONOSUPPORT`, connection-fatal), output untouched on any error, encoders refusing to emit anything the decoder would reject. Differences: the control protocol has its own version constant (`OC_CTL_VERSION` = 1) and its own type range 0x41..0x45, so a data-plane datagram (types 1..5) on a control channel is rejected (`-EBADMSG`) and the two protocols can be versioned separately; channel-policy violations get their own error (`-EPERM`); and an unknown type whose length disagrees with its header is `-EMSGSIZE` here but `-EBADMSG` in `oc_ipc_msg` (the length mismatch is checked before the type; the full precedence is in the header). Both mean "malformed, consumed, counted".

| Type | Code | Direction | Roles | Payload | Datagram |
|---|---|---|---|---|---|
| HEARTBEAT | 0x41 | child -> supervisor | hub, light, distance | 80 B | 84 B |
| EVENT | 0x42 | child -> supervisor | hub, light, distance (code-dependent) | 48 B | 52 B |
| AUTHORIZE | 0x43 | supervisor -> child | hub only | 24 B | 28 B |
| AUTHORIZE_ACK | 0x44 | child -> supervisor | hub only | 24 B | 28 B |
| SHUTDOWN | 0x45 | supervisor -> child | any | 24 B | 28 B |

Field offsets, enum values and argument rules are in the header comment of `include/oc_ctl_msg.h` (the single source of truth); every message carries `session_id` (nonzero) and an `instance`.

**Semantics.** *HEARTBEAT* (1 Hz **[TARGET]**): the child's own state (STARTING, READY, DEGRADED, STOPPING), `hb_seq` per instance (gaps = lost heartbeats), its declared pid (1..INT32_MAX, informational only), its monotonic send time, RSS in KiB and five role-specific counters. Readers: attempted, sent, not sent, non-OK, overruns (`sent + not sent <= attempted` and `non-OK <= attempted` are checked). Hub: samples accepted from LIGHT, accepted from DISTANCE, lost to sequence gaps, datagrams rejected, and status bits (LIGHT ACTIVE, DISTANCE ACTIVE, STORE FAILED). The per-source counts let the supervisor see whether a restarted reader is actually delivering. The status bits repeat level state every second, so a lost event is corrected within one heartbeat. Only READY or DEGRADED is evidence of a working child; a successful spawn is not.

*EVENT*: discrete events for the supervisor to relay to its fallback log: READY, SENSOR_FAIL, SENSOR_OK, SOURCE_UP, SOURCE_DOWN, STORE_FAIL, STORE_RECOVER, FATAL, FIRST_SAMPLE, HELLO_REJECTED.
- Each code is restricted to the roles that can produce it, has fixed-width arguments, and requires unused arguments and bits to be 0; no free text crosses the channel.
- A flags byte marks events caused by a fault the child injected itself (`INJECTED`, DESIGN §4).
- SOURCE_DOWN carries the hub's close reason (`oc_hub_close_reason` 1..8) and the instance that went down, so a SUPERSEDED close of an old instance is distinguishable from the current instance failing.
- FIRST_SAMPLE (source, that sample's status, reader instance) is the hub's evidence that a (re)started reader delivers data. SOURCE_VALID (source, reader instance) means the hub accepted a sample with status OK from that instance, and it is the first OK sample on the connection or the first after non-OK samples.
- HELLO_REJECTED (reader; the reject reason, e.g. NOT_READY) is direct evidence of an authorization-ordering fault.
- STORE_RECOVER carries the records kept, the segments damaged or removed, and the torn bytes truncated (DESIGN §3 "STORE_RECOVER counts").

**Readiness and recovery are three different claims.** A successful spawn (exec succeeded) is none of them.

| Claim | Established by | It does not mean |
|---|---|---|
| **Process readiness** of a child instance | A HEARTBEAT passing `oc_ctl_identity_check` (session, instance, spawn pid) with state READY or DEGRADED, or the READY event | That any data flows |
| **Data-pipeline recovery** of reader instance I, source S | The hub's SOURCE_UP(S, I) followed by FIRST_SAMPLE(S, I), **whatever its status** | A working sensor: a FIRST_SAMPLE with an error status establishes communication only |
| **Sensor recovery** of source S | The hub's SOURCE_VALID(S, I): a fresh OK sample from that instance, accepted by the hub. A FIRST_SAMPLE with status OK is always accompanied by SOURCE_VALID. | — |

The reader's SENSOR_OK is reader-side corroboration: it is sent when an OK reading follows a run of failures.
- SENSOR_OK without SOURCE_VALID means the sensor reads again but its data is not reaching the hub.
- A reader that never failed sends no SENSOR_OK, so SOURCE_VALID is the defining evidence.
- A later SENSOR_FAIL from that reader, or the hub's DEGRADED state for that source, ends sensor recovery until the next SOURCE_VALID.

*AUTHORIZE*: "accept HELLO from this source only with this session, reader instance and origin".
- The hub checks the session (SESSION_MISMATCH), then that the origin equals its configured origin for that source (ORIGIN_MISMATCH; AUTHORIZE never changes the configuration), then calls `oc_hub_authorize`.
- It answers with *AUTHORIZE_ACK* (APPLIED, ALREADY, STALE, SESSION_MISMATCH, ERROR + errno, ORIGIN_MISMATCH), echoing source, instance, session and `auth_seq`.
- `auth_seq` is supervisor-assigned and strictly increasing within the session, across hub restarts. It is never reused for a different authorization, and an unacknowledged AUTHORIZE is re-sent with the same value.
- The supervisor must hold an APPLIED/ALREADY ACK before spawning that reader, and must re-send current authorizations (with new `auth_seq`) to a restarted hub (the ordering requirement carried forward in section 9d).

*SHUTDOWN*: stop cleanly within `grace_ms` (1..60000) or be killed; reasons NORMAL, RESTART, HANG, INJECTED. There is no reply: the exit is observed through `waitpid` and control EOF.

**Delivery.** All control sends are nonblocking. A child that gets `-EAGAIN` drops that heartbeat or event but still consumes its sequence number, so the loss shows as a gap (never silent). A version error (`-EPROTONOSUPPORT`) is connection-fatal: the supervisor treats the child as failed (logged, stopped, restarted under the restart policy), and a child sends FATAL best effort and exits. Other decode errors leave the channel usable and are counted; what repeated errors mean is slice 4 policy.

**Structural validation vs stateful authorization.** `oc_ctl_decode` checks only that a datagram is well formed and may appear on this channel: envelope and exact length, reserved bytes, enums and argument rules, `session_id != 0`, then the channel policy (direction, roles allowed for the type, a child's self-declared role equal to the channel's role, which is fixed at spawn). Structural errors are reported before channel errors. Single-message counter invariants (reader `sent + not sent <= attempted`, `non-OK <= attempted`) are structural and checked there. Whether the message belongs to the current session, instance and process is NOT decided there: `oc_ctl_identity_check` compares a decoded message with the receiver's expected session, and checks two more fields. For HEARTBEAT, EVENT and SHUTDOWN it also checks the child's spawn instance; for AUTHORIZE/ACK the instance names the reader, so only the session is compared. For HEARTBEAT it also checks the declared pid against the pid `oc_spawn` returned. The supervisor never signals a pid taken from a message. Everything else stateful (heartbeat timing, `hb_seq`/`ev_seq` continuity, counters never decreasing, matching an ACK to a pending AUTHORIZE, restart policy) belongs to the supervisor and child loops in slice 4.

**Receiving on SOCK_SEQPACKET (integration rule for slice 4).** One `recvmsg` returns one datagram, and a short buffer silently drops the rest unless asked. The receiver must use `recvmsg(fd, &mh, MSG_DONTWAIT | MSG_TRUNC)` with an `OC_CTL_RECV_CAP` (128-byte) buffer and no ancillary buffer, so no descriptor can ever be received. A descriptor sent with `SCM_RIGHTS` is discarded by the kernel; `MSG_CTRUNC` is set and ignored. With `MSG_TRUNC` the return value `n` is the datagram's real length.
- **`n > 0`:** call `oc_ctl_decode_received(buf, sizeof buf, n, mh.msg_flags, ch, &m)`, which implements the rule.
  - **Truncated datagram** (`n` larger than the buffer, or `MSG_TRUNC` set): it is **never decoded**, not even the prefix the buffer holds, which can look like a complete valid message. It returns `-EPROTONOSUPPORT` if its first byte is not `OC_CTL_VERSION` (connection-fatal at any size) and `-EMSGSIZE` otherwise. The datagram was consumed whole, so the channel stays aligned.
  - **Untruncated datagram:** passed to `oc_ctl_decode` with its real length, which is then within the buffer. No length beyond the allocated buffer ever reaches the decoder.
- **`n == 0`:** EOF only if `poll` reports `POLLHUP`/`POLLERR` **and** `ioctl(SIOCINQ)` reports 0 bytes queued. The kernel raises `POLLHUP` while datagrams sent before the close are still queued, and those must be read (e.g. a final FATAL). Anything else is a zero-length datagram (malformed, counted).
- **`ECONNRESET`:** the peer is gone, but this is not EOF. A child that exits with supervisor data still unread (an unread SHUTDOWN, SIGKILL after SHUTDOWN(HANG), a crash) makes the next `recvmsg` fail once with `ECONNRESET` while its last datagrams are still queued. The receiver records the reset and keeps reading until the EOF condition above. `EAGAIN`: nothing queued. `EINTR`: retry.

The test checks these kernel behaviours on a real socketpair:
- `MSG_TRUNC`: the real length and the flag, both classifications, and alignment after an oversized datagram;
- without `MSG_TRUNC`, the return value is capped at the buffer size, so the length alone cannot reveal truncation;
- `SCM_RIGHTS` without an ancillary buffer installs nothing;
- `oc_ctl_decode_received`: a truncated datagram whose buffered prefix is a complete valid SHUTDOWN is still rejected, `MSG_TRUNC` alone is enough, a bad version stays fatal (even with a 1-byte buffer), and exact-size heap buffers show no overread under ASan/Valgrind;
- the sequence zero-length datagram, heartbeat, close: `POLLHUP` arrives with 84 bytes still queued, and the heartbeat is still delivered;
- a child that closes with a SHUTDOWN unread after sending an event: `ECONNRESET` first, then the event, then EOF;
- real EOF.

The data plane's `oc_ipc_recv` decides EOF by `POLLHUP` alone, and `oc_hub` ends a connection on the first `-ECONNRESET` (`src/oc_hub.c`, `OC_HUB_CLOSE_RESET`). Either can drop datagrams queued before a reader's exit. The `ECONNRESET` case contradicts `oc_hub.h`'s statement that every queued datagram is read for EOF or reset. That is pre-existing and not changed in this slice (see the carry-forward list below).

**Tests.** `tests/test_ctl_msg.c`: hand-written golden datagrams for all five types plus a hub event with the INJECTED flag and a packed argument (byte order and offsets) in both directions; decoded messages compared field by field (the structs have padding); round trips including extremes (instance 0 and `UINT32_MAX`, the largest pid, full 64-bit counters at the invariant limits, every hub status bit) and every counter at its own offset; every truncation length, a trailing byte, oversized datagrams with self-consistent headers; a header-consistent but wrong payload length per type; bad versions at any length; unknown types including every data-plane type, and real `HELLO`/`SAMPLE` datagrams from the data-plane encoders; every reserved byte and undefined flag bit; every enum and constrained field (pid range, reader counter invariants including the overflow cases, hub status bits, ORIGIN_MISMATCH); 61 event code/role/argument cases checked against both decoder and encoder; channel policy (direction, hub-only types, self-declared role) and structural-before-channel ordering; encoder refusals leave the buffer and length untouched, capacity one byte short; every single-bit flip of every golden datagram (1433 accepted, all canonical; 743 rejected); 200,000 deterministic fuzz inputs (41,469 accepted, 0 non-canonical, 0 outputs modified on error); identity checks (session, instance, pid, and their order); the `SOCK_SEQPACKET` receive rule on a real socketpair. Targets `test-ctl`, `asan-ctl`, `memcheck-ctl`; part of `make test` and `make asan`.

**Mutation checks (development machine).** 45 mutants, each detected:
- **Envelope and lengths:** version not checked; oversized not rejected as such; length mismatch not checked.
- **Reserved bytes and flags:** reserved bytes not checked (heartbeat, event, shutdown); event flag bits unchecked; the encoder dropping the flags; the encoder leaving reserved bytes nonzero.
- **Heartbeat fields:** zero session; zero pid; pid above INT32_MAX; hub status bits unbounded; the hub held to the reader invariant; each reader invariant removed; the invariant written as an overflowing sum; the encoder omitting c4.
- **Event rules:**
  - SENSOR_FAIL allowed for the hub; READY with nonzero arguments; an unbounded FATAL exit code;
  - SOURCE_UP instance unbounded;
  - SOURCE_DOWN accepting reason 0 or connection-only close reasons; SOURCE_DOWN instance unbounded;
  - packed-argument high bits unchecked; FIRST_SAMPLE status 0 accepted;
  - HELLO_REJECTED allowed for the hub; SOURCE_VALID allowed for readers.
- **Receive rule:** a truncated prefix decoded; `MSG_TRUNC` ignored; a truncated datagram's version not checked.
- **AUTHORIZE / ACK:** MIXED origin accepted; ACK `err` consistency; ORIGIN_MISMATCH rejected.
- **SHUTDOWN:** grace upper bound.
- **Channel policy and ordering:** direction not checked; self-declared role not compared; AUTHORIZE for any child; channel checked before structure; the encoder skipping the channel policy; output written before the channel check.
- **Byte order:** big-endian fields.
- **Identity:** ignoring the heartbeat instance; ignoring the heartbeat pid.

Three mutants first failed to compile and were rewritten (not counted as detected).

**Raspberry Pi.** Not run on the Pi. Fixed-width integers and explicit shifts only; no architecture-dependent layout. **Required:** run `make test-ctl` on the Pi.

**Carried forward (noted, not implemented in slice 3).**
- The hub process must compute the new heartbeat fields itself (slice 4):
  - c0/c1: count accepted samples per source in the sample callback, summed over instances.
  - c2 (lost): also summed over instances, because `oc_seq` resets with each new instance. From the callback, exclude the gap on a `first_of_instance` sample (that is the unobserved prefix, not loss).
  - c3: `oc_hub_stats` malformed + oversized + violations.
  - c4: the ACTIVE bits from `oc_hub_source_status.available`, and STORE_FAILED from the store state.
  - It must also emit FIRST_SAMPLE from `first_on_connection`, and use `oc_hub_source_status` to answer ALREADY vs APPLIED. Comparing the origin needs the hub's configured origin.
- Data plane: two confirmed loss paths when a reader exits (section 10, items DP-1 and DP-2). They are separate regression work and are not fixed in the codec slice.
- Policy for repeated non-fatal decode errors on a control channel (slice 4/5).

## 9g. S4 slice 4: supervisor integration (host-tested, SIMULATED; no restart policy yet)

**Scope.** `openchair --role supervisor` starts the hub and both readers, authorizes the readers over the control channel, watches the children and logs lifecycle evidence. Not in this slice (5/6): automatic restart, hang detection and termination from missed heartbeats, restart-storm bounds, SHUTDOWN with grace, parent-death signals. A child that dies after startup is logged, the system is marked DEGRADED, and nothing is restarted.

**Architecture (four internal checkpoints).**
- **4A, transport (`oc_ctl_chan`).** One nonblocking `SOCK_SEQPACKET` control channel:
  - receives with `recvmsg(MSG_DONTWAIT|MSG_TRUNC)`, no ancillary buffer, decoded by `oc_ctl_decode_received`;
  - EOF only when `POLLHUP` and `SIOCINQ == 0`; `ECONNRESET` is recorded and reading continues;
  - budgeted draining: every datagram counts against the budget, and after EOF/FATAL no further system call is made;
  - sends with `MSG_DONTWAIT|MSG_NOSIGNAL`; a full buffer drops the message and counts it.
- **4B, child side (`oc_role_ctl`, `--supervised`).** Used by the hub and both readers.
  - The role attaches fd 3; anything other than an AF_UNIX SEQPACKET socket is exit 3.
  - It sends a HEARTBEAT every `--heartbeat-ms` (default 1000) from its first loop iteration, with state, RSS from `/proc/self/statm` (opened once) and five role counters.
  - It sends events as they happen.
  - It stops on control EOF or on SHUTDOWN for its own instance (identity checked); a version error is FATAL and exit 4.
  - **Hub specifics:**
    - authorization comes only from AUTHORIZE: no `--unsupervised-test`, no `--light-instance`/`--distance-instance`;
    - session mismatch → SESSION_MISMATCH; origin ≠ configured → ORIGIN_MISMATCH; same instance already authorized → ALREADY; otherwise `oc_hub_authorize` → APPLIED / STALE / ERROR. The ACK echoes the request.
  - **Hub heartbeat:**
    - c0/c1: accepted samples per source, from the sample callback, over all instances;
    - c2: sequence gaps summed over instances, excluding a first sample's unobserved prefix;
    - c3: malformed + oversized + violations;
    - c4: ACTIVE bits plus STORE_FAILED.
  - **Hub events:**
    - SOURCE_UP/DOWN carry the reader instance, and DOWN carries the close reason;
    - FIRST_SAMPLE on the first sample of each connection;
    - SOURCE_VALID on the first OK sample of a connection or after non-OK samples;
    - STORE_RECOVER / STORE_FAIL from the capture store;
    - READY and FATAL.
  - **Reader events:** READY (first HELLO_ACK), SENSOR_FAIL/SENSOR_OK on status transitions, HELLO_REJECTED, FATAL.
  - The manual roles are unchanged without `--supervised`.
- **4C, supervisor (`oc_role_supervisor`).** The startup sequence, deadlines, validation, logging and teardown below. `oc_spawn_timed` bounds every spawn.
- **4D, end to end.** `tests/test_supervisor.c` runs the supervised SIMULATED pipeline into the real hub and the real `oc_store` (capture read-back PASS), plus the failure paths.

**Startup sequence** (each step has a `CLOCK_MONOTONIC` deadline):
1. Draw a nonzero `getrandom` session id. Allocate instances light=1, distance=2, then hub=3: reader identities exist before anything is authorized.
2. Spawn the hub with `oc_spawn_timed` (`--spawn-timeout-ms`, default 2000). SPAWN is logged as "exec=ok (spawn success is not readiness)".
3. Wait for hub process readiness: a heartbeat with state READY or DEGRADED passing the identity check (session, instance, spawn pid), within `--startup-timeout-ms` (default 10000).
4. Send AUTHORIZE for each reader with fresh `auth_seq` values.
   - An unacknowledged AUTHORIZE is re-sent every 500 ms with the same `auth_seq`; deadline `--ack-timeout-ms` (default 2000).
   - An ACK counts only if it matches the pending request exactly (source, instance, `auth_seq`) and passes decode and identity; anything else is ACK_UNMATCHED and ignored.
   - APPLIED or ALREADY authorizes; any other result is STARTUP_FAILED.
5. Spawn each reader only after its own matching successful ACK.
6. Wait for both readers' process readiness and both sources' data-pipeline recovery (SOURCE_UP, then FIRST_SAMPLE for the current instance), within `--startup-timeout-ms` from the last reader spawn. Then STARTUP_COMPLETE.
   - SENSOR_VALID (from SOURCE_VALID) is logged but not required, so a LIVE session without working sensors does not pretend to be valid.

**Startup failure** (any missed deadline, child exit, spawn failure, rejected authorization or protocol error):
- STARTUP_FAILED with a reason; every child launched so far is torn down and reaped; exit 4.
- Control EOF from a still-running child during startup gets a 200 ms grace (`OC_SUP_EOF_GRACE_MS`), so its exit status, not just the EOF, is the reported reason.
- After startup, control EOF from a child that stays alive is reported once as DEGRADED `reason=control_eof` (the child is no longer supervised; it is killed at teardown). No deadline is left pending. A fresh-context review found that an earlier version kept an expired grace deadline in the poll timeout and spun at 100% CPU (reproduced: 200 ticks in 2 s). Fixed and covered by a regression test.

**Validation before applying a message.**
- Decode: framing, version, direction, role.
- Identity: session, the child's current instance, its spawn pid.
- State: nothing is applied from a child that is not RUNNING.
- Hub events naming another reader instance are STALE_INSTANCE_EVENT and change nothing.
- Heartbeats with a repeated or older `hb_seq` are ignored; gaps are counted.

**Readiness vs recovery** (section 9f): process readiness = heartbeat READY/DEGRADED; data-pipeline recovery = PIPELINE_UP (FIRST_SAMPLE, any status, which establishes communication only); sensor recovery = SENSOR_VALID (an OK sample accepted by the hub). The supervisor keeps the three separate and logs each.

**Backpressure, delivery and reconciliation.**
- All control I/O is nonblocking.
- A child that cannot send drops the heartbeat or event but still consumes its sequence number, so the supervisor counts the gap (`hb_gaps`, `ev_gaps` in HB_SUMMARY/SUMMARY).
- Level state (child state, hub status bits) is repeated in every heartbeat, so it is never lost for longer than one period. The slice-4 supervisor records it (HB_SUMMARY, CHILD_STATE) but does **not** yet derive pipeline state from the hub's ACTIVE bits. A lost FIRST_SAMPLE can only make startup fail by deadline (`readers_not_ready`), never pass falsely. A lost SOURCE_DOWN leaves `pipeline`/`valid` stale until that child's CHILD_EXIT or another event. Reconciling from the bits is slice-5 work.
- The supervisor re-sends an unacknowledged AUTHORIZE with the same `auth_seq`.
- Nothing is queued in user space on either side.

**Logging policy.**
- **Fallback log lifecycle lines** (synced per line): SUPERVISOR_START, INSTANCES, SPAWN/SPAWN_FAILED, CHILD_READY, AUTHORIZE, AUTH_ACK/AUTH_REJECTED/ACK_UNMATCHED, SOURCE_UP, PIPELINE_UP, SENSOR_VALID, SENSOR_FAIL/OK, SOURCE_DOWN, STORE_RECOVER/STORE_FAIL, CHILD_EXIT (pid, `exit:N`/`signal:N`), DEGRADED (every cause), CONTROL_EOF, ID_MISMATCH (first 3 per child), STARTUP_COMPLETE/FAILED, SUPERVISOR_STOPPING, CHILD_STOP_REQUESTED, CHILD_KILLED, KILL_PENDING, SUPERVISOR_STOP.
- **Routine heartbeats are not written one by one:** one HB_SUMMARY line per child every `--hb-log-ms` (default 60000).
- **Rate limit:** 10 events/s with a burst of 64 (`OC_SUP_LOG_BURST`), so a normal startup (about 25 lifecycle lines) is never suppressed; suppressed events remain counted (SUPPRESSED lines, `log_suppressed=` in SUMMARY).
- **SIGPIPE:** the supervisor blocks SIGPIPE for its own writes (signalfd setup) and sends with `MSG_NOSIGNAL`; the log protects its own stderr writes (section 9e). SIGCHLD is reset to SIG_DFL so nothing reaps behind `oc_spawn`'s back.

**Teardown** (SIGTERM/SIGINT, `--lifetime-ms`, startup failure):
1. Readers first: close their control channels (they observe EOF and send BYE), reap within `--teardown-ms` (default 3000).
2. Then the hub the same way, so it reads the readers' BYEs first (hub log `SOURCE_DOWN ... reason=BYE`).
3. SIGKILL whatever remains and wait `OC_SPAWN_KILL_WAIT_MS`.
4. A child still alive after that (blocked in the kernel) is logged KILL_PENDING and left unreaped when the supervisor exits; init adopts it. This is the documented kernel-blocked exception.

**`oc_spawn` blocking (carried forward from section 9d, resolved here).**
- **The problem:** `oc_spawn` reads the exec-status pipe with no timeout, so a child stopped or blocked in the kernel before exec would stall the supervisor loop indefinitely.
- **The remedy:** `oc_spawn_timed(path, argv, timeout_ms, ...)` waits with `poll` against one monotonic deadline (EINTR re-evaluated). On timeout it SIGKILLs the child and waits up to `OC_SPAWN_KILL_WAIT_MS` (1000 ms) for the status pipe to close, then reaps it (stage TIMEOUT, status set).
- **If the child does not die in time,** it returns `-ETIMEDOUT` with the pid handed to the caller (KILL_PENDING; the supervisor never replaces such a child before `waitpid` confirms it).
- **Bound on waiting:** at most spawn_timeout + 100 + 1000 ms per spawn. `oc_spawn` itself is unchanged; it is the same code with no deadline.
- **Focused check after slice-4 approval.** The remaining blocking `waitpid` paths were inspected:
  - after a failure record;
  - on the REPORT path;
  - after the status pipe closed.
  A child that wrote its exec-failure record and was then stopped (or blocked in the kernel) before `_exit` held the timed spawn indefinitely; reproduced with a `--wrap=_exit` seam (the test hung until `timeout` killed it).
  Every reap in timed mode is now deadline-aware:
  1. wait on a `pidfd` (or a 10 ms check without one) until the spawn deadline (at least 100 ms after the record);
  2. SIGKILL;
  3. at most 1000 ms more.
  If termination still cannot be confirmed, the original failure code is returned with the pid handed to the caller (KILL_PENDING). The supervisor now treats any spawn failure that returns a pid as KILL_PENDING.
  Regression test: the stopped-after-report child returns in 301 ms (deadline 300) and is reaped; with SIGKILL swallowed, the pid is handed over and reaped by the test.
- **Tests** (`--wrap=execv` stops the child before exec, `--wrap=kill` swallows SIGKILL): timeout honoured within ±0 ms in the run; 10 EINTRs neither extend nor shorten the deadline; KILL_PENDING hand-over; no descriptor or child left.

**What is bounded and what is not.**
- **Bounded waits:** startup phases, ACK wait, spawn, teardown, each `oc_runlog` critical line (500 ms).
- **No unconditional latency bound is claimed.**
  - The fallback log's per-line `fdatasync` is synchronous and unmeasured on the Pi's SD card **[MEASURE]**.
  - System calls such as `fork` can block in the kernel.
  - A child blocked in the kernel is KILL_PENDING (tracked, not waited for).

**Tests.**
- **`tests/test_ctl_chan.c`:** attach checks; both directions and the policy on each end; malformed, truncated (real length recorded), short and zero-length datagrams; a fatal version error with no further system calls; POLLHUP with data still queued; ECONNRESET draining; SIOCINQ failure; budgeted draining (24 datagrams exactly at three budgets; no recvmsg after EOF in 100 calls); backpressure (278 heartbeats queued before `-EAGAIN`, then counted drops, never blocking); EINTR/EIO; SCM_RIGHTS discarded.
- **`tests/test_ctl_child.c`** (the test acts as the supervisor, with real `--supervised` processes; every message identity-checked):
  - a reader with no hub: heartbeats every 200 ms, STARTING, `c1 + c2 == c0`, RSS > 0; exit 0 about 51 ms after control EOF while in reconnect backoff;
  - every AUTHORIZE outcome with echoed fields, and SHUTDOWN for another instance ignored, for its own obeyed;
  - the pipeline: SOURCE_UP / FIRST_SAMPLE / SOURCE_VALID per source with instances, per-source counts (light > distance), status bits, STORE_RECOVER, a reader leaving → SOURCE_DOWN(BYE) with its bit cleared and its count frozen;
  - a reader before authorization → HELLO_REJECTED(NOT_READY) then connects;
  - SENSOR_FAIL/SENSOR_OK with `--fault-every`;
  - malformed input survived; a version error → FATAL event then exit 4;
  - fd 3 not a socket or closed → exit 3.
- **`tests/test_supervisor.c`:**
  - **the supervised pipeline:**
    - order: instances → hub spawn → hub ready → each AUTH_ACK before its reader's SPAWN → PIPELINE_UP → STARTUP_COMPLETE;
    - one nonzero session in every line; children's command lines carry `--supervised` and never `--unsupervised-test` or instance flags; hub READY says `authz=SUPERVISOR`;
    - CAPRESULT PASS with both sources stored and read back after reopen;
    - 0 CPU ticks over 3 s of idle supervision; HB_SUMMARY lines only;
    - SIGTERM teardown in about 50 ms, every child `exit:0` via control EOF, readers before the hub;
  - **a reader killed after startup:** CHILD_EXIT `signal:9`, DEGRADED `reason=child_exit`, SOURCE_DOWN, no respawn, the supervisor's descriptor count down by one, exit 0 with `degraded=1`;
  - **startup failures, each bounded and with everything reaped:**
    - hub never ACKs (authorization_timeout, 851 ms with an 800 ms deadline);
    - ACK with the wrong `auth_seq` (ACK_UNMATCHED, then timeout);
    - ACK rejected (immediate);
    - hub heartbeats with a wrong session or pid (hub_not_ready);
    - a reader exits at once (two readers spawned, all reaped);
    - the hub dies after the readers are spawned;
    - child executable missing (`SPAWN_FAILED stage=EXEC errno=2`);
  - **SIGTERM during startup;**
  - **a hub that ignores control EOF and SIGTERM:** CHILD_KILLED after `--teardown-ms` 500, `hub=signal:9`, teardown 501 ms;
  - **a running child that closes its control channel but stays alive** (fake proxy around the real reader): DEGRADED `reason=control_eof` exactly once, 0 CPU ticks over 2 s, CHILD_KILLED at teardown. With the bug restored the test fails (200 ticks, no DEGRADED line);
  - **noise from the hub** (malformed, oversized, zero-length, a stale-instance event, an unsolicited ACK): counted and ignored, startup succeeds;
  - **LIVE wiring on a host without sensors:** the readers exit 3 and STARTUP_FAILED is reported honestly. **No hardware was read; this is not hardware verification.**
- **Targets:** `test-ctl` / `asan-ctl` / `memcheck-ctl` (codec + transport), `test-ctl-child` / `asan-ctl-child`, `test-supervisor` / `asan-supervisor` / `memcheck-supervisor` (Valgrind traces the supervisor and every child it execs; 39 processes, 0 errors). All are part of `make test` / `make asan`.

**Mutation checks (development machine).** 82 mutants:
- **Transport:** 19, all detected.
- **`oc_spawn_timed`:** 7, all detected.
- **Child side** (`oc_role_ctl`, hub, reader): 8 + 13 + 8, 28 detected. One equivalent: clearing the hub's test authorizations in supervised mode, which the parser already forbids.
- **Supervisor:** 17, 16 detected. One equivalent: the SIGCHLD-handler reap, duplicated by the per-iteration reap.
- **Codec additions in slice 3 follow-up:** 4, all detected (section 9f).
- **Rewritten:** five mutants first failed to compile and were rewritten (not counted until they built).
- **Added assertions:** survivors that were real gaps got new assertions: the real oversized length; DEGRADED for every cause; the SIGKILL fallback; reader-first teardown.

**Review (fresh context, Sonnet).**
- **Confirmed and fixed:**
  - MAJOR busy-spin after a running child's control EOF.
  - MINOR: no DEGRADED for that case.
  - MINOR: the reconciliation claim (docs corrected).
  - NIT: a poll failure in RUNNING exited 0 (now 4).
  - NIT: an older `ev_seq` inflated `ev_gaps` (now counted as stale).
- **Plausible, carried forward:** lifecycle lines suppressed by a flapping sensor; `oc_spawn_timed`'s final `waitpid` after the status pipe closed is blocking. It is normally immediate, but a child entering uninterruptible sleep between closing its descriptors and becoming a zombie would hold it. This is documented, not bounded.

**Fail-first record.** 4A, the timed spawn and 4B tests were run red first (183, 5 and initial failures respectively). The 4C/4D tests were written after the supervisor code; their first run had 6 failures, which exposed an imprecise startup-failure reason (fixed: the EOF grace above) and one test bug. The supervisor mutants are the red evidence for those tests.

**Raspberry Pi.** Not run on the Pi. **Required:** `make test-spawn`, `make test-flog`, `make test-ctl`, `make test-ctl-child`, `make test-supervisor` on the Pi, and a measurement of the fallback log's `fdatasync` latency there before the supervisor's synchronous logging is accepted.

**Carried forward.**
- Restart policy, hang detection, KILL_PENDING handling during restart, and re-authorizing a restarted hub: slice 5.
- SHUTDOWN with grace, parent death (`PR_SET_PDEATHSIG`), stronger shutdown tests: slice 6. *(Done, section 9l.)*
- Data-plane DP-1/DP-2 (section 10): separate regression work.
- A lifecycle-priority path in the fallback log, so a critical event is never suppressed. Today only the burst of 64 protects startup; in the running phase a flapping sensor (SENSOR_FAIL/OK) shares the token bucket with CHILD_EXIT and DEGRADED. Suppressed events are counted, but such a line could be suppressed (review finding, plausible).
- Policy for repeated non-fatal decode errors and identity mismatches from a child (counted and logged today, never acted on).

## 9h. S4 slice 5A: recovery policy and state machine (pure logic; readers wired in by 5B, section 9i)

**Scope.** `include/oc_recovery.h`, `src/oc_recovery.c`: the per-child restart policy as a deterministic state machine.
- It has no system calls and reads no clock: every input carries the caller's `CLOCK_MONOTONIC` time in nanoseconds.
- It returns actions (SPAWN, or KILL of an owned pid) that the supervisor executes and reports back.
- Readers use it since 5B (section 9i). The hub is 5C; reconciliation and logging are 5D.

**Policy** (DESIGN.md §2 fixes 1 Hz, 3 missed heartbeats, 1-30 s backoff and 5 failures in 10 minutes; the other values (5 s grace, 10 s ready timeout, 60 s STABLE reset, 1 s kill wait) are provisionally approved by the slice owner and stay **[REVIEW]** until partner review and Pi measurements):

| Item | Value |
|---|---|
| Heartbeat period P | 1000 ms |
| Hang | no valid heartbeat for **more than** 3 × P since the last one: still alive at last + 3P, hung at last + 3P + 1 ns. Applies from the first heartbeat on, in every state. |
| Startup grace | first valid heartbeat within 5000 ms of the spawn (hang detection needs a heartbeat to start from) |
| Ready timeout | process readiness (heartbeat READY or DEGRADED) within 10000 ms of the spawn |
| Kill wait | 1000 ms after SIGKILL, then KILL_PENDING |
| Backoff | before the n-th consecutive restart: min(1 s × 2^(n-1), 30 s) = 1, 2, 4, 8, 16, 30, 30 … s, timed from the moment the old process is **reaped** |
| Backoff reset | level back to 1 after 60 s of continuous process readiness (STABLE) |
| Budget | the failure that makes the count reach 5 within the last 600 s ⇒ EXHAUSTED, no restart (at most 4 restarts per window) |

**What counts as a failure** (exactly one count per incident, at detection):
- CRASH: the owned child exited while expected to run, any status including 0;
- CONTROL_EOF: its channel closed while it was alive;
- HANG;
- NO_HEARTBEAT: startup grace exceeded;
- NOT_READY: ready timeout exceeded;
- SPAWN_FAILED;
- FATAL: a fatal report or protocol error.

**What does not count:**
- exits while the supervisor is stopping;
- the later exit of a child already killed for a counted reason;
- time spent KILL_PENDING;
- stale reports.

**Budget reset.** A sliding window: each failure stops counting exactly 600 s after detection. Nothing else resets it. EXHAUSTED is terminal for this supervisor run: the child stays down until the supervisor is restarted. Only the backoff level resets on STABLE.

**States.** IDLE, BACKOFF, STARTING, UP, READY, KILLING, KILL_PENDING, EXHAUSTED, STOPPING, STOPPED. The full transition table is in the header comment.
- Crash → BACKOFF (or EXHAUSTED).
- Control EOF while alive, hang, startup failure or FATAL → KILLING with KILL(owned pid).
- KILLING → KILL_PENDING after the kill wait.
- KILLING or KILL_PENDING → BACKOFF or EXHAUSTED only when the reap is reported.
- BACKOFF → SPAWN at `restart_at`; a successful spawn → STARTING.
- A spawn failure → BACKOFF, or KILL_PENDING when `oc_spawn_timed` handed over an unconfirmed pid.
- Stop → STOPPING / STOPPED, never restarting.

**Safety rules.**
- **Never replace an unreaped child:** SPAWN comes only from BACKOFF, which is entered only after the reap, or after a spawn that created no process.
- **Signal only owned pids:** a KILL action carries the pid from the caller's own spawn result. Pids from control messages never enter the module, and an exit report for another pid is ignored.
- **Stale input:** heartbeats and data claims for another instance are ignored and counted.
- **Arithmetic:** time is clamped monotonic, deadline arithmetic saturates, counters saturate, and the backoff level and shift cannot overflow.

**Three claims.** `proc_ready`, `pipeline` and `sensor_valid` are separate.
- `pipeline` can be set only while process-ready.
- `sensor_valid` can be set only while the pipeline is available.
- Every failure, kill or restart clears all three, so no stale sensor or positioning validity survives a failure.
- **Process health is not sensor health.** The restart budget and the STABLE reset follow process readiness only. A reader that keeps heartbeating while reporting a disconnected or failed sensor (DEGRADED, SENSOR_FAIL, SOURCE_DOWN) is process-ready: those reports change only `pipeline` / `sensor_valid`. They never count a failure, never kill and never block STABLE, because restarting a process cannot reconnect a sensor. The reader's own retry loop and the honest degraded report handle it. Test: `t_sensor_failure_not_counted`.

**Tests** (`tests/test_recovery.c`, 18 deterministic scenarios). Red first: 192 failures against a stub.
- Defaults and the backoff sequence, including levels 0, 64 and `UINT32_MAX`.
- Startup grace, hang and ready-timeout boundaries at the exact nanosecond.
- The crash backoff sequence 1/2/4/8 s, timed from the reap.
- The budget window edge (5th failure 1 ns inside the window exhausts; exactly at 600 s it does not).
- A restart storm: 5 spawns, then EXHAUSTED after 16 s of backoff.
- STABLE reset at 60 s versus 60 s − 1 ns.
- Control EOF and FATAL counted once.
- Delayed termination: KILL_PENDING for 25 h with no replacement and no repeated signal, then a restart timed from the reap.
- Spawn failure with and without an unconfirmed pid.
- Stale pids and instances.
- The three claims and their invalidation.
- A failed or flapping sensor on a healthy reader: no failure counted, STABLE still applies.
- Stop in every state.
- EXHAUSTED decided after the reap of a killed child.
- Clock regression and saturation at the end of `uint64` time.
- Targets: `test-recovery`, `asan-recovery`, `memcheck-recovery`; part of `make test` / `make asan`.

**Targeted mutation checks** (comprehensive integration mutation is reserved for 5D): 14 policy mutants, all detected:
- the hang deadline off by one;
- the window inclusive at 600 s;
- exhausting at 4;
- a reaped kill counted twice;
- KILL_PENDING restarting;
- a foreign pid accepted;
- a stale heartbeat instance accepted;
- no backoff doubling;
- backoff timed from detection rather than the reap;
- claims kept after a failure;
- a sensor valid without a pipeline;
- no clock clamp;
- no STABLE reset;
- a spawn accepted before `restart_at`.

Two of them first failed to compile and were rewritten.

**Carried forward to 5B-5D.**
- Wire the policy into the supervisor:
  - 5B readers: crash, hang and control-EOF recovery;
  - 5C hub restart, with authorizations for the current reader instances re-sent before readers can reconnect;
  - 5D integrated fault verification.
- Reconcile per-source pipeline state from validated heartbeat information (the hub's ACTIVE bits), not only from events that may be dropped.
- Invalidate stale sensor and positioning state after failures (the policy clears its claims; the supervisor's source state must follow).
- An explicit policy for repeated malformed or identity-mismatched control messages (candidate: count them as FATAL after N within a window).
- Preserve critical lifecycle evidence under rate limiting without unbounded logging.
- Evaluate supervisor responsiveness during a spawn (bounded waits, section 9g) and during synchronous fallback logging (unmeasured on the Pi).
- Previously recorded items stay open:
  - the Pi runs of every S4 target and the `fdatasync` latency measurement;
  - DP-1 and DP-2 (section 10);
  - slice 6 (SHUTDOWN with grace, parent death). *(Done, section 9l.)*

## 9i. S4 slice 5B: reader crash and hang recovery in the supervisor

**Scope.** `src/oc_role_supervisor.c` now restarts a failed reader (light or distance) after STARTUP_COMPLETE. `oc_recovery` (section 9h) is the only place where restart decisions are made: the supervisor feeds it observations and executes the actions it returns. Not in 5B: hub restart and re-authorization of surviving readers (5C); heartbeat-bit reconciliation, critical-log priority and integrated fault verification (5D).

**Inputs to the policy** (each observation is fed exactly once):

| Observation | Policy input |
|---|---|
| a reader's pid reaped (SIGCHLD, nonblocking `waitpid`) | `oc_rec_exited`: CRASH, or the awaited reap of a killed child |
| control EOF from a reader that is still alive 200 ms later (`OC_SUP_EOF_GRACE_MS`) | `oc_rec_control_eof`. A reader that is reaped within the grace is a CRASH. |
| a validated heartbeat (decode, then session, instance and pid identity, then `hb_seq`) | `oc_rec_heartbeat`. Process readiness is heartbeat READY or DEGRADED. |
| a FATAL report or a control protocol error from a live reader | `oc_rec_fatal`. Once the reader is reaped, its exit is the failure. |
| time | `oc_rec_tick` once per loop iteration; `oc_rec_next_deadline` bounds the poll timeout. |

**Actions.**
- **KILL** goes to `policy_kill`. It signals only the reader's own spawn pid, and only while that pid is unreaped (state RUNNING or KILLED). The control channel is closed first, so nothing more is accepted from that instance. KILL_PENDING (not reaped within 1000 ms) is logged, and the reader is never replaced before the reap.
- **SPAWN** goes to `begin_replacement`, at most one attempt at a time (`rs`). It:
  1. allocates a **fresh instance** from the session counter (never reused; the hub accepts only a higher instance);
  2. clears the source's hub reports;
  3. sends AUTHORIZE with a fresh `auth_seq`, re-sent every 500 ms with the same `auth_seq`.
  The replacement is spawned only after the **matching** APPLIED/ALREADY ACK (same source, instance and `auth_seq`).
  - Repeated ticks return SPAWN again while the attempt is pending; they are absorbed.
  - The result is reported back through `oc_rec_spawned` or `oc_rec_spawn_failed`. A pid that `oc_spawn_timed` hands over unconfirmed becomes KILL_PENDING.
- **Hub unavailable** (not RUNNING, not process-ready, or its channel closed): the replacement is **deferred**. The policy stays in BACKOFF and nothing is counted. `RESTART_DEFERRED reason=hub_unavailable` is logged once per attempt. The expired backoff deadline is left out of the poll timeout, so nothing spins.
- **No ACK:** after `--ack-timeout-ms`, `RESTART_DEFERRED reason=authorization_unacknowledged` is logged once. Re-sending continues and nothing is counted. *Since 5C the missed deadline is also charged to the hub (section 9j).*
- **Rejection** (STALE, ERROR, ...) is a hub-side fault, not a reader failure. The reader stays down (`reason=authorization_rejected`, not counted) until the hub changes, which is 5C. *Superseded in 5C (section 9j): a refused or unacknowledged authorization is now a counted failure of the hub, which is restarted.*

**Claims.**
- The supervisor keeps the hub's reports per source as **facts** for the current instance: SOURCE_UP, FIRST_SAMPLE, SOURCE_VALID, SOURCE_DOWN, and the reader's SENSOR_FAIL.
- `sync_claims` pushes them into `oc_rec_pipeline` and `oc_rec_sensor`. The policy's `proc_ready`, `pipeline` and `sensor_valid` are the claims; STAT reports these.
- This works in any arrival order: a FIRST_SAMPLE that arrives before the reader's READY heartbeat is applied once the reader is process-ready.
- Every counted failure clears the reader's readiness and the facts.
- Once a replacement instance is allocated, events naming the old instance are logged `STALE_INSTANCE_EVENT` and claim nothing.
- A healthy reader that reports a failed sensor (DEGRADED, SENSOR_FAIL) is not restarted and consumes no budget.

**Lifecycle evidence** (fallback log):
- `RECOVERY_STATE` for every policy transition, with from, to, reason, counted, `fails_in_window`, `next_delay_ms` and restarts.
- `CHILD_KILLED reason=<HANG|CONTROL_EOF|NO_HEARTBEAT|NOT_READY|FATAL>`.
- `KILL_PENDING`.
- `RESTART_AUTHORIZE` (new and old instance).
- `RESTART_DEFERRED`.
- `RESTART_EXHAUSTED`.
- `RECOVERED level=process`, then `level=pipeline`, then `level=sensor`: three separate lines, so process recovery, data-pipeline recovery and valid-sensor recovery are distinguishable.
- `SUPERVISOR_STOP` and SUMMARY add per-reader restart counts and the final policy state.

**Shutdown.**
- `teardown` calls `oc_rec_stop` for both readers before any child is stopped. `oc_rec_stop` never returns an action.
- Exits during teardown take the policy from STOPPING to STOPPED and are never counted.
- `begin_replacement` and the spawn path refuse once a stop is requested.
- A reader waiting in backoff when SIGTERM arrives is never spawned.

**Unchanged.**
- The initial startup is still fail-fast (section 9g). The policy adopts each reader's first instance at its spawn, but acts only from STARTUP_COMPLETE on [REVIEW].
- A hub death after startup is still logged DEGRADED without restart (5C).
- Manual `--role` entry points, SIMULATED/LIVE provenance (a replacement gets the same `--input`; tests check its cmdline), and storage behaviour are unchanged.

**Options** ([REVIEW] tuning; 0 means the policy default):
- `--restart-backoff-ms` (1000);
- `--restart-backoff-cap-ms` (30000; must not be below the initial value);
- `--restart-grace-ms` (5000);
- `--restart-ready-ms` (10000).
The kill wait is `OC_SPAWN_KILL_WAIT_MS` (1000). Hang detection uses the children's `--heartbeat-ms`.

**Tests** (`tests/test_supervisor.c`, SIMULATED, real processes). Red first: 105 failures against the slice-4 supervisor, all in the new scenarios.
- `e_reader_crash_recovers` (SIGKILL of light, then of distance):
  - CRASH counted once;
  - fresh instance 4 authorized and ACKed before the spawn;
  - process, pipeline and sensor recovery in that order;
  - the replacement's cmdline carries `--instance 4 --input sim --supervised`;
  - the other reader and the hub keep running, and the hub's sample counter for the other source keeps rising;
  - the supervisor's descriptor count is unchanged after the restart;
  - no spawn during teardown.
- `e_reader_sigstop_hang_recovers` (each reader): HANG detected 551-552 ms after SIGSTOP (heartbeat period 200 ms, so more than 600 ms after the last heartbeat), then SIGKILL of the stopped pid, reap and replacement.
- `e_control_eof_recovers`: a live child closes fd 3. CONTROL_EOF is counted once, followed by a policy kill and a real replacement; 0 CPU ticks over 2 s afterwards.
- `e_restart_storm_exhausts`: every replacement crashes. Exactly 5 counted failures and 5 light spawns (instances 1, 4, 5, 6, 7), EXHAUSTED after 1554 ms, no later spawn; distance and the hub keep running.
- `e_replacement_startup_failures`: a silent replacement gives NO_HEARTBEAT, one stuck in STARTING gives NOT_READY. Each is killed by owned pid and reaped, and the next attempt gets instance 5.
- `e_delayed_termination`: `openchair_killseam` (test-only, `--wrap=kill`) swallows the HANG SIGKILL. KILL_PENDING follows, with no replacement, no new authorization and no second signal for 2 s. When the test kills the reader, the reap leads to BACKOFF and then a replacement.
- `e_hub_unavailable_defers`: hub killed, then light killed. One `RESTART_DEFERRED`, one counted failure, no authorization or spawn, no EXHAUSTED, no CPU spin.
- `e_replacement_unacknowledged_defers`: a hub proxy drops replacement AUTHORIZEs. No spawn without the ACK, one deferral line, one count, distance keeps flowing.
- `e_stale_instance_after_replacement`: a hub proxy replays the old instance's FIRST_SAMPLE and SOURCE_VALID after the new AUTHORIZE. Both are logged stale, and PIPELINE_UP and SENSOR_VALID appear only after the replacement spawn.
- `e_shutdown_no_restart`: SIGTERM during backoff. No spawn, no count after SUPERVISOR_STOPPING, the light policy ends STOPPED and distance exits 0.
- `e_parse`: the four options, their defaults and ranges, and cap below initial.
- Two slice-4 scenarios asserted "no restart" (`e_reader_dies_no_restart`, `e_running_control_eof_no_spin`). That behaviour changes intentionally, so they were replaced by `e_reader_crash_recovers` and `e_control_eof_recovers`, which keep their checks (detection, DEGRADED, descriptor release, no spin, teardown).
- The test heartbeat scales with `OC_TEST_TIME_SCALE`, so slow sanitizer and Valgrind children do not trip the 3-period hang check.

**Known limits and risks** (carried forward):
- A reader stuck in KILL_PENDING stays down for as long as the kernel holds it. That is correct, but nothing escalates.
- The instance counter is 32-bit and never wraps in practice. A wrap would be refused by the hub as stale.
- Log volume during a storm: about 10 lifecycle lines per cycle against the 10/s rate limit with a burst of 64. The storm test saw no suppression, but the critical-lifecycle priority path is 5D work.
- Responsiveness during a replacement spawn is bounded by `oc_spawn_timed` (section 9g). The synchronous `fdatasync` per log line is unmeasured on the Pi.
- Responsiveness during a spawn or a slow synchronous log write is unmeasured on the Pi. The heartbeat handling below keeps such a delay from causing a false HANG or masking a real one.

**Heartbeats queued while the supervisor is blocked** (review regression, before the 5B commit):
- A replacement spawn blocks the loop for up to the `oc_spawn_timed` bound, and the other reader's heartbeats queue unread meanwhile.
- **Liveness time.** Hang detection uses each heartbeat's **generation time**: the child's `CLOCK_MONOTONIC` stamp, the same host clock as the supervisor's. `oc_rec_heartbeat_at` clamps it to [previous liveness or the spawn time, receipt time]. A heartbeat read late therefore proves liveness only up to when it was sent, so queued heartbeats cannot mask a hang. A future stamp gains nothing. Readiness and STABLE timing still use the receipt time.
- **Drain before deciding.** Before every policy tick, `reader_step` reads the reader's channel completely (nonblocking, at most 64 × 16 datagrams). The newest available heartbeat is therefore always seen before a hang is judged. After a replacement spawn, no further tick runs in that loop iteration (poll timeout 0); this is defensive.
- **What the test showed.** My first diagnosis was partly wrong. A tick right after a slow spawn still used the loop's pre-spawn `now`, so a false HANG did not occur that way. The real risk is generation-time liveness combined with a partial read: one loop iteration reads only 16 datagrams per channel, so the newest heartbeats can remain unread.
- **Test** `e_heartbeats_queued_during_slow_spawn`. The test-only seam in `openchair_killseam` (`--wrap=execv`) delays the replacement light reader's exec, so the supervisor is really blocked in `oc_spawn_timed`.
  - **Run 0:** a 4500 ms delay, about 22 distance heartbeats queued. The healthy distance reader is not killed or restarted, and light recovers. With the drain disabled, distance was falsely killed: 3 failed checks.
  - **Run 1:** a 1500 ms delay; distance is SIGSTOPped 700 ms into it. HANG fires 0 ms after supervision resumes. With receipt-time liveness it fired 600 ms later: 1 failed check (red, recorded).
  - Unit test: `t_heartbeat_generation_time` in `test_recovery` (19 scenarios).

## 9j. S4 slice 5C: hub crash and hang recovery

**Scope.** The hub is now under `oc_recovery` like the readers, with its **own** backoff and failure budget (5 failures in 10 minutes). Every recovery decision for the hub comes from that policy. Not in 5C: heartbeat-bit reconciliation, a priority path for critical log lines, and integrated fault verification (5D); SHUTDOWN with grace (slice 6).

**Hub failures handled** (each counted once, against the HUB's budget):
- CRASH;
- HANG (more than 3 heartbeat periods since the last heartbeat was generated);
- CONTROL_EOF while alive (after the 200 ms grace);
- a FATAL report or protocol error;
- startup failure of a replacement (NO_HEARTBEAT, NOT_READY, SPAWN_FAILED);
- **refused or unacknowledged authorization**: see below.

The policy's KILL goes only to the hub's own unreaped pid. A hub not reaped within 1 s is KILL_PENDING and is **never replaced before its reap**. After the budget is spent the hub is EXHAUSTED and stays down.

**On a hub failure** (`hub_failed`, called from `rec_apply` for any counted hub failure):
- **Claims voided.** Both sources' hub reports and the readers' `pipeline` and `sensor_valid` claims are cleared, and storage availability becomes `unknown`.
- **Late ACKs.** Every pending authorization is marked unsent, so a late ACK from the dead hub is unmatched.
- **Surviving readers** keep their process, pid and instance. Each live one waits in `RS_REAUTH`.
- **Pending replacements.** A reader replacement waiting for its ACK (`RS_AUTH_WAIT`) keeps its new instance and is re-sent.

**Replacement hub.**
- It gets a fresh instance (`RESTART_HUB`) and is spawned at once (no authorization gate).
- Its arguments are those of the first hub, including `--input`, so SIMULATED/LIVE provenance is unchanged.
- Once it is **process-ready** (heartbeat READY or DEGRADED), each pending authorization is sent with a **fresh `auth_seq`** (`REAUTHORIZE` for survivors, the normal AUTHORIZE for a pending replacement).
- The authorization is re-sent every 500 ms and is applied only on the matching APPLIED/ALREADY ACK (`REAUTHORIZED`).
- Nothing is sent to a hub that is not process-ready.

**Authorization deadline and refusal policy.**
- An authorization not ACKed within `--ack-timeout-ms` (default 2000) of its first send to a ready hub produces `HUB_AUTH_FAILURE reason=unacknowledged`.
- A refusal (STALE, ERROR, SESSION or ORIGIN mismatch) produces `HUB_AUTH_FAILURE reason=rejected`.
- Either way it is a counted **FATAL failure of the hub**: the hub is killed and replaced, and the authorization is re-sent to the next hub with a fresh `auth_seq`.
- Several timeouts against one hub count once, because the policy ignores FATAL when the hub is no longer live.
- **A reader's budget is never charged for a hub problem.**
- A hub that refuses deterministically (for example an origin mismatch) ends EXHAUSTED after 5 attempts. That outcome is bounded and reported.

**Reader reconnects before authorization.** Readers whose hub vanished reconnect with their own backoff (100 ms to 2 s). A connection to the replacement hub before it is authorized is rejected NOT_READY. That rejection is transient for the reader (`permanent_reject` excludes it), so it keeps retrying and is accepted once authorized. A stale socket file left by a SIGKILLed hub is probed and removed by `oc_ipc` (it was already).

**A reader failing during hub recovery.**
- Its own failure is counted against its own budget.
- A pending re-authorization is dropped (`RS_REAUTH` becomes `RS_NONE`, unsent), so the late ACK for its old instance is `ACK_UNMATCHED`.
- Its replacement is deferred until the new hub is ready, then authorized with a fresh instance.

**EXHAUSTED or KILL_PENDING readers** do not block hub recovery. They are simply not re-authorized.

**Claims reported separately.** `SYSTEM_STATE` (fallback log) and `STAT` report:
- hub process readiness (its policy state);
- each reader's policy state;
- per-source `pipeline` and `sensor_valid`;
- **storage**: `n/a` without `--capture-dir`; `ok` only after a STORE_RECOVER from the **current** hub instance; `failed` on STORE_FAIL or the hub's STORE_FAILED heartbeat bit; `unknown` while the hub is down.

`SYSTEM_STATE` ends `complete` or `partial`. It is written immediately when anything is lost, and improvements are coalesced to at most one line per second. `RECOVERED` lines distinguish the levels:
- `level=process` (hub or reader);
- `level=pipeline after=hub_restart|reader_restart`;
- `level=sensor after=…`;
- `level=storage` (replacement hub reopened and recovered the store, with records kept).

**Storage recovery.** Each hub process opens the store with recovery, then captures one window once both sources are active and verifies the readback. After a hub SIGKILL, the replacement reopened the same store, keeping the first hub's 70 records (`trace_kept=70`). It then wrote a new window (store seq 70-139) whose readback passed (`CAPRESULT verdict=PASS`, `CAPRB pass=reopen`).

**Shutdown.**
- `teardown` stops all three policies first, recording each pre-stop state for SUPERVISOR_STOP, so an EXHAUSTED hub is reported as such.
- Replacement spawns refuse once stopping, and a hub waiting in backoff is never spawned.

**Unchanged.**
- The initial startup is still fail-fast [REVIEW].
- The manual role entry points are unchanged.
- The hub needs no changes: it already accepts a higher instance per source and treats its first authorization as valid.

**Logging.** A restart storm in testing exceeded the old burst of 64 lines. SYSTEM_STATE and the extra hub-policy lines pushed it over, and lifecycle lines were suppressed, including SUPERVISOR_STOP in one hub-recovery run.
- The supervisor's burst is now 256; the rate stays 10/s [REVIEW].
- SYSTEM_STATE improvements are coalesced, as described above.
- A real priority path for critical lines remains 5D work. Until then, evidence under an extreme failure rate can still be suppressed (counted in SUPPRESSED lines).

**5B semantics that changed intentionally.**
- A hub that never comes back used to leave readers deferred forever. Now the hub is restarted until its own budget is spent; readers stay deferred meanwhile, uncounted.
- An unacknowledged replacement authorization used to be deferred without action. Now it is charged to the hub.
- `e_hub_unavailable_defers` (now with `hub_exit` replacements) and `e_hub_unacknowledged_authorization` (formerly `e_replacement_unacknowledged_defers`) assert the new behaviour.

**Tests** (`tests/test_supervisor.c`, SIMULATED). Red first: 100 failures in the 12 new or rewritten scenarios; every other scenario passed.
- `e_hub_sigkill_recovers`:
  - CRASH counted for the hub only; fresh instance 4 with `--input sim --supervised`;
  - both readers re-authorized with fresh `auth_seq` values and matching ACKs, after the new hub's readiness;
  - both pipelines and sensors recovered;
  - reader pids, instances and spawn counts unchanged, no reader failure counted;
  - a voided-claims SYSTEM_STATE logged, then a `complete` one;
  - supervisor descriptor count unchanged;
  - `restarts_hub=1`.
- `e_hub_sigstop_hang_recovers`, `e_hub_control_eof_recovers`: the same recovery after HANG and after CONTROL_EOF.
- `e_hub_storage_recovers`: `RECOVERED level=storage` with `records_kept>0`; storage `unknown` while the hub was down, then `ok`; two `CAPRESULT verdict=PASS`, the second store recovery with `trace_kept>0`.
- `e_hub_replacement_startup_failure`: a silent replacement gives NO_HEARTBEAT, a policy kill, and the next instance 5. Readers survive, and nothing is re-authorized at a hub that is not ready.
- `e_hub_kill_pending`: the seam swallows the HANG kill. KILL_PENDING follows, with no replacement hub for 2 s; recovery comes after the reap.
- `e_hub_reauth_reconnect_and_stale_ack`: a proxy holds replacement AUTHORIZEs for 1.5 s.
  - Distance is rejected NOT_READY (`reject_reason=8`), keeps retrying, then is re-authorized and recovers.
  - Light, killed while its re-authorization was pending, causes `ACK_UNMATCHED source=1 inst=1`. Its replacement (instance 5) recovers.
  - Counted: light 1, distance 0, hub 1.
- `e_hub_and_reader_simultaneous`: hub and distance killed together. Each is counted once against its own budget. The distance replacement is authorized only after the new hub is ready; light is re-authorized.
- `e_hub_recovers_with_reader_exhausted`: light exhausted, then the hub killed. The hub recovers (instance 8) and only distance is re-authorized. `SYSTEM_STATE … light=EXHAUSTED … partial` is logged, and SUPERVISOR_STOP reports `light_policy=EXHAUSTED`.
- `e_hub_unavailable_defers`: replacement hubs exit. The hub is EXHAUSTED after 5 counted failures; the light replacement is deferred, counted once, never authorized; distance survives.
- `e_hub_unacknowledged_authorization`: the hub never ACKs. Every missed deadline is a hub failure (5, then EXHAUSTED). Light is counted 1 and distance 0, and there is no light spawn without an ACK.
- `e_shutdown_during_hub_recovery`: SIGTERM while the hub is in backoff. No replacement hub; readers exit 0; `hub_policy=BACKOFF`.

**Known limits** (carried forward):
- No priority path for critical log lines (5D).
- A hub that keeps refusing burns its budget in about 10 s with default timings.
- Reader reconnect latency after a hub restart is bounded by the reader's 2 s backoff cap. It is unmeasured on the Pi.
- While the hub is down, readers keep sampling and their samples are dropped (counted at the reader). There is no buffering across a hub restart, by design (S3A semantics).

## 9k. S4 slice 5D: reconciliation, critical lifecycle logging, protocol failures

**5D.1: Reconciliation from heartbeat level state** (`reconcile_hub`, `reconcile_reader` in `src/oc_role_supervisor.c`). Events can be lost: a nonblocking send can fail, and the hub's events then show a gap in `ev_seq`. Each validated heartbeat repeats level state, and the supervisor now derives claims from it as well as from events. The rules:

| Claim | Removed when | Restored only when |
|---|---|---|
| pipeline (per source) | the hub heartbeat's ACTIVE bit for the source is clear (a lost SOURCE_DOWN) | all of: the ACTIVE bit is set; the **current** instance's authorization was ACKed by **this** hub instance (`auth_hub_inst`); the instance is not retired; the hub's per-source accepted-sample count has **risen** since a baseline taken from the first hub heartbeat after that ACK (a lost FIRST_SAMPLE) |
| sensor validity | the hub's VALID bit for the source is clear (no fresh valid sample: a lost failure report, or stale validity expiring), the reader's heartbeat is DEGRADED, or the pipeline is void | **only hub-side evidence**: the hub's new `LIGHT_VALID` / `DISTANCE_VALID` bit, for a confirmed, non-retired instance with a pipeline (a lost SOURCE_VALID). The bit is set when the latest sample the hub accepted for that source on its current connection had status OK, passed the hub's origin and age checks, and arrived within `OC_HUB_ROLE_VALID_FRESH_NS` (2 s) [REVIEW] |
| storage | the hub's STORE_FAILED bit (a lost STORE_FAIL) | the hub's new STORE_OK bit: this hub instance opened and recovered the store and it has not failed (a lost STORE_RECOVER) |

- **Cumulative counters** are never read as absolute values, only as deltas between consecutive heartbeats of the same instance, after a confirming point. A large total is not evidence of current operation.
- **Ordering.** The hub's control channel is FIFO. The hub applies an authorization (closing any older connection for that source) before it sends the ACK, so every hub heartbeat received after the ACK reflects it.
- **Retired instances.** When a reader's failure is counted, its source is **retired**: hub events naming that instance are logged `STALE_INSTANCE_EVENT` and change nothing. Its authorization and baseline are void.
  - This covers an authorization the hub applied just before the reader failed: the late ACK is unmatched (5C), and neither events nor reconciliation can claim anything for the old instance.
  - Only the replacement's fresh instance ends retirement.
- **Logging.** Every fact that reconciliation changes is logged (`RECONCILED fact=… value=… reason=…`, routine) and counted (`reconciled=`, since S4.7 in SUPERVISOR_COUNTERS). The counter means "facts first established by heartbeat evidence". That includes events that were merely **late**: for example, the STORE_FAILED bit can reach the supervisor before the STORE_FAIL event. It is therefore not a count of lost events.
- **When it runs.** Reconciliation stops once the supervisor is stopping (review finding).
- **Regained versus recovered.** A healthy process whose connection or sensor was lost and then regained is logged `REGAINED level=pipeline|sensor after=reconnect` (routine). `RECOVERED` (critical) is reserved for recovery after a counted process failure (`after=reader_restart|hub_restart`), so a flapping sensor cannot drain the critical budget (review finding).
- **Codec.** The codec rejects a hub heartbeat that sets STORE_FAILED and STORE_OK together (review finding).
- **Contract correction** (focused check after the 5D report). The first 5D rule restored validity from **reader-side** evidence: a READY reader whose sent count rose with no non-OK samples. Together with a rising hub count, that proves only that the reader is healthy and that the hub received *some* samples. The hub's count includes non-OK samples and samples that failed its origin or age checks, so this weakened the original contract: validity means "an OK sample accepted by the hub for the current instance" (SOURCE_VALID).
  - **Now:** only the hub's VALID bit restores validity. Reader-side evidence can only void it.
  - **Reader-side health** is reported separately in `SYSTEM_STATE` as `reader_l` / `reader_d` (`ok`, `failing`, `starting`, `down`), distinct from valid-measurement availability (`valid_l` / `valid_d`).
  - **Tests:** `e_validity_requires_hub_evidence` (fail-first: with the old rule, light was marked valid while the hub reported no fresh valid sample) and `e_stale_validity_expires`.
- **New hub heartbeat bits: STORE_OK (8), LIGHT_VALID (16), DISTANCE_VALID (32).** The codec's `c4` rule becomes `<= 63`, with STORE_FAILED and STORE_OK mutually exclusive. **[REVIEW: Kacper]** (byte-level change).
- **Compatibility.** A decoder built before 5D rejects `c4 > 7`. Paired with a newer hub, it would treat every hub heartbeat as malformed and judge the hub hung, then restart it until EXHAUSTED.
  - This is acceptable now only because every role in a session runs from the same executable, so mixed versions cannot occur.
  - If components are ever built, upgraded or deployed separately, `OC_CTL_VERSION` must be bumped first. An older peer then rejects the newer version cleanly, instead of misreading it.
  - The encoding is otherwise unchanged: the same field and size. The new bits are level state repeated every heartbeat, and no event semantics changed.

**5D.2: Critical lifecycle logging** (`oc_fallback_log`).
- **Second bucket.** Events flagged `critical` have their own bucket: burst 128, 5 per second for the supervisor **[REVIEW]**.
- **Borrowing.** A critical event uses its own token, or borrows a routine token when its own bucket is empty. A routine event never takes a critical token.
- **Bound.** Both classes stay bounded: admitted events over T seconds are at most (burst + critical_burst) + (rate + critical_rate) × T.
- **No queue.** Nothing is queued: an event is written now or counted as suppressed.
- **Accounting.** `SUPPRESSED` lines gain `critical=` and `critical_total=`; `LOG_CLOSE` gains `suppressed_critical=`.
- **Unchanged.** Rotation and its disk bound are unchanged. The log is the supervisor's own file, independent of the hub.
- **No persistence guarantee.** When every output fails, lines are counted LOST and no persistence is claimed. Complete 48-hour evidence archival stays a separate requirement (issue #43).

**Classification in the supervisor** (`critical_ev`):
- **Critical:**
  - spawn, exit, kill, KILL_PENDING, EXHAUSTED;
  - `RECOVERY_STATE`, `RECOVERED`;
  - replacement and re-authorization lines, `HUB_AUTH_FAILURE`;
  - control EOF and protocol violations;
  - startup and shutdown;
  - `DEGRADED` caused by a process failure.

  All of these are bounded by the restart budgets (at most 5 counted failures per child per 10 minutes, about 15 lines each) or happen once per run.
- **Routine:**
  - `HB_SUMMARY`, `SYSTEM_STATE`;
  - sensor and source events, `DEGRADED` for sensor, source or storage reports after the first;
  - rejected or stale messages, `RECONCILED`.
- **Burst.** The provisional 5C burst of 256 is no longer needed: the routine burst is back to 64.
- **Measured.** A sensor alternating fault and OK at 200 samples/s exhausted the routine budget. A light restart storm then ended EXHAUSTED during that flood, and the run's shutdown kept every lifecycle line: 5 spawns, 5 exits, 5 counted failures, RESTART_EXHAUSTED, SUPERVISOR_STOPPING and SUPERVISOR_STOP, with `suppressed_critical=0`. Before this change, the same test lost the whole storm and both shutdown lines.

**5D.3: Protocol failures and responsiveness.**

| Input | Handling |
|---|---|
| isolated malformed, oversized or misdirected datagram | counted (`rx_bad`), ignored |
| identity mismatch (session, instance, pid) | counted (`id_rejects`, first 3 logged), ignored |
| stale identity (an older instance's events) or repeated or older seq | counted (`stale_events`, `hb_stale`, `ev_stale`), ignored; expected around restarts |
| **sustained** invalid traffic: more than 20 invalid datagrams or identity mismatches from one instance within a 10 s window **[REVIEW]** | `PROTOCOL_VIOLATION`, then **one** counted FATAL failure: policy kill and restart |
| wrong protocol version | fatal at once (unchanged), one counted FATAL |

- **Counting once.** Each process failure is counted at most once. The policy ignores FATAL, control EOF and a second detection while the child is KILLING or KILL_PENDING. Its reap after a counted kill is not counted. Tests assert exactly one counted line per incident.
- **Fixed windows.** The invalid-traffic window is fixed, not sliding, so a burst split across a window boundary can reach almost twice the limit before acting (documented, bounded).
- **Drain fairness.** Each loop iteration reads at most 64 × 16 datagrams per child, then moves on. Signals, reaping, deadlines and the other children are therefore handled every iteration even under a flood.
  - Measured: a light reader sent 400 stale duplicate heartbeats per heartbeat. Distance and the hub were not judged hung, and a killed distance reader was reaped, authorized and replaced. SIGTERM stopped the supervisor in 50 ms.
- **Unchanged:** generation-time heartbeat liveness and the 5B slow-spawn regression (passing).

**Fresh-context review** (Sonnet, read-only, run while the regression ran): no CONFIRMED major defect; seven PLAUSIBLE or NIT items.
- **Fixed with regression tests:**
  1. Critical RECOVERED lines from a flapping or reconnecting healthy reader. They are now routine REGAINED (`e_reconcile_dropped_source_down` asserts REGAINED and no RECOVERED). `e_flapping_sensor_is_routine` checks a sensor flapping once a second with SOURCE_VALID dropped: regains come from reconciliation only, nothing is counted, no RECOVERED is logged, and `suppressed_critical=0`.
  2. A duplicate ACK could be accepted for a retired instance, because `auth_sent` was left set. It is now cleared on every counted reader failure, and the stale-ACK test asserts that no ACK is accepted for the dead instance.
  4. The contradictory STORE_FAILED with STORE_OK combination is now rejected (`test_ctl_msg`).
  5. Reconciliation during teardown is now gated on `!stopping`; `e_shutdown_no_restart` asserts no RECONCILED after SUPERVISOR_STOPPING. That assertion already passed before the fix, so it characterizes the behaviour rather than detecting the bug.
- **Documented:**
  - 3: the invalid-traffic window is fixed, not sliding (design limit, [REVIEW]);
  - 6: the meaning of `reconciled=` (above).
- **Test weaknesses fixed:**
  - the stale-ACK assertion is now positive (the first light PIPELINE_UP after the crash carries the new instance);
  - the last SUPPRESSED line is checked;
  - the naps in the flood and isolated-invalid tests scale with `OC_TEST_TIME_SCALE` (the unscaled drain-fairness nap failed once under Valgrind: the flood had not started yet, and no memory error was involved);
  - `rx_bad` is checked numerically;
  - the numeric event codes in the drop lists are pinned by a `static_assert`.

**Focused re-review** (the Sonnet `slice-reviewer` agent, once available in the session; read-only) covered the review fixes and the mutation-driven tests: no CONFIRMED defect.
- **Fixed:**
  - A pending counted recovery could be relabelled `after=reconnect` by a later connection loss, and so logged as routine REGAINED. Reconciliation now sets the reconnect cause only when no recovery log is pending. This fix has no deterministic test: the crash-then-disconnect window cannot be staged reliably.
  - The flapping and clean-interval tests now scale their sample periods with `OC_TEST_TIME_SCALE`.
  - The retired-events proxy replays 300 ms × scale after SOURCE_DOWN, so the replay cannot beat the reap.
  - The clean-interval test now requires that reconciliation actually ran.
  - The new-samples check waits instead of checking once.
  - A redundant clear in `rec_apply` was removed.

**Comprehensive Slice 5 mutation campaign** (5A-5D; 39 mutants: oc_recovery 4, fallback-log critical class 4, codec 2, hub 1, supervisor 28). Each mutant ran the scenarios aimed at it.
- **First pass:** 27 detected, 9 survived, 3 did not build.
- **Survivors that revealed real test gaps**, each closed by a new targeted test:

| Mutant | Gap | New or changed test |
|---|---|---|
| S16 partial drain (16 datagrams per step) | the slow-spawn test queued only about 22 heartbeats | run 0 now queues about 45 |
| S6 no retirement; S25 retired events accepted | no test delivered old-instance events between a crash and the replacement's authorization | `e_retired_instance_events_after_crash` |
| S7 reconcile without confirmation | ACK and samples always coincided | `e_reconcile_waits_for_ack` (ACKs held 1.5 s by the hub proxy) |
| S8 reconcile without new samples | fast readers always had new samples | `e_reconcile_needs_new_samples` (one light sample per 3 s; evidence `new_samples=+N` in the note) |
| S10 validity ignores non-OK samples | the SENSOR_FAIL event always cleared validity first | `e_reconcile_validity_needs_clean_interval` (SENSOR_FAIL and SOURCE_VALID both lost; evidence `non_ok=+M` in the note) |
| S24 a DEGRADED reader keeps validity | SENSOR_FAIL was never lost | `e_reconcile_degraded_reader` (light proxy drops SENSOR_FAIL) |

- **Rewritten so they build:** S9, V1 and S14; all three detected.
- **Second pass:** only the survivors and the rewritten mutants were re-run against their targeted tests; all were detected except two.
- **Final:** 37 of 39 detected. The 2 survivors are different in kind:
  - **S19** (`sync_claims` instance guard removed) is **equivalent**: `oc_rec_pipeline` and `oc_rec_sensor` check the instance themselves, so only a stale counter differs.
  - **V3** (reconciliation not gated on `!stopping`) is **NOT equivalent and NOT deterministically verified**. The gate does change behaviour when a hub heartbeat arrives during the ~50 ms teardown window, but no test can force that timing reliably. It stays an unverified defensive change.
- **Superseded by the contract correction:** S10 ("validity ignores non-OK samples") targeted the reader-side restoration rule, which no longer exists. Its test, `e_reconcile_validity_needs_clean_interval`, was removed with the rule. S10 stays in the campaign record as detected at the time, against code that has since been replaced.
- **Selective mutants for the corrected rule:**
  - W1 (validity restored without the hub's VALID bit): detected by `e_validity_requires_hub_evidence`.
  - W2 (a missing bit does not void validity): first survived, then detected after `e_stale_validity_expires` was added.
- **Single-mutant re-check:** after the final ASan run exposed a test-design fault in `e_reconcile_degraded_reader` (see Verification status), S24 was re-run against the corrected test and is still detected.
- **Reconciliation notes can be suppressed.** While building the S10 test, a 200/s sensor-event flood exhausted the routine budget and suppressed the routine RECONCILED notes. The claims themselves are unaffected; only their notes are rate-limited. The test therefore uses a slower flap and asserts that nothing was suppressed.
- The fresh-context review's test findings and the mutation work above also replaced a vacuous assertion in the stale-ACK scenario with positive checks.

**Verification status of the final 5D code** (convention in CLAUDE.md "Verification strategy").

Completed on the final code:

| Check | Result |
|---|---|
| `make test` (plain, every suite) | rc 0 |
| `make asan` (ASan/UBSan, every suite, time scale 3) | rc 0, 0 FAIL, 0 sanitizer reports (re-run after the test fix below) |
| `memcheck-flog` (Valgrind, fallback log incl. critical class) | rc 0 |
| `memcheck-ctl` (Valgrind, control codec and transport) | rc 0 |
| `memcheck-recovery` (Valgrind, recovery policy) | rc 0 |
| `memcheck` (Valgrind, smoke) | rc 0 |
| comprehensive Slice 5 mutation campaign | 37/39 detected; S19 equivalent; V3 not deterministically verified (above) |
| fresh-context review (general-purpose agent on Sonnet, slice-reviewer instructions) plus a focused re-review (`slice-reviewer`) | no confirmed defect; findings addressed above |

- **The first final `make asan` run failed one assertion** in `e_reconcile_degraded_reader`, with no sanitizer report. The light sensor alternated fault and OK every 5 ms. That flood of routine SENSOR_OK events exhausted the routine log budget and suppressed the routine RECONCILED note the test reads. The claim logic was correct; the observation was lost.
- **The test now samples every 200 ms × scale** and asserts that nothing was suppressed. It passes under plain and ASan, and S24 is still detected. `make asan` was then re-run in full on the final code: rc 0.

**After the contract correction** (hub-side validity evidence; it changed the codec, the hub and the supervisor): `make test` rc 0; `make asan` rc 0 (0 FAIL, 0 sanitizer reports); `memcheck-ctl` rc 0; `memcheck-hub` rc 0.
- `memcheck-flog`, `memcheck-recovery` and `memcheck` (smoke) ran before the correction. The fallback log and recovery modules did not change, and the smoke test does not use the changed paths.

**Deferred to Slice 7:** the full multiprocess Valgrind run, `memcheck-supervisor`: every supervisor scenario with Valgrind tracing every child at time scale 8, over an hour.
- **Last attempt:** run during 5D before the review fixes. It reported **zero memory errors across 230 Valgrind logs**, but **one timing assertion failed**: the drain-fairness "flood was real" check, because its naps were not scaled. The naps were scaled afterwards.
- **What this is not:** that run covered earlier 5D code and did not pass, so it is **not** a passing Valgrind verification of the final 5D code.
- **Last full pass:** the last complete `memcheck-supervisor` pass was on the S4.5C code (188 logs, no errors).

**Remaining limitations** (not removed by 5D):
- every fallback-log line is written and `fdatasync`ed synchronously (Pi latency unmeasured);
- `fork` and `exec` in `oc_spawn_timed` and other system calls can block in the kernel; the waits are bounded, the latency is not;
- a process stuck in the kernel stays KILL_PENDING indefinitely and is never replaced;
- a flood keeps the supervisor's CPU busy while it drains (the protocol-violation policy ends sustained invalid traffic; valid-but-stale floods are only drained);
- all timings are host measurements; none is Pi evidence.

## 9l. S4 slice 6: orderly shutdown, parent death and process cleanup

**Shutdown sequence** (`teardown`, `stop_group`, `wait_reaped` in `src/oc_role_supervisor.c`; it reuses the existing teardown, control channel and policies):
1. **Stop the policies.** Every restart policy is stopped (`oc_rec_stop`) before anything else, so no exit during shutdown is counted or restarted. The pre-stop states are kept for the report.
2. **Readers, then the hub:**
   - SHUTDOWN (reason NORMAL, `grace_ms` = `--teardown-ms`, at most 60000) goes to each running child (`SHUTDOWN_SENT`, critical).
   - The channel stays open and is drained during the grace, so final heartbeats and FATAL reports are read.
   - A SHUTDOWN that cannot be sent falls back to control EOF, which the children also obey.
   - Children already killed by the policy get no SHUTDOWN.
3. **Wait** up to the grace, reaping as children exit. A second SIGTERM or SIGINT ends the grace at once (`SHUTDOWN_FORCED`).
4. **Escalate.** A child still alive gets SIGKILL, which a SIGSTOPped process cannot ignore (`CHILD_KILLED reason=shutdown_grace_expired|second_signal`), then up to `OC_SPAWN_KILL_WAIT_MS`.
5. **Report the rest.** A child still alive after that is `KILL_PENDING` and is left behind at exit. User space cannot always terminate a process stuck in the kernel, and the supervisor does not claim it did.
6. **Outcome**, in SUPERVISOR_STOP and SUMMARY:
   - `shutdown=clean`: every child exited by itself;
   - `shutdown=forced`: some needed SIGKILL, and all were reaped;
   - `shutdown=incomplete`: something was left KILL_PENDING. Exit code 4.

   SUPERVISOR_STOP also gives `exited=`, `killed=` and `kill_pending=`. Owned descriptors (control channels, the signalfd, the log) are closed on every path, and no child is replaced during shutdown.

**Draining and storage.**
- Readers stop first, so the hub reads their BYEs.
- The hub, stopped last, finishes its capture and closes the store (`finish_and_report`). In the test, a capture interrupted by SIGTERM still read back its records after reopen.
- **Limitation (not changed in this slice):** datagrams a reader had queued **behind its BYE** are discarded by the hub by design (`oc_hub.h`, "Callbacks"). The data-plane end-of-stream issues DP-1 and DP-2 (section 10) are still separate regression work and are **not** bundled here. A reader's samples still in flight at its shutdown may therefore be lost; they are not counted as delivered.

**Supervisor death.**
- Children notice an unexpected supervisor death (including SIGKILL) by control EOF: the kernel closes the socketpair. Measured: real children were gone 0 ms after the supervisor's SIGKILL.
- **New:** `oc_spawn` sets `PR_SET_PDEATHSIG(SIGTERM)` in the child, which survives exec, with a `getppid` check for a parent that died before the call. A child that is not reading its channel is therefore also stopped in an orderly way. Measured with a light proxy that never reads fd 3: 0 ms with the signal; it survived without it (red run).
- **Orphaned process group.** If the supervisor leads its process group (as each test run does, and a service manager may arrange) and a child of it is **stopped** when the supervisor exits, the kernel sends SIGHUP followed by SIGCONT to the now-orphaned group (POSIX job control). That releases a stopped orphan, which then exits. A process truly blocked in the kernel is not released. This surfaced in testing: the simulated stuck child in `e_shutdown_incomplete_kill_pending` (SIGSTOP plus swallowed SIGKILLs) disappeared shortly after the supervisor exited. The test now asserts what the supervisor reports, and proves from the seam's record that both SIGKILLs were swallowed (the child was never killed); it does not assert the child's fate after the supervisor exits.
- **Limitation:** a SIGSTOPped child cannot act on either signal until it is continued. Only a parent-death SIGKILL would remove it, and that would rule out an orderly stop (storage sync) for every other child.

**The orphaned fake hub (investigated).** The 12-hour-old orphan found in 5D was a `hub_stubborn` fake hub: it ignores control EOF and SIGTERM by design. Its supervisor had been left running by an interrupted `test_supervisor`, which had no cleanup for the processes it forks: no process group, no parent-death signal, no signal handlers. When that supervisor eventually died, the stubborn hub outlived it. **Harness fix** (`tests/test_supervisor.c`):
- Each supervisor run leads its own process group (`setpgid`), and fake proxies' real children inherit it.
- Each run gets `PR_SET_PDEATHSIG(SIGTERM)`, so a SIGKILLed test runner leaves supervisors that tear their children down. Verified: the supervisor logged `SUPERVISOR_STOPPING reason=SIGTERM`, SIGKILLed the stubborn hub after its 20 s grace, and nothing of the run remained.
- SIGTERM, SIGINT, SIGHUP, SIGALRM, SIGQUIT and `atexit` kill exactly the process groups of live runs, and nothing else. Verified: `timeout -s TERM` interrupted the full suite mid-scenario and 0 processes of the run remained.
- After every run, the run's process group must drain within 3 s × scale. Otherwise the test fails (`leftover processes in the process group`) and the group is killed. Only a test that expects a stuck child (`expect_leftovers`, the KILL_PENDING case) opts out.
- `tests/mp_harness.h` was checked and already safe: its children have `PR_SET_PDEATHSIG(SIGKILL)` and a parent check.

**Tests** (fail-first: 23 failures across the new and changed scenarios):

| Test | Shows |
|---|---|
| `e_orderly_shutdown` | SHUTDOWN to readers, their exits, then SHUTDOWN to the hub; all exit 0; the capture running at SIGTERM read back after reopen; `shutdown=clean exited=3`; nothing counted |
| `e_sigterm_before_hub_ready` | first startup phase, silent hub: no reader spawned, hub SIGKILLed after the grace, `shutdown=forced` |
| `e_sigterm_during_startup` (existing) | authorization phase |
| `e_shutdown_escalates_stopped_children` | SIGSTOPped light and hub: SIGKILL after the 500 ms grace, reaped, about 1.0 s in total, `shutdown=forced killed=2` |
| `e_second_signal_skips_grace` | a 20 s grace ended about 0.1 s after the second SIGTERM |
| `e_shutdown_incomplete_kill_pending` | both SIGKILLs swallowed by the test seam: `KILL_PENDING`, `shutdown=incomplete kill_pending=1`, exit 4, the reader really left behind (then removed by the harness) |
| `e_parent_death_children_exit` | supervisor SIGKILLed: real children and a deaf proxy gone; the run's group drained |
| `e_shutdown_during_reader_recovery` | SIGTERM while a replacement waits for its ACK: nothing spawned, `shutdown=clean exited=2` |
| `e_shutdown_no_restart`, `e_shutdown_during_hub_recovery` (existing) | backoff and hub recovery |

- **Intentional expectation change:** `e_supervised_pipeline` now expects the children's CONTROL_STOP reason SHUTDOWN instead of CONTROL_EOF.
- **Fake hubs** obey SHUTDOWN like real children; `hub_stubborn` still ignores it.
- **Selective mutation check:** 5/5 detected: hub stopped before the readers, no SIGKILL escalation, second signal ignored, KILL_PENDING reported as clean, no parent-death signal.

**Focused fresh-context review** (Slice 7, Sonnet `slice-reviewer`, read-only; scope: shutdown, parent death, descriptor ownership, the 5D validity correction): no CONFIRMED defect, no MAJOR finding.
- **Fixed, with regression tests that were red against the committed Slice 6 code (run in a separate worktree):**
  1. **The shutdown accounting could over-claim "clean".** Children were sampled per group, so a hub that died while the readers were stopping dropped out of the accounting. A non-zero exit also counted as "exited by itself".
     - Every child is now sampled once, when teardown starts. A non-zero exit, or death from a signal the supervisor did not send, counts as `failed`.
     - The outcome gains `unclean`. SUPERVISOR_STOP gains `failed=` (`e_shutdown_counts_abnormal_exit`).
  2. **A live child whose control channel was already closed got no stop request** until the SIGKILL after the grace. It now gets SIGTERM as its stop request; dying of that SIGTERM counts as obeying (`e_shutdown_stop_request_without_channel`).
     - That test is timing-dependent (the policy's 200 ms control-EOF grace can win). It reports an inconclusive run instead of failing.
- **Found while verifying those fixes: truncated shutdown evidence.**
  - A fallback-log line is at most `OC_FLOG_LINE_MAX` (512) bytes, prefix included. Adding `failed=` pushed SUPERVISOR_STOP over the limit, and its tail (`kill_pending=`, `failed=`) was cut to `...[trunc]`. Every shutdown-outcome check failed.
  - In the committed Slice 6 code the line was already close to the limit, so long per-child values could have truncated it too.
  - **Fixed:** the protocol counters (`id_rejects`, `rx_bad`, `hb_gaps`, `ack_unmatched`, `stale_events`, `reconciled`) moved to a separate critical line, SUPERVISOR_COUNTERS, written just before SUPERVISOR_STOP. SUPERVISOR_STOP now starts with the outcome (`exit=`, `shutdown=`, the counts), so an extreme value could only truncate its less critical tail. Realistic worst case: 498 of 512 bytes.
  - **Tests:** the orderly-shutdown and invalid-traffic tests assert that neither line is truncated.
- **Documented, not changed:**
  - **The test harness's `kill(-pgid)`** can in theory hit a recycled process group in the short window after a run's supervisor is reaped. The risk is negligible with large pid spaces.
  - **`group_drained` counts zombies**, so it could fail falsely in a container whose PID 1 does not reap.
  - **Fatal signals early in a run.** A fatal signal before `live_add`, or before the supervisor blocks SIGTERM into its signalfd, is covered only by the parent-death signal. That would end the supervisor without an orderly teardown, which is acceptable for the harness.
  - **A second signal cuts the hub's flush too.** It ends the grace for the hub as well, so the hub's capture flush can be cut short. That is the documented meaning of a second signal.

**Verification** (convention in CLAUDE.md), on the final Slice 6 code:

| Check | Result |
|---|---|
| `make test` | rc 0 |
| `make asan` | rc 0, 0 FAIL, 0 sanitizer reports |
| `memcheck-spawn` (the `oc_spawn` change) | rc 0 |
| test processes or temporary run directories left after the suites | none |

- **Two problems in the first final run**, fixed before the passing run:
  - The ASan build rejected `(void)write(...)` in the new signal handler (`warn_unused_result` under fortification).
  - The incomplete-shutdown test checked the stuck child's liveness after the supervisor exited. That check was racy and tested the simulation rather than the supervisor (see "Orphaned process group" above). It now uses the seam's record of both swallowed SIGKILLs and passed three repeated runs.
- The full `memcheck-supervisor` remains scheduled for Slice 7.

## 9m. S4 final verification (slice 7) and status

**Scope.** Final verification and PR preparation only; no new features. Hardware checks, DP-1/DP-2 and the provisional decisions stay open (below).

**Verification of the committed S4 code.**

| Check | On | Result |
|---|---|---|
| `make test`, `make asan`, `memcheck-spawn` | Slice 6 code, committed unchanged as `18306bb` (every source and test file last modified before the passing run started) | all rc 0 (results retained, not re-run) |
| `memcheck-supervisor` (all 54 supervisor scenarios, Valgrind tracing every child, time scale 8) | `18306bb`, clean working tree | rc 0, **298 Valgrind logs, 0 errors** |
| focused fresh-context review (Sonnet `slice-reviewer`) | Slice 6 plus the 5D validity correction | no confirmed defect; 2 minor findings fixed (section 9l) |

**Review fixes after `18306bb`.** They cover the shutdown accounting (`unclean`, `failed=`), the stop request for a child whose channel is closed, and the split of SUPERVISOR_STOP into SUPERVISOR_COUNTERS plus an outcome-first SUPERVISOR_STOP. They change only `src/oc_role_supervisor.c` (teardown and final report), its header comment and the supervisor tests, so the verification was targeted:

| Check | Result |
|---|---|
| new regression tests, against the committed `18306bb` (separate worktree) | red (fail-first) |
| `make test-supervisor` (all 56 scenarios, plain) | rc 0 |
| `make asan-supervisor` | rc 0, 0 sanitizer reports |
| Valgrind on the 7 `e_shutdown*` scenarios (time scale 8, every child traced) | 31 logs, 0 errors |
| the timing-dependent closed-channel case | arose (conclusive) in all three runs |

- **Not re-run:** the other suites (they do not use the supervisor), the full `memcheck-supervisor` (passed on `18306bb`; the fix does not touch memory ownership beyond one `kill` call and counters), and the mutation campaigns.

**Status of S4** (issue #16), host-tested with SIMULATED input only:
- spawn primitive (4.1);
- fallback log (4.2), with the critical log class (5D);
- control codec and transport (4.3, 4.4);
- supervised roles and supervisor startup (4.4);
- recovery policy (5A);
- reader recovery (5B);
- hub recovery and re-authorization (5C);
- reconciliation and the protocol-failure policy (5D);
- orderly shutdown and parent death (6).

**Outstanding** (not claimed):
- Raspberry Pi runs of every S4 target;
- `fdatasync` latency on the SD card;
- responsiveness during spawn and logging;
- reader reconnect latency after a hub restart;
- the Mechanism E comparison experiments (DESIGN.md §2);
- the 48-hour soak, and long-run evidence archival (#43);
- DP-1 and DP-2 (section 10);
- partner review of every [REVIEW] item, in particular the control-channel byte layouts and the S4.5D hub heartbeat bits;
- the supervisor's own restarter.

## 9n. VL6180X reader completed; `oc_position` placement gate (Kacper; revised interface approved by Alan 2026-12-03)

Details are in `docs/vl6180x.md`. In summary:

- **Driver.** Setup writes and reads back every ranging setting the driver relies on, including max convergence, 1x scaling and interleaved mode off; a mismatch is `-EPROTO`, which becomes IO_ERR.
- **Silent-reset check.** Each attempt on a set-up device first reads `SYSTEM__FRESH_OUT_OF_RESET`, so a reset without a failed transfer is detected.
- **Chip faults.** Range codes 1–5 force re-setup. They stay RANGE_ERR with the raw byte in `aux`, so the `oc_sample` contract is unchanged.
- **Offset calibration.** Optional, defaulting to the factory value, so `OC_VL6180X_CFG_DEFAULT` behaves as before. `distance_probe --calibrate` suggests an offset.
- **Adapter counters.** `oc_distance_get_stats` exposes them.
- **No change to Alan-owned files.**

**`oc_position` (revised interface at #32 head `2eff020` approved by Alan, 2026-12-03).** A pure verdict over distance samples:
- verdicts: UNAVAILABLE, FAULT, NO_TARGET, SETTLING, OUT_OF_RANGE, MOVING, STABLE;
- the window is emptied by non-OK samples, seq breaks and backwards time;
- the verdict's origin is LIVE only if the whole window is LIVE.

It is the distance-side half of "a capture is accepted only while the distance stream shows the reader in range and stable" (DESIGN.md §1). When this section was written it was not called by the hub. *Correction (Stage 2A, section 37):* since S6 (sections 14-15) the hub's `oc_fusion` pushes every domain-checked distance sample into `oc_position` and rejects a capture unless the verdict is STABLE; this runs only with SIMULATED input (the fusion-test path and UI-started test captures with the synthetic definition), because no verified controller profile exists; no LIVE automatic diagnosis uses it. Its thresholds are unchanged and stay **[MEASURE]**; changing them needs Alan's and Kacper's agreement. Kacper's review of the fusion use is part of the consolidated PR.

**Host-tested only.** The original single-shot driver ran LIVE in the 2026-10-30 M3 demo (seen in a video; raw logs not yet committed). The additions above have not run on hardware.

## 9o. PR #50 review response (Kacper, 2026-12-04; host-tested, SIMULATED)

Kacper reviewed #50 at `2410e7b` from the storage and distance-reader side (CHANGES_REQUESTED: one blocking item, one decision, one non-blocking item). The decisions are recorded here as he gave them.

**Decisions (Kacper).**
- **E + D:** confirmed; the CLAUDE.md wording "agreed by Alan and Kacper" is correct.
- **Control-channel byte layouts and the hub status bits:** approved. One executable means no mixed versions; keep the `OC_CTL_VERSION` note (`include/oc_ctl_msg.h`).
- **STORE_OK:** approved as "this hub instance opened and recovered the store, and it hasn't failed". The header must say it is not a durability claim (done). The blocking bug in how it was set is R1 below.
- **Provisional values** (grace 5 s, ready 10 s, stable 60 s, kill wait 1 s, log budgets, protocol limit, 2 s freshness): approved **as provisional**; measured on the Pi before the soak.
- **Fail-fast initial startup:** approved. **Exit 4 for an incomplete shutdown:** approved.
- **The supervisor's own restarter:** deferral approved; it must be decided before the 48 h soak.
- **Merge method:** a merge commit.

**R1 (blocking, fixed): STORE_OK stayed set after the bounded capture closed its store.**
- *Defect.* `store_open` was set once at open and never cleared. `oc_capture_finish` closes the store when the window ends and the hub keeps running, so the heartbeat said STORE_OK and the supervisor said `storage=ok` (also in SUPERVISOR_STOP) for the rest of the run, while the hub's own CAPRESULT showed the store closed. In addition, close, reopen and read-back failures in `oc_capture_finish` set only `CLOSE_FAILED` / `REOPEN_FAILED` / `READBACK`, never `STORE_FAILED`. Because the hub keyed the STORE_FAILED bit, its DEGRADED state and the STORE_FAIL event off `OC_CAPF_STORE_FAILED` alone, a failure at close (where a final fsync error surfaces) still read as healthy.
- *Fix (no wire-format change, no CLOSED state).*
  - `oc_capture_storage_fault()` (`include/oc_capture.h`) returns 0 or a positive errno. It covers the latched `STORE_FAILED` plus, from `oc_capture_finish`, close failure (including the close after the verification read-back), reopen failure and a **storage-side** read-back integrity mismatch (read error, undecodable or foreign record, hole or duplicate in the store sequence, lost newest record, count or content-digest mismatch).
  - Read-back differences caused by sensors or readers are excluded: provenance after a reader restart (`INSTANCE_CHANGED` does raise `READBACK`; the test asserts it), sample-seq order and gaps, timestamps, and non-OK counts that include unstored samples. Ring rotation (`RING_WRAP`) is also excluded. *(Superseded: this first pass also excluded `OPEN_FAILED`; the follow-up below makes an open failure FAILED.)*
  - The result flags, `store_failed` and `store_errno` are unchanged.
  - The hub uses ONE predicate (`hub_store_fault`) for the STORE_FAILED bit, the DEGRADED state and the STORE_FAIL event. It clears `store_open` when the capture finishes, and `finish_and_report` calls `note_store_failure`, so a failure found at close is reported both in the loop and when the capture finishes during shutdown, before the STOPPING heartbeat. After a clean finish neither bit is set and the supervisor reconciles storage to `unknown`. STORE_FAILED is sticky for the hub instance.
  - The supervisor is unchanged except for its comment. Its existing rule (neither bit means unknown) already gives the reviewed behaviour.
- *Documentation.* `include/oc_ctl_msg.h`: STORE_OK is a health indication, not a durability guarantee. STORE_FAILED and STORE_FAIL now name the same condition.
- *Follow-up (final pass, agreed):* storage states are
  - N/A: not requested;
  - UNKNOWN: requested, not yet initialized, or closed cleanly by the bounded capture;
  - OK: opened and recovered;
  - FAILED: the requested store failed to open, or a close, reopen or storage-integrity failure.

  An open failure is now a storage fault: `oc_capture_new` records `oc_store_open`'s errno. The hub sets STORE_FAILED, reports DEGRADED and sends STORE_FAIL with the real errno (EACCES in the test), and it keeps sensing, as before (STORE_OPEN_FAILED line unchanged).
- *Reconcile wording:* a change to storage `unknown` has no event behind it (no CLOSED event; a hub restart sets `unknown` directly), so the supervisor logs it as `RECONCILED ... fact=storage value=unknown reason=hub_status_bits (no claim; no event expected)`. Only the suffix changes, and the line is not counted in `reconciled=`. Every other RECONCILED line is unchanged.

**R2 (decision): "no target" is not a distance-sensor failure.** Accepted: normal absence of a target is not hardware failure.
- Keep three things separate:
  - hardware and communication health (NACK, TIMEOUT, IO_ERR, VL6180X system-error codes);
  - fresh usable measurements;
  - positioning and diagnostic readiness (`oc_position`, fusion in #53).
- **Kacper owns the classifier in `oc_distance`** (is this status/aux a sensor fault or a valid "nothing there"?). It is not implemented here, and his driver is unchanged.
- For now:
  - DISTANCE_VALID keeps its meaning, "fresh OK measurement" (documented in `oc_ctl_msg.h`).
  - Sample statuses, raw `aux` and provenance are unchanged.
  - The supervisor's `degraded=` field in SUPERVISOR_STOP / SUMMARY records **historical** degradation: "degraded at any point in the run", because `mark_degraded` is never cleared. It does not report current health. Current health is the per-child state and the SYSTEM_STATE line.
- **Required consolidation task (before feature freeze).** Integrate Kacper's classifier. Then:
  - (a) the distance reader's SENSOR_FAIL / SENSOR_OK and its DEGRADED heartbeat state (`src/oc_role_reader.c`) use hardware health, not "status != OK";
  - (b) the supervisor's SENSOR_FAIL handler (`mark_degraded("sensor_fail")`, `src/oc_role_supervisor.c`) and the reader-validity reconciliation follow it;
  - (c) DISTANCE_VALID keeps its "fresh OK measurement" meaning. This is SETTLED (2026-12-06), not an open question. The classifier adds hardware health as a separate concept, and diagnostic readiness stays with `oc_position` / fusion;
  - (d) keep the historical `degraded=` field compatible with existing parsers. If the soak needs current health or recovery, add a new field rather than changing this one;
  - (e) review S10's soak runner and evaluation tools: the runner waits for SYSTEM_STATE `complete` before fault injection, and the analyzer requires SENSOR_VALID to establish valid-measurement recovery. With today's semantics an idle device with nothing in front of the VL6180X never reaches `complete`, and every lift-off is a SENSOR_FAIL. A healthy idle soak must not depend on a target being present. S10 tooling is not changed on this branch.
- **Classifier delivered (Kacper, 2026-12-06; host-tested, SIMULATED, plus a LIVE replay):** `oc_distance_health` in `include/oc_distance.h`, specified in `docs/vl6180x.md` §3 "Hardware health". MEASURED / NO_RANGE / FAULT per sample, no debounce; codes 1–5, 9 and 10 and every bus failure are FAULT, scene codes are NO_RANGE. `oc_position` now uses the same rule for its range-error verdicts (codes 9 and 10 move from NO_TARGET to FAULT). Items (a)–(e) above are **still to do**: no consumer calls the classifier yet. A consumer treats only FAULT (or `-EINVAL`) as a sensor failure.
- *Integrated at Stage 2B (YL626-integration, section 38):* (a)–(c) in the readers and the supervisor (38.2–38.3); (d) historical `degraded=` unchanged, with the new `service=` token in SYSTEM_STATE for current readiness; (e) in the soak runner, verdict and `mech_e` (38.4).

**R3 (non-blocking, fixed): stale README statements.** README now states that:
- the supervisor exists;
- supervised operation has four cooperating processes;
- the recovery policy is wired in (values provisional);
- storage failures reach the fallback log;
- the first LIVE Pi evidence is in merged PR #59 (unsupervised M3 demo; `evidence/m3/pi-2026-12-03/` on `main`).

It does not claim that the supervisor has run on the Pi.

**Branch refresh.** `main` advanced from `b01ebb5` to `2fab879` (#58: field-by-field `oc_sample` comparison in `tests/test_ipc*.c`; #59: Pi evidence and Kacper's PROMPTLOG). `git merge-tree` shows a clean merge with no overlap with S4 sources. Refreshing #50 is not required for correctness. A normal merge of `main` (Strategy B) can be added when the corrections are committed; it is not done here.

**Consolidation carry-forward (Strategy B).** The S10 bounded-capture path has the same defect (`YL626-S10-integration:src/oc_role_hub.c`: `store_open` never cleared, `OC_CAPF_STORE_FAILED`-only checks).
- In S10, `store_open` is shared between the capture store and the separate persistent diagnostic store (`h->store`).
- The consolidation must therefore keep this fix for the capture store and keep the persistent diagnostic store's own health and open state separate. While the persistent store is open and healthy, STORE_OK must remain truthful after the capture closes.
- Record both R1 and R2(e) in the consolidated PR.
- Carry forward: `e_hub_storage_recovers` has loose assertions. `flog_has` matches any earlier line, so its `storage=ok complete` waits (before the kill and after recovery) and its `storage=unknown` check can be satisfied by lines from other phases. Tighten them with ordered `line_from` checks during consolidation.

**Focused fresh-context review of the corrective diff (2026-12-06, read-only `slice-reviewer`): no blocker.**
- *F2, fixed.* `rb_storage_mismatch` treats head loss as rotation (RING_WRAP) and skips the count and digest checks. That is sound on the live handle, where `oc_store_read` fails with `-EBADMSG` on any bad record, so head loss there can only be rotation. At the verification reopen, recovery can silently drop a damaged head segment, which looks the same. Fix: after a clean close, `rb[1]` must equal `rb[0]` (rc, records, first and last store seq, per-source counts and digests), otherwise it is a storage fault. A new test shows a real ring wrap stays non-storage. There is no test for a segment damaged between close and reopen: no seam exists, and none was built.
- *F3, fixed.* `e_capture_end_clears_store_ok` now uses `--capture-ms 5000`, so `storage=ok complete` is reached while the store is open. *F4, fixed:* the read-only-directory test skips under root.
- *F1, limitation (documented, not changed).* A storage failure found when the capture finishes during shutdown does reach supervisor reporting: the hub sends STORE_FAIL and the STOPPING heartbeat before closing its channel, the supervisor drains the channel while reaping, and its STORE_FAIL handler sets `storage=failed` even while stopping, so SUPERVISOR_STOP shows `storage=failed`. However:
  - `mark_degraded` ignores every cause while stopping (existing rule), so no DEGRADED line is written and `degraded=` stays 0;
  - `reconcile_hub` does not run while stopping, so a STORE_FAIL lost during shutdown is not recovered from the heartbeat bit;
  - this path has no end-to-end test (no deterministic seam).
- *F5, documented.* After a clean bounded capture, storage is `unknown`, so SYSTEM_STATE reads `partial` (not `complete`) for the rest of the run. That is the required UNKNOWN semantics. Soak tooling that treats `complete` as healthy must account for it; see R2(e) and the S10 carry-forward.
- *F6, partly addressed.* A ring-wrap test was added. Not covered by tests: lost newest record, hole or duplicate, digest-only mismatch, `oc_store_read` rc failure, and corruption combined with a sensor failure. The code paths were reviewed; the instance-change case does not suppress the storage checks.
- *F7, no change.* `-ENOMEM` from `oc_store_read` counts as a storage fault; this is conservative.

**Tests.**
- Fail-first:
  - new supervised `e_capture_end_clears_store_ok` (red on unmodified code);
  - close / reopen failure through the existing `test_capture_faults` fsync wrapper, using a one-shot countdown;
  - read-back integrity through the existing foreign/garbage-record test (red against a stub with the hub's old criterion);
  - open failure: `test_open_failure_is_honest` (ENOENT) and the new supervised `e_capture_open_failure_reports_failed` (a read-only capture directory gives a real EACCES); both red before the follow-up.
- Controls that must NOT become storage failures: instance change (asserted to raise READBACK), backwards time, source lost / missing, arming timeout, interruption (unit), and the shutdown-interrupted capture in `e_orderly_shutdown`.
- `e_reconcile_dropped_pipeline_sensor_storage` now uses `--capture-ms 5000`. It needs storage `ok` together with heartbeat-reconciled pipeline/sensor claims, and failed under ASan once STORE_OK correctly ended with the window. It had depended on the defect. No assertion was removed.

**Verification.** See YL626/evidence/pr50-review-r1/ (README there lists every run).

## 10. Open low-level review items

**Data-plane regression items found during S4 slice 3 (confirmed; FIXED in S10.2, section 25 — the descriptions below are kept as the original finding).** Both lose samples that a reader sent just before it exited, contradicting `oc_hub.h` ("When a connection ends by EOF or reset, every datagram the kernel had queued is read ... and delivered before its SOURCE_DOWN").

- **DP-1: POLLHUP is taken as EOF while datagrams are still queued.**
  - *Affected:* `oc_ipc_recv` (`src/oc_ipc.c`, the `n == 0` branch), which returns `-EPIPE` when `poll` shows `POLLHUP`/`POLLERR`. `service_slot` (`src/oc_hub.c`) then calls `end_conn(..., OC_HUB_CLOSE_EOF)`.
  - *Repro:*
    1. On an `AF_UNIX SOCK_SEQPACKET` socketpair, wrap `sv[0]` in an `oc_ipc_conn` (`fd = sv[0]`, `open = true`).
    2. From `sv[1]`, send a zero-length datagram, then a valid 28-byte SAMPLE, then `close(sv[1])`.
    3. Call `oc_ipc_recv` on `sv[0]`.
  - *Observed (Linux 6.18, WSL2):* `-EPIPE`, while `ioctl(SIOCINQ)` reports 28 bytes still queued. Only a misbehaving reader sends a zero-length datagram.
  - *Remedy:* treat 0 as EOF only when `SIOCINQ` is also 0 (the rule `oc_ctl_msg` uses, section 9f).
- **DP-2: the first `-ECONNRESET` ends the connection while datagrams are still queued.**
  - *Affected:* `oc_ipc_recv` returns `-ECONNRESET`, and `service_slot` (`src/oc_hub.c`) calls `end_conn(..., OC_HUB_CLOSE_RESET)` without reading further.
  - *Repro:*
    1. Same setup as DP-1.
    2. Send one datagram from `sv[0]` that `sv[1]` never reads.
    3. Send a SAMPLE from `sv[1]`, then `close(sv[1])`.
  - *Observed:* the first `oc_ipc_recv` returns `-ECONNRESET` with 28 bytes queued; a second call returns 0 and delivers the SAMPLE.
  - *When it happens in practice:* whenever a reader dies (crash, `SIGKILL`) with hub data unread, for example a BYE.
  - *Remedy:* on `-ECONNRESET`, record the reset and keep reading until EOF as defined in DP-1.

The reproduction program used (development machine, not committed) links the real `oc_ipc.o`; both cases printed the values above. A fix needs its own fail-first tests in `tests/test_ipc.c` and `tests/test_hub.c`. (Done in S10.2: `test_dp1_*` / `test_dp2_*` in both files, section 25.)

`oc_sample` byte layout, enum values and envelope; `SOCK_SEQPACKET` and single-executable launch; reconnect backoff values; restart bounds and the supervisor's own restarter; fallback-log rotation; API signatures and `tick` cadence; batching parameters; on-disk layout and segment sizes; evidence and trace caps; build integration (test registration, POSIX feature macros).

## 11. S5.1: optical signal conditioning and pulse detection (host-tested, SYNTHETIC only)

**Scope** (issue #33, slice 1 of 2). `include/oc_pulse.h` / `src/oc_pulse.c`: a pure, deterministic C23 module that turns LIGHT `oc_sample`s into timestamped rising edges and complete illuminated pulses. No I/O, clock, sleep, threads or allocation; integer (Q8) arithmetic. Flash groups, cycles, agreement and any diagnostic meaning are S5.2 and later. Not wired into the hub: the hub adapter (key + sample from `oc_hub_sample_info`) belongs to the fusion work (#34). **Nothing here has run on hardware.**

**Input contract.** One sample at a time with an `oc_optic_key` (`session_id`, `instance`, `origin`) supplied by the caller from HELLO/the hub, because instance identity is not in `oc_sample`. Rejected with `-EINVAL` and no state change: NULL, an invalid sample, a non-LIGHT source, a key origin other than LIVE/SIMULATED/REPLAYED, or a key origin different from the sample's. A key change is a RESET (stream state cleared, statistics kept).

**Continuity.** A BREAK is raised for SATURATED (ADC clip), any other non-OK status, an OK value at or above `optical_sat_counts`, a seq that is not previous + 1 (wrap is normal), a non-increasing timestamp, or an interval above `max_dt_ns`. A break empties the median filter and aborts a pulse in progress; nothing is ever inferred for the missing interval, and no edge is reported across it. The envelope estimate is kept (resynchronisation). Whether a break invalidates a capture attempt is decided by S5.2 (agreed: it does).

**Pipeline.** Median-of-3 filter, warmup (min/max and successive-difference noise), envelope tracking (dark level `lo`, lit level `hi`, noise), a contrast gate (absolute `min_contrast` and `snr_min` x noise), then 60/40 % hysteresis. While the gate is closed it opens only at a flash-like jump between consecutive outputs, so slow ambient drift alone never opens it. Exact rules: header comment of `oc_pulse.h`.

**Edges and pulses.** A pulse is emitted only for an observed rise and an observed fall within one continuous segment. Each edge carries nominal bounds (transition in `(t_prev, t]` if no outlier) and conservative bounds (`(t_early, t_late]`, valid with at most one outlier per median window); S5.2 must use the conservative pair near timing-class boundaries. A HIGH without an observed rise ends as FALL_UNPAIRED; a HIGH longer than `max_high_ns` is STUCK_HIGH (aborted, warmup restarts).

**Signal-quality view (issue #51).** `oc_pulse_quality()` exposes the existing baseline, lit-level envelope, contrast, noise, last value, state and flags (warmup, low contrast, low SNR, saturated, discontinuous, no stream) for later fusion/UI warnings. They are measurements, not causes: low contrast or saturation is not interpreted as "too much ambient light" without measured evidence.

**Polarity and saturation (checked against the configuration, not measured).** The Adafruit ALS-PT19 breakout's OUT rises with light, read single-ended on ADS1115 A0, so a larger code is brighter [MEASURE]. With the reader's default PGA of +/-4.096 V one code is 125 uV and a 3.3 V supply caps the input near code 26 400; the phototransistor saturates somewhat below its supply, so `optical_sat_counts` = 24 000 (3.0 V) is a placeholder [MEASURE]. A different PGA needs a different threshold; the module does not know the PGA.

**Defaults** (`oc_pulse_cfg_default`). [MEASURE]: nominal period 20 ms (light reader default), warmup 25 outputs, `min_contrast` 200 counts (25 mV), `optical_sat_counts` 24 000. [REVIEW]: `max_dt` 60 ms, `max_high` 5 s, `snr_min` 6, on/off 60/40 %, envelope shifts 1/4/5/9, median3 on. Whether 50 Hz sampling is sufficient for real controller LEDs is unknown; S5.2 enforces runtime resolution checks.

**Limitations.** Ambient changes are not reliably distinguishable from flashes (a flash-like ambient step is reported as a pulse; this is pinned by a test). Undersampling cannot always be detected: a flash or dark interval shorter than about one sample (two with median3) can vanish, producing a valid-looking but different signal (missed flash, merged pulses, aliasing). Very fast ambient ramps can leave `lo` behind; affected flashes are reported as FALL_UNPAIRED, not as pulses. After a large ambient drop a weaker flash may stay below threshold until `hi` decays.

**Tests** (`make test-optic`, `asan-optic`, `memcheck-optic`; `tests/test_pulse.c`, generator `tests/optic_synth.h`; 27 groups, SYNTHETIC deterministic input only): configuration and input validation (state untouched on error), clean square wave with exact edge times and both duration bounds, noise with spikes and jitter, the median's role, rising and falling ambient ramps, drift alone (four ramp rates) never opening the gate, an extreme ramp without false pulses, a persistent ambient step (STUCK_HIGH and recovery), an over-long LED, low contrast, low SNR, constant dark/lit, every non-OK status, ADC clip and optical saturation at the threshold, seq gap/duplicate/wrap, timestamp equal/backwards/stall and the max_dt boundary, no edge across a break with and without median, a run of failed samples not read as dark, reset on instance/session/origin change, seq restart on a new instance, the first flash after a long dark, an outlier at an edge (conservative bounds hold, nominal do not), the pinned ambient limitation, the quality view, statistics, and determinism. Also run by `make test` / `asan` / `memcheck` (since S5.2). S5.2 added `t_w0_ns`/`t_w2_ns` (an output's filter window) to `oc_pulse_out` so dark intervals get conservative bounds while they are still in progress.

## 12. S5.2: flash-pattern recognition (host-tested, SYNTHETIC only)

**Scope** (issue #33, slice 2 of 2). `include/oc_flash.h` / `src/oc_flash.c` wrap one `oc_pulse` and turn its pulses into a **candidate count pattern** or an explicit **rejection**. Pure and deterministic, fixed-size state (`sizeof(struct oc_flash)` = 872 B on x86-64), no allocation. It assigns no meaning: controller lookup (#35), fusion with positioning (#34), UI and storage of results are outside it, and it is not wired into the hub. **Not run on hardware or against a real controller LED.**

**Supported pattern class [REVIEW, provisional].** Count-coded flash groups only: a cycle of 1..`max_groups` (<= 8) groups of 1..`max_flashes` (<= 16) flashes, flashes separated by an intra-group gap, groups by a group gap, cycles by a cycle gap, every flash inside one duration band. The pattern is the vector of counts, e.g. `[2,3]`. Length-, colour- or brightness-coded patterns are not supported, and they **cannot always be identified from sampled intensity alone**: they are rejected only when a distinguishing feature puts a flash outside the band or a gap between classes. Long and short flashes that both fit the band, colour changes at equal intensity, or sub-resolution features are counted as ordinary flashes and produce a count pattern. Use therefore requires documentation confirming the controller is count-coded. The class awaits verified controller documentation.

**Timing profile.** Caller-supplied, no built-in values: `on`, `gap`, `group_gap`, `cycle_gap` bands (min/max each), required to be ordered and disjoint; the space between bands is an ambiguity zone. The tests use an arbitrary synthetic profile (flash 100-400 ms, gap 150-500, group gap 900-1600, cycle gap 2500-6000 ms), which is not controller documentation. Defaults that do exist: `agree_cycles` 2, `min_samples` 3, `capture_max` 60 s (hard cap 120 s), all [REVIEW].

**Classification with uncertainty.** Every flash and dark interval is classified from `oc_pulse`'s conservative edge bounds (with median3 on 20 ms samples: true value +/- 60 ms). A duration enters a class only if the whole interval lies inside the band; straddling or in-between is an anomaly, never rounded. Consequence: real profiles need bands wider than the sampling uncertainty.

**Sampling resolution.** Configuration: `on_min` and `gap_min` >= `min_samples` x nominal period. Runtime: each flash needs >= `min_samples` HIGH outputs and each dark gap >= `min_samples` LOW outputs (checked before the duration band). A flash or gap that left no sample at all cannot be detected; if this happens in every cycle (phase lock) the cycles agree on a wrong count. This aliasing case is pinned by `test_aliasing_limitation_pinned`.

**Attempt rules.** `oc_flash_begin` starts an attempt. Samples timestamped before its `t_start` (also when delivered late) only feed `oc_pulse` (continuity, learned levels) and never bind, reject or contribute; darkness counts only from a fall observed at or after `t_start`, so pre-attempt dark is never reused (`test_begin_excludes_pre_attempt_measurements`, which failed before this rule for late-delivered samples). The first sample at or after `t_start` binds its key (an `oc_pulse` RESET on that sample is expected and ignored). Afterwards a key change rejects (`IDENTITY_CHANGED`) and any `oc_pulse` BREAK rejects (`DISCONTINUITY`, with the break reason): an attempt never spans missing samples, non-OK or saturated samples, timestamp faults or two streams. A sample at or after the deadline ends the attempt by timeout before evaluation. Precedence within one sample: timeout, identity, BREAK, then STUCK_HIGH / CONTRAST_LOST / ABORTED (anomaly; FALL_UNPAIRED inside a cycle too), then PULSE, then dark accounting; so a reset, break or invalidity can never yield an accepted pulse or darkness. Verdicts are frozen until the next `begin`; samples keep feeding `oc_pulse` so stream continuity survives into the next attempt.

**Boundaries and cycles.** A cycle boundary needs >= `cycle_gap_min` of continuously observed dark: consecutive ACTIVE+LOW outputs measured from the latest possible end of the previous flash to the window start of the latest LOW output, with >= `min_samples` outputs. Dark while the contrast gate is closed does not count; tick time never counts. The first cycle is therefore never complete unless a boundary was observed before it, and an attempt typically needs `agree_cycles` + 1 cycles (about 3 cycles: ~18 s for the test pattern).

**Cycle-gap semantics.** A gap between two cycles is closed by the next rise and has a bounded interval; only those gaps are checked against `cycle_gap_max` (consecutiveness for agreement) and recorded in `result.cycle_gap`. The terminating gap after a cycle, including the cycle that completes a candidate, is open: its lower bound reaching `cycle_gap_min` completes the cycle, but its maximum is unknown until a later rise that may never come in the attempt.

**Agreement and rejection.** The first complete cycle is the reference. `agree_cycles` consecutive equal cycles (consecutive = cycle gap wholly inside its band) give CANDIDATE. Any complete cycle different from the reference gives REJECTED `CONFLICT` (no majority, no latest-wins), also across an intervening anomaly. Anomalies (out-of-band or ambiguous flash or gap, undersampling, too many flashes or groups, unpaired fall, stuck high, contrast loss, unobserved dark) discard the cycle in progress and the agreeing run and require a new boundary. Timeout reasons: `NO_SIGNAL` (no complete flash), `NO_BOUNDARY`, `INCOMPLETE`, `NO_AGREEMENT`; per-anomaly counters and `last_anomaly` explain them. A missed flash is never "corrected": it produces a conflict or no agreement.

**Result.** Verdict, reason, break reason, candidate or reference pattern, conflicting pattern, cycles agreed/complete, pulses seen, anomaly counts, attempt and verdict times, the bound key (session, instance, origin: provenance of every contributing sample), observed conservative timing envelopes (flash, gap, group gap, cycle gap; evidence for profile tuning) and the #51 quality snapshot at the verdict with `quality_age_ns`; `oc_flash_quality` gives the live view. The snapshot describes the last sample seen, not current sensor health: after a tick-driven timeout it can be old and look healthy, so consumers must check `quality_age_ns` (`UINT64_MAX` if no sample) rather than treat it as fresh.

**Hardware limitations.** No real controller timing is known; the sampling rate (20 ms) and the optical front end are unmeasured [MEASURE]. Ambient light changes with flash-like timing can still be counted as flashes (S5.1 limitation); agreement over repeated cycles reduces but does not remove that risk. Aliasing (above) is not detectable. A candidate is a count pattern from one stream, not a validated diagnosis: positioning (VL6180X) has not been consulted.

**Tests** (`tests/test_flash.c`, 26 groups, deterministic SYNTHETIC input): configuration (ordering, overlap, resolution, limits; no default profile), invalid input leaves state untouched, clean candidate with exact timing envelopes and frozen verdict, five pattern shapes up to 16 flashes and 8 groups, group/flash overflow, 22 phase offsets across a cycle, partial first cycle never counted, noise + jitter + ambient ramp + spikes, uncertainty boundaries for flash, intra gap, group gap, cycle-gap minimum and maximum, conflicts (direct, missed flash, across an anomaly), missing samples (lead, flash, cycle gap) and a timestamp stall, six invalid statuses incl. saturation, identity change (instance, session, origin), initial binding after a reader restart, runtime undersampling of flashes and of gaps, the pinned aliasing limitation, four timeout reasons incl. no samples at all, tick never establishing darkness, a new attempt after a verdict on the same stream, provenance for LIVE/SIMULATED/REPLAYED labels, the quality snapshot, precedence (BREAK and identity change on the deciding sample), determinism, the state size, exclusion of pre-attempt dark and late-delivered pre-attempt samples, and the quality snapshot age.


## 13. S5 status, agreed decisions and outstanding dependencies (issue #33)

**State.** S5.1 (`91886e5`) and S5.2 (`55d835c`) are on branch `YL626-S5-optical`, in PR #52 against `main` (review requested from Kacper; not merged). Issue #33 stays open for hardware calibration and controller validation. The branch was created from `main` at `16afc6b` and does not depend on PR #50 (S4 supervisor) or PR #32.

**Decisions agreed for S5 (Alan, with Claude Code); approved by Kacper in the PR #52 review (2026-12-07 UTC), provisional where marked.** Decision 9 is confirmed by his replay of the 2026-12-03 LIVE store (section 36.6), and his data shows median3 is needed, not optional.
1. Only count-coded flash groups are supported, provisionally, until verified controller documentation exists. Other protocols cannot always be identified from intensity alone (section 12).
2. Controller timing profiles are always supplied by the caller. No controller defaults exist in code.
3. Complete cycles that disagree cause a final rejection (CONFLICT). There is no majority vote and no "latest wins".
4. By default, two consecutive identical complete cycles are required. This is configurable (2-8) and marked [REVIEW].
5. Once an attempt has begun, any BREAK, or any change of session, instance or origin, rejects it. The pulse detector may resynchronise, but a new attempt is needed. Samples timestamped before the attempt start only feed the detector.
6. Edge timing keeps nominal and conservative bounds. Classification uses the conservative bounds, and an ambiguous value is rejected, never rounded.
7. Sampling resolution is checked twice: in the configuration (`on_min`, `gap_min` >= `min_samples` x nominal period) and at runtime (sample counts per flash and per dark gap). Aliasing that leaves no sample is a documented, test-pinned limitation.
8. Issue #51: a read-only quality view exposes existing values only (baseline, contrast, noise, saturation, continuity). No ambient-light algorithm is added. Flags are not interpreted as "too much ambient light" without measurements. The result's snapshot carries `quality_age_ns`.
9. Polarity: a larger ADC code means brighter light. Taken from the breakout circuit; confirmed by Kacper's LIVE data (room light about 2,600 counts, covered about 740-860; one session, no LED, section 36.6).

**Verification on the final code** (raw output with checksums in `YL626/evidence/s5-1-pulse/` and `YL626/evidence/s5-2-flash/`).
- Fail-first runs against `-ENOSYS` stubs for both modules, and for the pre-attempt/quality-age regressions.
- `make`, `make test-optic`, `make asan-optic` and `make memcheck-optic` all exit 0 (`boundary-check/`).
- `make test` exited 0 once, on the S5.2 code immediately before the boundary-check change (only `oc_flash` and its tests changed after it). It has not been re-run since.
- Not run, by agreement: supervisor-specific suites, a full `make asan`, a full multiprocess Valgrind run, and a comprehensive mutation campaign.
- A few hand mutants were spot-checked:
  - S5.1: 2 mutants, both killed.
  - S5.2: 3 mutants. 2 were killed. The third (removing a dark-reset guard) survived; it is equivalent, because every path it covers already clears dark tracking or rejects the attempt.
- No fresh-context review was run.

**Limitations.** See sections 11-12. In short:
- results are SYNTHETIC only;
- ambient changes are not reliably separable from flashes;
- undersampling and aliasing are not always detectable;
- unsupported protocols can be misread as count patterns;
- conservative bounds of about ±60 ms at 20 ms sampling require wide profile bands;
- the quality snapshot is not proof of current sensor health.

**Outstanding dependencies.**
- #11: live `light_probe` captures. These must measure the sampling rate and noise, confirm polarity and saturation level, and tune the [MEASURE] defaults (`min_contrast`, `optical_sat_counts`, warmup, nominal period) from evidence.
- Verified controller documentation: a real timing profile, and confirmation that the controller is count-coded.
- #34 fusion: a hub adapter from `oc_hub_sample_info` to `oc_optic_key` + `oc_sample`, a distance/stability gate, and use of `quality_age_ns`.
- #35: mapping a candidate pattern to a controller-specific code, from documentation only.
- #41: accuracy evaluation on real captures.
- #51: lighting/quality guidance in S6/S9.
- Kacper's review of PR #52. Its consumer-side assumptions about `oc_sample` include treating `IO_ERR` (status 7) as a BREAK. *Resolved:* Kacper approved #52 (2026-12-07 UTC), including IO_ERR as a shared status and decisions 1-8; decision 9 (polarity) is confirmed by LIVE data (section 36.6).
- Merging the optical tests into `make test`/`asan`/`memcheck` lands with PR #52.
- Raw Claude Code transcripts for this work are refreshed in `YL626/transcripts/` but not committed; they are committed at the next milestone.

## 14. S6.1: position-gated capture core `oc_fusion` (host-tested, SYNTHETIC only)

**Scope** (issue #34, slice 1 of 2). `include/oc_fusion.h` / `src/oc_fusion.c`: a pure, deterministic C23 state machine that combines `oc_flash` (S5) and `oc_position` (PR #32) so that an optical candidate is accepted only when the distance stream covers the whole contributing optical interval. No I/O, clock reads, sleeping or allocation; `sizeof(struct oc_fusion)` = 2096 B on x86-64. It takes the hub's own `oc_hub_sample_info`/`oc_hub_event` plus an explicit processing time `now` (the sample's `t_mono_ns` is its generation time). **Not wired into the hub** (S6.2), no controller lookup (S7, #35), no UI. Result: ACCEPTED (a position-validated candidate *count pattern*, never a diagnosis), REJECTED with a reason, or CANCELLED. The exact rules are in the header comment.

**States.** IDLE -> ARMING (`begin`) -> CAPTURING -> CLOSING -> ACCEPTED; REJECTED / CANCELLED from any active state. Terminal results stay frozen until the next `begin`; `oc_fusion_status` gives live readiness, position verdict and the #51 optical quality view (with its age) independently of the frozen result.

**Timestamp and coverage semantics [REVIEW].**
- *Request.* `begin(now)` empties the position window; distance samples timestamped before the request are discarded even if delivered later, so the validating window and the anchor come from after the request.
- *Start.* At the call where both sources are up, both identities share one session and have `required_origin`, `oc_position` is STABLE and the newest light sample is fresh, OK and below saturation (contrast not required). Anchor = newest distance sample; the optical attempt starts at `t_optic = max(now, newest processed light t + 1)`, so light already processed never counts.
- *Coverage.* Every distance sample during CAPTURING/CLOSING must be contiguous (hub `gap` 0, no backwards time), in domain, STABLE, within `dist_max_gap_ns` of the previous covering sample, and keep the capture-wide min-max within `capture_max_drift_mm` (a slow drift can pass every sliding window).
- *Both arrival orders.* At the optical verdict `t_v`: if coverage already reaches `t_v` -> ACCEPTED; otherwise CLOSING until a covering sample with `t >= t_v`. Late samples with `t < t_v` are still checked and can reject.
- *Freshness and deadlines,* checked at the start of every call (not only `tick`): future timestamp, stale backlog (`now - t > max_arrival_age_ns`), arming timeout, optical silence, and distance silence (`now - last covering t > dist_max_gap_ns + max_arrival_age_ns`, after which no sample that could close the gap can still arrive). Configured durations are capped at 10 min and all comparisons subtract after an ordering check, so nothing overflows.
- *Identity.* A change of session, instance, generation or origin, a discontinuity, a SOURCE_DOWN and a new instance reset the position window in every state, so the window never mixes identities; during CAPTURING/CLOSING they reject. Out-of-domain distance values (OK status outside 0..255 mm) are never pushed to `oc_position` in any state: a guard on the fusion side for the open #32 review item, without changing #32.
- *Limit.* Coverage is sampled evidence, not proof of continuous placement between samples; `dist_max_gap_ns` and the distance period bound the unobserved interval **[MEASURE]**.

**Deviation from the approved plan.** The separate close-out timeout was dropped: the distance-silence rule already bounds CLOSING (a covering sample with `t >= t_v` must arrive by `last covering t + dist_max_gap + max_arrival_age`), so a second knob would be redundant.

**DP-1/DP-2.** Out of scope and not changed. Before relying on the hub, its behaviour was checked in `src/oc_hub.c` on this base: samples of a source are delivered in receive order (one connection per source), duplicates and regressions are never delivered (`handle_sample`), skipped numbers are reported in `gap`, and every end of an ACTIVE connection goes through `end_conn`, which emits SOURCE_DOWN. DP-1/DP-2 drop only datagrams queued behind the last one delivered on a connection. Acceptance uses only delivered samples up to the closing one, every earlier sample of the interval was delivered before it (per-source order, contiguous seq, non-decreasing time), and a SOURCE_DOWN during a capture rejects. Under those properties the losses can prevent an acceptance but not cause a false one. They do not block S6.1. If S6.2 or a DP fix changes any of these hub properties, the argument must be rechecked.

**Defaults** (`oc_fusion_cfg_default`): `arm_timeout` 10 s [REVIEW]; `max_arrival_age` 300 ms, `dist_max_gap` 400 ms, `optic_max_silence` 200 ms, `capture_max_drift` 8 mm [MEASURE]; position thresholds are #32's placeholders [MEASURE]; `required_origin` LIVE. No flash timing profile exists (caller-supplied, as in S5).

**Tests** (`make test-fusion`, `asan-fusion`, `memcheck-fusion`; `tests/test_fusion.c`, 26 groups, SYNTHETIC; the flash profile is the arbitrary S5 test profile, not a controller). The harness plays the hub: per-source latency, arrival-ordered delivery and hub-style `gap`/`ts_backwards`. Configuration and input validation (state unchanged, `now` regression); acceptance with distance ahead of light (no CLOSING) and behind it (CLOSING then ACCEPTED); anchor after the request with late pre-request samples discarded; no retroactive optical samples; arming without light, with saturated or non-OK light, and with contrast-less light (allowed); position rejections MOVING, NO_TARGET, FAULT, UNAVAILABLE and out-of-range readiness; slow drift; distance gap and backwards time; coverage spacing at the limit and 1 ns over; out-of-domain values in capture, IDLE (INT32_MIN/MAX, no overflow), ARMING and terminal states; future timestamps (both sources, IDLE); stale backlog at the limit and 1 ns over, light, and during arming; distance silence in CAPTURING and CLOSING at the limit; optical silence; a late bad sample in CLOSING; SOURCE_DOWN/UP in each phase incl. reconnect during arming; identity changes during arming (instance, session, origin) and capture (instance, generation alone, light instance); provenance (LIVE required with SIMULATED inputs, mixed origins); optical rejection pass-through; cancel/begin errors; frozen result with live readiness; determinism; state size. Six hand mutants were spot-checked and all were killed (`YL626/evidence/s6-1-fusion/mutants-spotcheck.txt`); this was not a mutation campaign.

**Integration base.** Developed on the local-only branch `local/s6-base` (main `16afc6b` + S4 `48a89ae` + S5 `6e9a19e` + PR #32 `c9bf978`, which has unresolved review findings and is included only for development). Not pushed. When the dependencies change, the base is rebuilt and only the S6 commits are replayed.

## 15. S6.2: `oc_fusion` in the hub (host-tested, SIMULATED only)

**Scope** (issue #34, slice 2 of 2). `src/oc_role_hub.c` runs one `struct oc_fusion` when `--fusion-test-begin-ms N` is given; otherwise nothing changes. No new process, IPC message or control-channel type; supervisor, storage and manual-entry interfaces are untouched. No controller lookup (S7), UI or VL6180X ambient sensing.

**Data path.**
- *Samples.* `on_sample` passes every accepted `oc_hub_sample_info` unchanged (generation time `t_mono_ns`, session/instance/generation/origin, `gap`, `ts_backwards`) to `oc_fusion_on_sample` **after** the existing `oc_capture_on_sample` and hub checks, so raw capture and storage behave exactly as before. Processing time is the hub's own receive time `hub_rx_ns` (CLOCK_MONOTONIC).
- *Events.* `on_event` passes SOURCE_UP/DOWN with a fresh CLOCK_MONOTONIC reading, so source loss, reconnect and restart reach fusion.
- *Loop.* `fusion_service` runs every iteration after dispatch (fresh clock): the test trigger (`oc_fusion_begin` N ms after the loop starts), `oc_fusion_tick`, and reporting; the poll deadline includes the next tick (50 ms), so silence deadlines fire with no data.
- *Monotonic `now`.* `oc_fusion` rejects a decreasing `now`. If a clock read fails (the hub then reuses an older stamp) the previous value is held and counted as `clock_held`; it stayed 0 in every run.

**Lifecycle interface (minimal, for the future UI).** The in-process `oc_fusion_*` API plus three runlog lines: `FUSION` (each state change the loop observes; states reached inside one dispatch may be skipped), `FUSSTAT` (with every STAT: state, readiness bits, live position verdict, #51 optical quality flags and age, `clock_held`, `errors`) and one CRITICAL `FUSRESULT` per terminal attempt (verdict, reason and its detail, origin, pattern if ACCEPTED, times relative to the request, coverage statistics, flash verdict). A UI transport is #37.

**Synthetic profile safeguards.** The only timing profile is the S5 test profile, compiled into the hub as `FUSION_TEST_PROFILE` with static assertions tying it to the generator. It cannot produce a LIVE diagnosis: the parser rejects `--fusion-test-begin-ms`, `--sim-flash-pattern` and `--sim-move-after-ms` with `--input live` and the hub option with `--supervised`; the hub refuses fusion setup unless the origin is SIMULATED; `required_origin` is SIMULATED; and every result line carries `profile=SYNTHETIC-TEST diagnosis=NONE`.

**SIMULATED generators** (`oc_sim_source`). `oc_sim_flash_reading(rel_ns)`: 3 s dark, then 2 + 3 flashes of 200 ms (300 ms apart, 1.2 s group gap), repeating, 2000 / 5000 counts. `oc_sim_moving_reading(seq)`: 40/60 mm alternating. The SIM backend evaluates them from each sample's own timestamp relative to its first, so the waveform follows the clock even when the loop overruns; `--fault-every` still wins.

**S6.1 adjustments from this slice.**
- `OC_FNR_PROVENANCE` now reports only a *known* wrong origin. Before, sources that were merely down also set it, which `FUSSTAT` showed as a misleading "PROVENANCE". Fail-first output is in the evidence.
- New unit groups pin CLOSING behaviour. A frozen candidate does not hide light loss or restart, a light identity change, a future light timestamp or a distance gap. CLOSING is bounded by `dist_max_gap + max_arrival_age` with no separate timeout, checked at distance latencies of 60/150/250/299 ms and with a stalled or lagging distance stream.
- **[REVIEW]** A *lost light sample after* the candidate time does not reject. Per-source order means every light sample up to `t_v` was delivered and checked before the candidate, so later light samples are not evidence for the frozen pattern.

**Multiprocess scenarios** (`tests/test_multiproc_fusion.c`, `make test-fusion-mp`; faults are injected about 3 s into CAPTURING):

| | Scenario | Result |
|---|---|---|
| F1 | valid pattern, stable placement, raw capture on | ACCEPTED `pattern=2,3`, `max_spacing_ms=50`; capture PASS, both read-backs exact |
| F2 | distance reader SIGKILL | REJECTED `DISTANCE_LOST`; readiness `DISTANCE_DOWN`; hub and light continue |
| F3 | `--sim-move-after-ms 5000` | REJECTED `POSITION` / `MOVING` |
| F4a | light drops its connection (SIGUSR1) and reconnects | REJECTED `LIGHT_LOST`; result stays frozen while readiness returns to ready |
| F4b | light reader SIGKILL | REJECTED `LIGHT_LOST`; readiness `LIGHT_DOWN` |

**Limitations.** SIMULATED only. Timing on a loaded Pi is unknown [MEASURE]. One attempt per hub process, triggered only by the test option. Fusion is disabled for LIVE input until a verified controller profile exists (S7/#35). `FUSION` lines may skip intermediate states. DP-1/DP-2 are unchanged: F2/F4b rely on the SOURCE_DOWN that follows the end of a connection (section 14).

**Defects found during S6.2 verification (fixed before the final evidence).**
- *Hub, review.* The first integration returned from the loop whenever `cap_report_rc` was set, which would also have stopped the hub after an undelivered **STORE_FAIL** line; previously the hub kept running and exited 4 only at the end. Fusion now has its own `fus_report_rc`; `oc_role_hub.c` is purely additive relative to the integration base.
- *Test harness, found by the first Valgrind run.* Under Valgrind, F2-F4b reported ACCEPTED. This was not a false acceptance; three test bugs caused it. (1) The mid-capture delay used `WAIT_UNTIL`, which scales by `OC_TEST_TIME_SCALE`, so it outlasted the real-time attempt and no fault was injected. (2) The Valgrind branch then skipped the injection silently. (3) Cleanup left the un-killed reader running, and it reconnected to the next scenario's hub with the same instance, feeding F3 unmoving distance data. Fixes: the delay is 3 s of real time; an injection that cannot happen during CAPTURING fails the scenario in every mode; every child is always stopped; and the untouched sources must show exactly one connection to their scenario's hub. Fusion behaved correctly throughout: a manual re-run with a Valgrind'd moving distance reader was rejected `POSITION`/`MOVING`.

**Decision (approved 2026-12-02): optical sample loss after the candidate.** In CLOSING, a light sample lost *after* the optical verdict does not reject the attempt. This rests on the missing samples lying provably outside the contributing interval `[t_optic, t_v]`:
1. The verdict is decided on a delivered light sample with timestamp `t_v`.
2. The hub delivers each source's samples in order and never delivers duplicates or regressions (`handle_sample`, section 14). So a later `gap` reports only sequence numbers after the last delivered sample, which is at or after the deciding one.
3. A reader assigns sequence numbers in acquisition order and timestamps each attempt with CLOCK_MONOTONIC after it. Missing samples therefore have `t >= t_v`, after the decision, and cannot have contributed to it.

`test_closing_faults` pins this, asserting that the removed sample's timestamp lies after `t_candidate_ns`. If step 2 or 3 ever changes (e.g. reordering, or timestamps not following the sequence), this decision must be revisited. Rejection during CLOSING is kept for relevant source loss or restart (`LIGHT_LOST`/`DISTANCE_LOST`), identity changes and timestamp faults (future or stale) on either source, and for every distance fault.

## 16. S6 status (issue #34)

**Host-side SIMULATED integration complete; NOT hardware-verified and NOT LIVE-diagnosis complete.**
- S6.1 (`oc_fusion` core) and S6.2 (hub integration) are committed locally on `YL626-S6-fusion`, over the local-only base `local/s6-base`, and not pushed. They will be replayed onto main once PRs #50, #52 and #32 are approved and merged. PR #32 is in the base for development only and still has unresolved review findings.
- Verified on the host with SYNTHETIC/SIMULATED input only: sections 14-15 and `YL626/evidence/s6-1-fusion/`, `YL626/evidence/s6-2-hub/`.
- Not done:
  - any LIVE run;
  - Pi timing under load;
  - placement geometry and distance thresholds ([MEASURE]);
  - a verified controller timing profile (#35);
  - production fusion outside the test-only trigger;
  - the UI (#37);
  - accuracy evaluation (#41).
- Fusion is disabled for LIVE input until a verified profile exists.

## 17. S7.1: controller registry and diagnostic decision (host-tested, SYNTHETIC fixtures)

**Scope** (issue #35, slice 1 of 2). `include/oc_ctrl.h` / `src/oc_ctrl.c` hold a compiled-in controller registry with checks, exact lookup and a profile digest. `include/oc_diag.h` / `src/oc_diag.c` hold the decision for one capture or one manual entry, with #51 guidance. Both are pure and deterministic. Not done here: storage (the S7.2 schema awaits Kacper's review of emitter values, record kind and payload), hub wiring, UI, and per-attempt raw-sample persistence (deferred; M3 capture mode and `light_probe` remain the raw-evidence tools for #11/#41).

**Two separate verifications.** Each definition carries `doc_status` (SYNTHETIC / PROPOSED / DOCUMENTED) and `timing_status` (NONE / SYNTHETIC / PROVISIONAL / VALIDATED, with an evidence reference for the last two). A documented code table alone never enables automatic diagnosis. Timing NONE means an all-zero profile: the definition cannot be used to capture.

**Outcomes** (first match wins).
- CANCELLED.
- SENSOR_FAILURE: source lost or silent, or distance FAULT/UNAVAILABLE.
- RETRY: any other rejection.
- PROFILE_MISMATCH: the capture's (id, rev, profile digest) differs from the lookup definition, or the definition has no profile.
- UNKNOWN_PATTERN: no exact match.
- DIAGNOSED: requires all of fusion ACCEPTED, origin LIVE, doc DOCUMENTED, timing VALIDATED, the caller's `calibration_validated`, and an exact match.
- TEST_MATCH: exact match with a synthetic definition or non-LIVE input.
- UNVALIDATED_MATCH: exact LIVE match with a real definition that is not yet fully validated.

Unknown, cancelled, failed and rejected captures keep their outcome whatever their provenance. `oc_diag_is_diagnosis` is true only for DIAGNOSED.

**Manual entry.** Method MANUAL, origin NONE, no fusion data. MANUAL_DOCUMENTED returns the documented entry, and only for a DOCUMENTED table. MANUAL_UNKNOWN covers a code not in the table. MANUAL_UNVERIFIED covers PROPOSED or SYNTHETIC tables, and offers no text as documented.

**Categories and revisions.** Entries are SPECIFIC or CATEGORY. A visible code that covers several sub-codes is stored as its documented category only. Revisions are immutable, and a result resolves its code only against its own (id, table_rev) via `oc_diag_code`.

**Guidance (#51).** SENSOR_FAILURE, HOLD_STEADY (position or drift), OPTICAL_UNRELIABLE (optical or arming rejection with a *fresh* snapshot flagged low contrast, low SNR or saturated), RETRY, RETRY_OR_MANUAL (unknown pattern), or NONE. A capture that never started has no optical snapshot (`quality_age_ns = UINT64_MAX`), so a zeroed snapshot is never read as fresh. No guidance mentions ambient light.

**Registry contents.**
- *Dynamic Controls SHARK*, rev 1: PROPOSED, timing NONE, codes 1-11 as categories. The mappings and pages were confirmed by independent visual review, and repetition is documented. The cross-check corrected the code 10 wording ("Unspecified controller fault"), the codes 5-6 citation and the model/LED metadata. Details and the remaining unknowns are in `docs/controllers/shark.md`; no timing is documented.
- *SYNTHETIC TEST*, rev 1: the S5/S6 test profile and the pattern [2,3].

No entry is both DOCUMENTED and timing-VALIDATED, which a test pins. The hub still uses its own copy of the test profile; switching it to the registry is S7.2.

**Tests** (`make test-diag`; `tests/test_ctrl.c` 8 groups, `tests/test_diag.c` 10 groups, fixtures only):
- registry invariants;
- the SHARK transcription;
- the synthetic entry;
- exact-revision find;
- every `oc_ctrl_check` rejection;
- lookup by pattern and identifier;
- profile digest against a golden value computed independently;
- the full outcome matrix, including each requirement removed from DIAGNOSED;
- the rejection-to-guidance table with the freshness boundary;
- profile binding;
- identity preservation;
- invalid inputs leaving the output untouched;
- manual entry;
- revision identity;
- determinism.

Five spot-check mutants were all killed (`YL626/evidence/s7-1-lookup/mutants-spotcheck.txt`).

**Status.** Generic functionality host-tested with SYNTHETIC fixtures. No controller is supported, the product registry cannot diagnose automatically, and nothing is hardware-verified.

## 18. S7.2: diagnostic results in the hub, storage and history (host-tested, SIMULATED)

**Scope** (issue #35, slice 2 of 2). New:
- `oc_dsess`: the in-hub lifecycle;
- `oc_diag_fmt`: the result payload codec;
- `oc_diag_store`: append and bounded history over the hub's own `oc_store`;
- hub wiring, plus options `--store-dir` and `--fusion-test-attempts`.

No new process, IPC message or storage feature; `oc_store` is unchanged. No UI (S9) and no S8.

**One definition per capture.** `oc_dsess` owns the `oc_fusion` and builds it from the selected definition's profile. Each attempt records (id, table_rev, profile digest) at begin, and `oc_diag_from_fusion` re-checks them. The hub's duplicated S6.2 profile is gone: `--fusion-test-begin-ms` uses the registry's SYNTHETIC TEST definition, and a start-up check verifies that the SIMULATED generator sits inside its bands with a 60 ms margin.

Sessions `oc_dsess_init` allows:
- only definitions with a capture profile;
- SYNTHETIC definitions only with SIMULATED input;
- LIVE input only with DOCUMENTED + timing-VALIDATED + validated calibration.

No registry entry qualifies, so **LIVE automatic diagnosis stays disabled**. The hub passes `calibration_validated = false` because every device threshold is still [MEASURE].

**Lifecycle.** `begin` (repeatable after each result), `cancel`, `poll` (exactly one result per terminal attempt) and `manual` (method MANUAL, origin NONE, no fusion data; manual entry is not an attempt). The hub's test trigger runs `--fusion-test-attempts` attempts, `--fusion-test-begin-ms` apart.

**Records [REVIEW: Kacper, provisional].** One `OC_REC_RESULT` record in the evidence stream, appended with `OC_STORE_FORCE_SYNC`, with a 192-byte little-endian payload, v1 (layout in `include/oc_diag_fmt.h`). Provenance:
- AUTO: kind DERIVED, origin = the capture's, emitter 3 (`OC_EMIT_HUB_DIAG`);
- MANUAL: kind SYSTEM, origin NONE, emitter 4 (`OC_EMIT_MANUAL_ENTRY`);
- both: session and hub instance.

Decode checks every enum, reserved byte, pattern/flag consistency and method/outcome family, and cross-checks the payload against the provenance, so a SIMULATED result never reads as LIVE and a manual entry never reads as a sensor result. Results store (id, table_rev, code_index, pattern), never text. `oc_diag_code` now also requires the stored pattern to equal the entry's pattern, so a stored result never resolves against another revision or a mismatched entry.

**Hub.**
- `--store-dir` opens the hub's own store, with the same configuration as capture mode (evidence 16 × 4 MiB, trace 16 × 2 MiB, batching 32 / 500 ms). It is mutually exclusive with `--capture-dir`, so there is exactly one opener.
- Start-up reports `STORE_RECOVER` and up to 8 `DIAGHIST_ENTRY` lines, newest first, each resolved against its own revision.
- `oc_store_tick` runs at least every 100 ms.
- Each result prints a CRITICAL `DIAGRESULT` line (outcome, `diagnosis=YES|NO`, label, definition identity, digest, pattern, code, `saved`, `store_seq`, `store_err`).
- A failed or failing store never hides a result: it is printed with `saved=0`, a one-time `STORE_FAIL` line and control event are emitted, and nothing is retried.
- The hub-owned store contributes the existing STORE_OK / STORE_FAILED heartbeat bits and degraded state. Without `--store-dir` nothing changes.
- `STORE_CLOSE` reports the close result and saved/unsaved counts.

**Tests.**
- `test_diag_fmt` (5 groups): round trip, golden bytes, provenance, every encode/decode rejection.
- `test_diag_store` (6 groups, real `oc_store` in a temp dir): durable append, newest-first bounded history, foreign/invalid/trace records ignored, revision safety, a crash with a torn tail never yields a fabricated result, and a real `EFBIG` reported as a failure.
- `test_dsess` (4 groups): session rules, lifecycle with cancel, arming timeout and repeat; an in-process SIMULATED accepted capture (TEST_MATCH) followed by an UNKNOWN second attempt; manual entry.
- `test_role_args`: the new options.
- Multiprocess F5: two attempts persisted, then history read back by a new hub.
- Multiprocess F6: a real `EFBIG` leaves the result reported with `saved=0`, and sensing continues.

**Limitations.** SIMULATED only. History scans the whole evidence stream, which is bounded by its cap. There is no offline history reader, because `oc_store` has no opener lock. There is no production trigger yet: it is an in-hub call for the S9 UI. Wall time is not stored (monotonic only; DESIGN treats wall time as untrusted). Per-attempt raw-sample persistence is deferred; M3 capture mode and `light_probe` remain the raw-evidence tools for #11 and #41.

## 19. Resume point (2026-12-02): branches, status and outstanding work

**Software development is paused.** S8 (PiTFT display and buttons, #36) is deliberately paused until the physical display and buttons are installed and verified on the Pi. The next session starts with hardware:
- installation and pinout verification;
- PiTFT operation;
- GPIO buttons;
- coexistence of the PiTFT on SPI with the ADS1115 and VL6180X on I2C.

No further software before that. *(Superseded 2026-12-02 by team decision: hardware-independent software continues; see section 20.)*

**Branches and commits.**

| Branch | Tip | Where | Content |
|---|---|---|---|
| `main` | `16afc6b` | origin | merged work up to M3 |
| `YL626-S4-supervisor` | `48a89ae` | origin, PR #50 (open, no review) | S4 supervisor |
| `YL626-S5-optical` | `6e9a19e` | origin, PR #52 (open, no review) | S5 optical |
| `kacperm37-vl6180x-full` | `c9bf978` | origin, PR #32 (open, CHANGES_REQUESTED) | Kacper's VL6180X reader and `oc_position`; never modify |
| `local/s6-base` | `1072a5c` | **local only, never pushed** | main `16afc6b` + merge S4 `48a89ae` (`f83e877`) + merge S5 `6e9a19e` (`d0fb8ea`) + merge #32 `c9bf978` (`1072a5c`); #32's notes section 9d renamed 9n here |
| `YL626-S6-fusion` | `48956d6` | origin (development snapshot) | `0a43d3d` S6.1, `56a2317` transcript evidence, `48956d6` S6.2 |
| `YL626-S7-lookup` | see `git log` (S7.2 `a35ba05`, then docs/transcript commits) | origin (development snapshot) | `9efe86d` S7.1, `a35ba05` S7.2 |

The remote S6/S7 branches are snapshots, **not approval** of their dependencies: their history contains the unapproved PR #32 and the unmerged S4/S5. Open no S6/S7 PR from them. Once #32, #50 and #52 are approved and merged:
1. Replay only the S6 commits onto main, then only the S7 commits: `git rebase --onto origin/main local/s6-base YL626-S6-fusion`, then the S7 commits onto the result.
2. Confirm each diff contains only that slice.
3. Run the full integrated regression (below).
4. Open the S6 and then the S7 PR.

If Kacper pushes #32 corrections first, inspect them, report any shared-API impact (`oc_position`, `oc_sample`), rebuild `local/s6-base`, replay, and rerun the targeted checks.

**Status by slice.**
- **S4, S5:** implemented and in PRs #50 and #52 awaiting review.
- **S6 (#34):** host-side SIMULATED integration complete (sections 14-16); not hardware-verified, not LIVE-diagnosis complete.
- **S7 (#35):** host-side SIMULATED integration complete (sections 17-18): registry, decision, result codec, storage, history, lifecycle.
- **LIVE automatic diagnosis remains DISABLED.** `oc_dsess` refuses LIVE unless the definition is DOCUMENTED, its timing is VALIDATED and device calibration is validated, and nothing qualifies. Manual lookup (`oc_diag_manual`) is independent of any capture session.

**Approvals outstanding (Kacper).**
- **Shared interfaces:** `oc_sample` status 7 IO_ERR; `oc_position` API and defaults; the hub's use of `oc_position`.
- **Storage format, provisional:** emitter values 3 (`OC_EMIT_HUB_DIAG`) and 4 (`OC_EMIT_MANUAL_ENTRY`); manual entry as kind SYSTEM with origin NONE; the 192-byte v1 `OC_REC_RESULT` payload (`include/oc_diag_fmt.h`).
- **No oc_store changes:** no opener lock and no redesign without coordination.
- **SHARK:** DOCUMENTED status for the transcription.

**Controller: Dynamic Controls SHARK** (`docs/controllers/shark.md`).
- **Registry:** `OC_CTRL_ID_SHARK`, table rev 1, PROPOSED, timing NONE.
- **Scope:** power modules DK-PMA/PMB/PMC; candidate remotes DK-REMD01/11/21/31 and their B variants. The target is the red wrench-shaped fault indicator.
- **Protocol:** one group of N short flashes, then a pause, repeating (GBK80262 Issue 7, s6.4 p.75).
- **Codes**, all eleven verified by independent visual review of the Quick Start Guide Issue 1:

  | Pattern | Category | Page |
  |---|---|---|
  | [1] | User | p.22 |
  | [2] | Battery | p.22 |
  | [3] | Motor 1 | p.23 |
  | [4] | Motor 2 | p.23 |
  | [5] | Park brake 1 | p.24 |
  | [6] | Park brake 2 | p.24 |
  | [7] | Remote | p.26 |
  | [8] | Power module | p.26 |
  | [9] | Communication | pp.26-27 |
  | [10] | Unspecified controller fault | p.27 (printed "Internal fault"; GBK80262 prints "Unknown Fault") |
  | [11] | Wrong remote | p.27 |

- **Code 7** can also be a start-up safety check.
- **Categories only:** sub-codes need manufacturer tools, and no repair advice is stored.
- **Outstanding before any SHARK automatic diagnosis:**
  - flash on-time, inter-flash gap, inter-cycle pause and their tolerances;
  - a group-gap band (required by `oc_flash_cfg_check`);
  - hardware/firmware applicability;
  - optical isolation of the indicator (#38);
  - Pi sampling accuracy (#11, #41);
  - device position and optical calibration (#12, #38);
  - team DOCUMENTED approval;
  - then a timing evidence reference (PROVISIONAL, then VALIDATED).

  Never fabricate any of these. Other controller families are future expansion only.

**Hardware measurements outstanding [MEASURE].**
- ADS1115/ALS-PT19 rate, gain, polarity, saturation and noise (#11).
- VL6180X distances, placement thresholds and the 150 ms period (#12, PR #32).
- Shared-I2C coexistence (#13).
- Shroud geometry (#38).
- Every fusion threshold: `max_arrival_age` 300 ms, `dist_max_gap` 400 ms, `optic_max_silence` 200 ms, drift 8 mm, guidance freshness 1 s.
- Loaded-CPU timing on the Pi.

**Known limitations kept open.**
- DP-1/DP-2 (section 10): queued datagrams are lost at a reader's exit. They are not fixed. Fusion's correctness argument relies on per-source order plus SOURCE_DOWN (section 14).
- History readback scans the whole evidence stream (bounded by its 64 MiB cap) and is not yet measured on the Pi. There is no offline reader, because `oc_store` has no opener lock.
- Wall time is not stored.
- Per-attempt raw-sample persistence is deferred; M3 capture mode and `light_probe` remain the raw-evidence tools for #11 and #41.
- The F6 hub has no Valgrind verdict: its file-size limit truncates Valgrind's log. That path is covered by ASan.

**Verification still required before integration PRs.** A full integrated regression on the merged base:
- `make test`, `make asan`, `make memcheck`, including the S4 supervisor suites and `test_supervisor`, which were deliberately not run during S6/S7;
- the multiprocess suites `test-fusion-mp`, `test-m3a`, `test-multiproc`, `test-live`, `test-ctl-child`;
- a fresh-context review.

**Remaining project work.**
- S8 (#36), PiTFT and buttons: **paused until hardware is installed**.
- S9 (#37): UI, manual entry via `oc_diag_manual`, history via `oc_diag_history`, the production start/cancel trigger as an in-hub `oc_dsess` call.
- #51: lighting/quality guidance in the UI, from `FUSSTAT`/`oc_diag` guidance.
- #39-#41: evaluations.
- #42: integration, fault injection and freeze.
- #43: the 48 h soak.
- #44-#49: EVALUATION, as-built docs, prompt logs, reflections, submission and demo.

**Transcripts.** Completed sessions are committed as separate evidence commits after `cmp` and a credential scan; the active session is refreshed but not committed until it ends (memory: slice-workflow-conventions). The current session `01f71c22-aff4-46fe-b833-7e66baebc087` was committed as a snapshot at the S7 stop point. Later turns of that session exist only in `~/.claude/projects/` until copied again.

**Draft PRs (opened 2026-12-02).** Both request review from kacperm37. Neither closes an issue: the hardware acceptance criteria are outstanding.

| PR | Branches | URL | Notes |
|---|---|---|---|
| #53 S6 | `YL626-S6-fusion` → `main` | https://github.com/YL626/OpenChair/pull/53 | The diff against main includes the unmerged #32, #50 and #52. S6-only changes: `git diff 1072a5c..YL626-S6-fusion`. |
| #54 S7 | `YL626-S7-lookup` → `YL626-S6-fusion` (stacked) | https://github.com/YL626/OpenChair/pull/54 | The diff shows only the S7 commits. Needs Kacper's approval of the storage format and of SHARK's DOCUMENTED status. |

Both depend on #32, #50 and #52 being approved and merged, a clean replay onto main and the full integrated regression. Do not merge, rebase or force-push them without explicit approval.

**Workflow from 2026-12-02 (approved).** Stacked development branches and draft PRs are allowed. A later stage may build on earlier unmerged work when its dependencies require it. Commit, push and open a draft PR at each meaningful subsystem boundary instead of waiting for all upstream reviews. Keep each PR focused and disclose its dependencies (base commit, upstream PRs). One PR may cover several related issues, but each issue stays open until its acceptance criteria are met.

## 20. S8: display model, debounced input and list navigation (host-only)

**Scope** (issue #36, host-side part only; one slice). New, all in `src/ui/` and linked into the library:
- `oc_disp` (`include/oc_disp.h`): a bounded character-cell screen model with a backend vtable, plus a host text backend;
- `oc_input` (`include/oc_input.h`): debounced logical button events from caller-timestamped raw levels;
- `oc_ui_list` (`include/oc_ui_list.h`): cursor, wraparound, scrolling and rendering for one list.

Not touched: the hub, `oc_dsess`, `oc_diag*`, `oc_store`, the supervisor, IPC. Nothing calls the new modules in production yet; S9 wires them into the hub loop. There is no GPIO code, no framebuffer/DRM backend, no font and no menu.

**Base.** Branch `YL626-S8-ui` from `YL626-S7-lookup` `7dfae97` (S7, draft PR #54), which stacks on `YL626-S6-fusion` `48956d6` (#53) and the local-only `local/s6-base` `1072a5c` (#50 `48a89ae`, #52 `6e9a19e`, #32 `c9bf978`). All PR heads were unchanged since section 19 when S8 started.

**Approved decisions (2026-12-02).**
1. Hardware-independent software continues before hardware installation (section 19's pause is superseded).
2. Four logical actions UP / DOWN / ENTER and an optional BACK. Three-button operation is a supported mode: every list can append a selectable `< Back` item. **[REVIEW: Kacper]** for the optional fourth button (DESIGN.md).
3. Character-cell display model. Default 20 x 10 cells (16 x 24 px) is **PROVISIONAL**; the grid is configurable up to 40 x 15 at init.
4. No auto-repeat; an event fires on the settled press.
5. One slice.

**Display (`oc_disp`).**
- Fixed arrays, no allocation; size set at init within `OC_DISP_MAX_COLS`/`ROWS`.
- Change-driven: a write sets a row's dirty bit only when a cell (character or attribute) changes; `oc_disp_flush` calls the backend with the dirty-row mask only, and not at all when clean. Init marks every row dirty (physical contents unknown).
- Printable ASCII only; any other byte shows as `?`. Writes clip; `oc_disp_wrap` word-wraps a region, splits oversized words, clears unused region rows and marks overflow with `>` in the region's last cell.
- Selection and status never rely on colour: inverse plus a `>` marker; status text carries tags.
- Failure: the first backend error (or a positive return) latches `failed`/`last_err`; the backend is never called again and flush keeps returning the error, so S9 reports `UI_FAIL` once and runs headless (DESIGN.md failure table). Recovery is a new init.
- `oc_disp_text_flush` (ctx = `FILE *`) is the host text backend for tests, demos and the CLI. It uses stdio, which may block, so **it must never run in the hub's latency-sensitive loop**.

**Input (`oc_input`).**
- Each button starts UNKNOWN. A level counts after it is stable for `debounce_ns` (default 30 ms **[MEASURE]**); every change before that restarts the timer. Settling is lazy, at the next `level`/`tick` call, so the hub must tick each loop pass.
- One event per settled released->pressed transition. Holding produces nothing more; a new event needs a settled release first.
- A button whose first settled level is pressed (held at init or across a hub restart) never produces an event (`held_at_start`).
- A timestamp earlier than the last accepted one is rejected (`-ERANGE`, counted) and changes nothing.
- 8-entry FIFO; on overflow the newest event is dropped and counted.
- `oc_input_fault` latches failure and discards queued events, so an ENTER queued before a fault is never delivered after it. Recovery is a new init (buttons UNKNOWN again).
- UP, DOWN and ENTER are required in the mask; BACK is optional; a level for an absent button returns `-ENODEV`.

**List (`oc_ui_list`).** Item count plus a label callback; nothing hardcoded. UP/DOWN wrap; ENTER selects (or returns BACK on the `< Back` item); BACK returns BACK anywhere. The window follows the cursor; `^`/`v` in the last column mark entries above/below. `test_registry_list` builds the list from the shipped SHARK definition's `n_codes` and code table.

**Build.** `LIB_SRC` now includes `src/ui/*.c`; objects share the flat build trees, so the Makefile stops with an error on a duplicate object name. New `test-ui` / `asan-ui` / `memcheck-ui`, also listed under `test` / `asan` / `memcheck` like the other module targets.

**Tests** (host-only; levels SIMULATED).
- `test_disp` (7 groups): init bounds and configurable sizes, clipping and sanitising, full-width lines, wrap and overflow, change-driven flush masks, failure latch (including a positive backend return and re-init), the text backend's exact output and a stdio failure.
- `test_input` (10 groups): config, clean press, press and release chatter, a 10 s hold, held at start (two forms), time regressions, overflow with a dropped ENTER that is never delivered late, fault discarding a queued ENTER, three-button mask with interleaved presses, determinism over a 2000-step pseudo-random script.
- `test_ui_list` (5 groups): init, four-button wrap and BACK, three-button Back item, scrolling render, a registry-generated list.

**Verification on the final code** (`YL626/evidence/s8-ui/`): fail-first against `-ENOSYS` stubs (all three fail); `make all` under `-Wall -Wextra -Werror -pedantic`; `test-ui`, `asan-ui`, `memcheck-ui`; `test-diag` as a library regression. Four targeted hand mutants (held-at-start fires, fault keeps the queue, no display latch, no time-regression check) were each killed and the sources restored; no campaign. **Not run, by agreement:** `make test` / `make asan` / `make memcheck` (they include the supervisor suites), multiprocess suites (the hub is unchanged), a fresh-context review.

**Carried to S9.**
- **History blocking.** `oc_diag_history` is a synchronous scan of the whole evidence stream (up to 64 MiB) inside the hub. A "Loading" screen does not stop it blocking sensing, IPC, capture deadlines and heartbeats. Before S9 exposes history: measure the scan on the Pi under a full stream, and if it is not well below the heartbeat budget, bound it (e.g. keep the newest results in memory from start-up readback plus each append, or scan incrementally across loop passes). Do not add a second store opener.
- **Controller status.** Manual lookup labels follow `doc_status`: a PROPOSED table is shown as such (`OC_DIAG_MANUAL_UNVERIFIED`), and only DOCUMENTED entries may be offered as documented categories. Results are categories, never root causes; manual provenance is preserved by `oc_diag_manual`/`oc_diag_append`.
- Hub wiring: `ui_service(now)` per loop pass (drain input, at most one transition, one dirty-row flush); the hardware display backend's write cost must be measured before it runs in the loop.

**Deferred until hardware.** PiTFT revision and switch GPIOs, polarity, pull-ups and real bounce (the 30 ms default), overlay and driver configuration, the framebuffer backend and font/cell size, GPIO input backend, SPI/I2C coexistence, render timing on the Pi. None of S8 is hardware-verified.

**Draft PR (opened 2026-12-02).** #55 https://github.com/YL626/OpenChair/pull/55, `YL626-S8-ui` -> `YL626-S7-lookup` (stacked on #54), implementation commit `d344866`, reviewer kacperm37. References #36 without a closing keyword (hardware criteria open). Review points: the optional fourth BACK, the provisional 20 x 10 grid, the 30 ms debounce [MEASURE].

**Learning notes.**
- Two independent features (start-up held buttons and fault handling) both reduce to one rule: an event needs evidence of a fresh press, so the debouncer starts UNKNOWN and a fault drops the queue rather than draining it.
- A rejected timestamp caught a bug in the test script itself (arming at t = 0 after ticking to 30 ms): the strict rule was right and the script was fixed, not the rule.
- Enumerator names are global in C: `OC_LVL_*` already existed in `oc_pulse.h`, hence `OC_BTN_LVL_*`.

## 21. S9.1: the diagnostic UI state machine `oc_app` (host-only)

**Scope** (issue #37, slice 1 of 2; the user-facing part of #51). New: `include/oc_app.h`, `src/ui/oc_app.c` (screens, transitions, commands, results, history ring) and `src/ui/oc_app_text.c` (wording). Not touched: the hub, `oc_dsess`, `oc_diag*`, `oc_store`, the supervisor, IPC, the S8 modules. Nothing calls `oc_app` in production yet; S9.2 wires it into the hub.

**Base.** `YL626-S9-app` from `YL626-S8-ui` `864c4a1` (S8 draft PR #55, which stacks on #54 / #53 and the local merge of #50, #52, #32).

**Design.** `oc_app` draws into an `oc_disp` and drains an `oc_input` it does not own, and does no other I/O. The hub (S9.2) executes its commands, reports acknowledgements and results, and passes a view snapshot and the time into each step.
- **Commands**, one in flight: `SELECT_CTRL` (ack rc = `oc_dsess_init`'s, so the controller/input rules stay in `oc_dsess`), `BEGIN` (ack carries session and attempt), `CANCEL` (`-EALREADY` accepted), `MANUAL` (answered by a result with the command's seq, or a negative ack). Each has an ack timeout (5 s default); an abandoned `BEGIN` is followed by `CANCEL`, because it may have started. Acks with another seq are ignored and counted.
- **Capture lifecycle.** Start shows "Starting..." and the attempt counts as active only after a 0 ack. A failed `BEGIN` ack shows "Capture not started". ARMING / CAPTURING / CLOSING come from the view when its attempt matches. Cancel: BACK (four buttons) or ENTER on the only item, Cancel (three buttons); during STARTING a cancel waits for the ack and then cancels. An attempt is active only while the capture or cancelling screen is shown, except after an ack timeout, where it is abandoned.
- **Results.** Every result enters the 16-entry ring. It becomes current only if it matches what the UI waits for: AUTO by controller (id, rev), session and attempt of the acked BEGIN; MANUAL by the command's seq. Results from older attempts, another controller or another session are history only. Leaving the result screen, Retry, starting manual lookup and selecting a controller all clear the current result.
- **Input rules per step.** (1) If `oc_input` dropped anything since the last step, the whole batch is discarded ("Keys lost, retry"). (2) If the screen changed since its last flush (e.g. a result arrived), the batch is discarded: those presses were made against a screen the user no longer sees. (3) Once an event changes the screen, the rest of the batch is discarded, so a queued ENTER never confirms on an unseen screen. Status text inside a screen is not a screen change, so Cancel stays valid through STARTING, ARMING, CAPTURING and CLOSING. Result screens default to Done, never Retry.
- **UI failure.** If the display flush or the input fails, `oc_app` first cancels: a queued BEGIN is dropped, an active attempt gets `CANCEL`, an in-flight BEGIN is cancelled when acked. Then it goes headless (no drawing, no input; commands, acks and results continue). An input failure with a working display shows "Buttons failed. UI stopped. Sensing continues." once.
- **History.** Durable entries show `#seq`; unsaved ones show "unsaved", carry no store seq (any value passed is dropped) and say "Not saved; lost at restart". The ring is filled once from the start-up readback (`oc_app_history_load`) and then by each result; `oc_app` never scans the store.
- **Controller status.** Non-DOCUMENTED tables list codes as "Code N" with no meaning; manual results come from `oc_diag_manual` (`MANUAL_UNVERIFIED` for SHARK today) and the screen says "Table not approved: no meaning shown". DOCUMENTED meanings appear with "Category only" / "Documented fault", "(not a root cause)" and the citation. SYNTHETIC definitions are listed only with SIMULATED input, tagged `[TEST]`. Every screen title carries the input origin (`[LIVE]`, `[SIM]`, `[REPLAY]`); results carry their own origin or MAN.
- **Guidance (#51)** maps the view's `not_ready`, position state and optic flags to one line, sensors first, then position, then optics. Optical problems say "Reposition or shield the LED"; out of range says "Reposition the reader"; nothing says "closer" or names ambient light (checked over every flag combination).
- **Layout.** Title row with the origin tag, body (word-wrapped), action list, footer (notice or saved state). Works from 16 x 6 to 40 x 15; the 20 x 10 default stays PROVISIONAL.

**Tests** (`tests/test_app.c`, 17 groups; a fake hub over the real `oc_dsess` and `oc_diag_manual`, real `oc_input`, memory display; the DOCUMENTED table is a test fixture): init rules; navigation in three- and four-button modes; controller filtering for SIM / LIVE / REPLAYED; SHARK unavailable from `oc_dsess`'s own `-EPERM` and PROPOSED manual lookup without meaning; DOCUMENTED manual lookup, unsaved, in history without a seq; cancel and retry (four buttons) and cancel (three buttons) over real attempts, including an arming-timeout RETRY; BEGIN failure and not-active-before-ack; ack timeout and a late ack; stale results (attempt, controller, session, unrequested manual); queued ENTERs across transitions and across a result arrival; overflow discarding; display and input failure during a capture, during an in-flight BEGIN and with no capture; ring bound and saved/unsaved ordering; guidance wording; three grid sizes.

**Verification on the final code** (`YL626/evidence/s9-1-app/`): fail-first against `-ENOSYS` stubs (exit 139); `make all` (`-Wall -Wextra -Werror -pedantic`); `test-ui`, `asan-ui`, `memcheck-ui` (S8 tests plus `test_app`); `test-diag`. The first ASan/UBSan run found a real defect, `memcpy` from NULL with length 0 in `act_list` (kept as `asan-ui-first-run-ubsan-null-memcpy.*`); fixed with a guard, then every check above was rerun. Six targeted hand mutants (no transition discard, no stale discard, no cancel on UI failure, AUTO current ignoring the attempt, overflow not discarded, unsaved keeping a store seq) were run before that one-line fix; the last survived at first because the fake hub always passed seq 0 for unsaved results, so the test now passes a bogus seq and the mutant is caught. **Not run, by agreement:** `make test` / `asan` / `memcheck`, supervisor and multiprocess suites (the hub is unchanged), a campaign, a fresh-context review.

**Carried to S9.2.**
- Hub wiring: `ui_service(now)` per loop pass; `oc_dsess` init per `SELECT_CTRL` (replacing the fusion-test trigger only when `--ui` is used, which excludes `--fusion-test-*`); `diag_report`'s results passed to `oc_app_result` with saved/unsaved; view from `oc_hub_source_status`, the validity window and `oc_fusion_status`.
- `--ui cli`: nonblocking stdin keys; `SCREEN` lines through the nonblocking runlog. A dropped or partial write must only lose screen output (counted), never block or disturb sensing.
- Measure: the start-up `oc_diag_history` scan over a full evidence stream (against the 10 s ready timeout), forced-sync append latency per result, and `ui_service` duration; report them as host numbers until measured on the Pi.
- Supervisor forwarding of `--ui` / `--store-dir` is deferred to #42, but supervised operation of the final UI and result store is mandatory before feature freeze. Until then the device is **not** integrated.

**Learning notes.**
- Making the UI a pure state machine with commands and acknowledgements made "not active until confirmed" and "cancel after an unconfirmed start" simple states, and let one test drive the real `oc_dsess` through a ten-line fake hub.
- Discarding presses is the safe answer to every kind of uncertainty (overflow, stale screen, transition); the cost is an occasional repeated press, never a wrong action.
- A surviving mutant exposed a test that could not tell "the app dropped the seq" from "the hub never sent one".
- UBSan caught `memcpy(dst, NULL, 0)`, which is undefined even with length 0.

## 22. S9.2: the UI in the hub (`--ui cli|cli3`, host-tested, SIMULATED)

**Scope** (issue #37, slice 2 of 2; the user-facing part of #51). New: `include/oc_hub_ui.h`, `src/oc_hub_ui.c` (UI adapter in the hub process), `tests/test_hub_ui.c`, `tests/test_multiproc_ui.c`, `tests/bench_hist.c`. Changed: `src/oc_role_hub.c` (command callbacks, view, loop wiring, result timing, start-up history cache), `src/oc_role.c` / `include/oc_role.h` (`--ui`), `src/ui/oc_input.c` (`oc_input_inject`), `src/ui/oc_app.c` (CANCEL carries its attempt; headless cancel retry), `tests/mp_harness.h` (child stdin/stderr routing, UI line capture), `tests/test_role_args.c`, `tests/test_input.c`, `tests/test_app.c`. Not changed: `oc_dsess`, `oc_fusion`, `oc_diag*`, `oc_store`, the supervisor, IPC. Base: `YL626-S9-app` at `e6694ab` (S9.1).

**Design.**
- `oc_hub_ui` owns `oc_disp`, `oc_input` and `oc_app` and executes the app's commands through five hub callbacks; the hub keeps its one `oc_dsess`, its `diag_report` (persistence + `DIAGRESULT`) and its loop. No algorithm or lifecycle state is duplicated.
- **SELECT_CTRL** → `ui_bind`: refuses with `-EBUSY` while an attempt is ARMING / CAPTURING / CLOSING; otherwise `oc_dsess_init` decides (SHARK → `-EPERM`; LIVE → refused for everything; SYNTHETIC only with SIMULATED), plus the existing SIMULATED-generator check. On success the fresh `oc_fusion` is told which sources are already up (a `SOURCE_UP` built from `oc_hub_source_status`: instance and generation); on failure the old binding is dropped (`fus_on = false`). Logged as `EVENT ev=UI_BIND`.
- **BEGIN** → `oc_dsess_begin`, acked with (session, attempt). **CANCEL** carries the attempt it targets; the adapter refuses a nonzero attempt that is not the current one with `-ESTALE`, so a late cancel never touches a newer attempt. **MANUAL** → `oc_diag_manual` → `diag_report` once → `oc_app_result` with the command's seq. **AUTO** results: `fusion_service` polls `oc_dsess` (as before), reports once, then passes the result to the UI. Each result is persisted and listed exactly once.
- **History**: the single start-up `oc_diag_history` scan now reads up to 16 (with `--ui`) into the UI's ring; `DIAGHIST` gains `cached=` and `scan_us=` (still at most 8 `DIAGHIST_ENTRY` lines). Nothing scans the store afterwards.
- **CLI**: keys `u/k d/j b/h e/l` on stdin (whitespace ignored, others counted); `cli3` has no BACK key. Keys are injected as discrete events (`oc_input_inject`: same queue, overflow and fault rules; CLI keys have no bounce). At most 64 bytes are read per pass. EOF or a read error is an input failure: the capture is cancelled, the UI goes headless, stdin leaves the poll set (no busy loop).
- **Screen output on its own descriptor (stderr)**, through a private nonblocking `oc_runlog` (O_NONBLOCK set and verified at init). A full pipe drops the line (counted) and the whole screen is resent at most every 250 ms; EPIPE / EBADF is a display failure (capture cancelled, headless). The first version wrote SCREEN lines to stdout; the fresh-context review showed that a stalled or vanished display consumer could then make a CRITICAL report line time out or fail and stop the hub. Moving the display to its own descriptor removes that coupling (scenario U6). Both descriptors' flags are restored at exit (before stdout's, in case they share a description); a SIGKILLed hub leaves them nonblocking, as `oc_runlog` already does for stdout.
- **Loop**: the UI descriptor is the last poll entry (-1 when absent, after EOF or headless); the UI asks for a pass every 250 ms while active (live status, resync, ack timeouts). Order per pass: dispatch → `fusion_service` (results) → `store_service` → `ui_service` (keys, commands, step, commands queued by the step).
- **Option rules**: `--ui` is hub-only, excludes `--fusion-test-begin-ms` and `--capture-dir` (one owner of the session / one store), and is refused under `--supervised` (forwarding: #42). `--ui` with `--input live` is allowed: `oc_dsess` still refuses every automatic capture.
- **Review fix (finding 2)**: while headless with an attempt still active and no CANCEL queued, `oc_app_step` queues one; not reachable today (defensive).

**Measurements (HOST ONLY, WSL2; nothing here predicts the Raspberry Pi).** The openchair binary is built `-O0 -g`; `bench_hist` uses the same flags.

| What | Where | Result |
|---|---|---|
| Start-up history scan, cap 16, nearly full evidence stream (290 000 RESULT records; the stream refuses appends at ~294 000) | `bench_hist`, tmpfs `/tmp` | median 542 ms (540-544, 5 runs) |
| same | `bench_hist`, ext4 (`build/`) | median 610 ms (604-621) |
| Store reopen (recovery) of that stream | tmpfs / ext4 | 454 ms / 548 ms |
| Forced-sync `oc_diag_append` | tmpfs (fsync is free) / ext4 | ~2 us / median 1057 us (990-1226) |
| same, inside the hub | e2e U1-U3 (`append_us`, tmpfs) | 5-13 us |
| `ui_service` per pass | e2e U1 (`UISTAT`) | mean 5 us, max 370 us; 1876 of 1877 passes < 100 us |
| Screen flushes / frames | U1 | 39 / 39, 117 lines, 0 dropped |
| Full display pipe | U6 | 20 flushes all dropped, 9 resyncs, 0 effect on stdout reports |
| Input drops / overflow-discarded batches | all scenarios | 0 / 0 (overflow is covered by unit tests) |

The scan runs before the loop and before `READY`; under the supervisor it will count against the 10 s ready timeout. On the Pi's SD card it must be measured [MEASURE] before freeze; if too slow, bound it (e.g. scan only the newest segments). The forced-sync append runs inside the loop pass at human rate (one per result); its SD-card latency is [MEASURE] and is not bounded.

**Tests and verification on the final code** (`YL626/evidence/s9-2-hub/`):
- Fail-first: `test_hub_ui` against `-ENOSYS` stubs (229 failures).
- Units: `test_hub_ui` (8 groups, real pipes, real `oc_dsess`: init checks and flag restore, keys and three-button mode, output backpressure and resync, consumer gone during a capture, input EOF during a capture, cancellation identity, failed BEGIN, exactly-once results), `test_app` (+ stale CANCEL ack), `test_input` (+ inject), `test_role_args` (+ `--ui`).
- End-to-end `test_multiproc_ui` (7 scenarios): U1 SIM capture → saved → History; U2 SHARK unavailable → manual, no meaning (three buttons); U2L `--input live` hub; U3 real EFBIG → `[UNSAVED]`, sensing continues; U4 light reader killed → Status `[FAIL]` → recovered; U5 key EOF during capture → cancel, UI_FAIL; U6 display pipe full then closed during a capture → stdout unaffected, cancel, clean exit with every CRITICAL line.
- Regressions: `make all`; `test-ui` / `asan-ui` / `memcheck-ui`; `test-diag`, `test-roles`, `test-fusion`, `test-capture`; `test-ui-mp` / `asan-ui-mp` / `memcheck-ui-mp`; `test-fusion-mp` / `asan-fusion-mp`; `test-m3a`; `test-multiproc`; `test-live`; `test-ctl-child` (supervised hub over the control channel). Not run, by agreement: `make test` / `asan` / `memcheck` and the other supervisor suites, mutation campaigns.
- One fresh-context review of S9 (lifecycle, blocking, provenance, failure isolation): 1 MAJOR (SCREEN on the report channel; fixed as above, U6), 2 MINOR (headless cancel retry: fixed; forced sync in the loop: existing design, measured, Pi [MEASURE]), 1 NIT (flags after SIGKILL: documented). No lifecycle or provenance defect found.

**Limitations.**
- Host-only; SIMULATED and a reader-less LIVE hub only. No PiTFT, GPIO or hardware verification; the 20 x 10 grid is provisional.
- **Supervisor forwarding of `--ui` / `--store-dir` is deferred to #42 and is MANDATORY before final feature freeze. Until the supervised hub runs the UI and the result store, the device is not integrated.**
- `DIAGRESULT origin=?` is printed for manual results and for AUTO attempts cancelled before streams were bound (origin NONE); this is the S7 log format, unchanged here (the stored provenance and the UI labels are correct).
- The start-up history scan and the forced-sync append are measured only on the host.
- CLI mode puts the display on stderr, so the hub's own stderr diagnostics share it and are nonblocking while the UI runs.

**Learning notes.**
- The review caught what the tests could not: a display sharing the report channel inherits that channel's "undelivered critical line is fatal" rule. Separate failure domains need separate descriptors.
- The UI's stale-screen rule caught two of my own test scripts that sent keys before the screen they targeted was shown (once by waiting for text already on screen, once because `pump()` returns on any output). The product was right both times.
- `/tmp` here is tmpfs: a 2 us "fsync" measures nothing. Measurements must name their filesystem.
- A Python script that truncated a file before reading it showed why edits go through a fail-safe path; the file was restored from git and no work was lost.

## 23. Resume point (2026-12-02): application development complete host-side

**Phase change.** All nine application software stages (S1-S9) are implemented and host-tested. Work now moves from application feature development to **final integration, evaluation and submission preparation**. No new application features are planned. Hardware installation remains a priority, but its temporary unavailability does not block hardware-independent integration and evaluation preparation.

**Branches, commits and PRs** (reviewer kacperm37 everywhere; never merge, rebase or force-push without approval; never modify `kacperm37-*`):

| Stage | Branch | Tip / key commits | PR | Base |
|---|---|---|---|---|
| main | `main` | `16afc6b` | - | - |
| S4 supervisor | `YL626-S4-supervisor` | `48a89ae` | #50 (open, no review) | main |
| S5 optical | `YL626-S5-optical` | `6e9a19e` | #52 (open, no review) | main |
| Kacper VL6180X | `kacperm37-vl6180x-full` | `c9bf978` | #32 (CHANGES_REQUESTED) | main |
| merge base | `local/s6-base` | `1072a5c` (local only, never pushed) | - | main + #50 + #52 + #32 |
| S6 fusion | `YL626-S6-fusion` | `48956d6` | #53 draft | main |
| S7 lookup/results | `YL626-S7-lookup` | `7dfae97` | #54 draft | S6 |
| S8 display/input | `YL626-S8-ui` | `d344866` S8, `ced602b` docs, `864c4a1` transcript evidence | #55 draft | S7 |
| S9 UI | `YL626-S9-app` | `e6694ab` S9.1, `ceb84bd` S9.2, then resume docs and transcript evidence | #56 draft | S8 |

After #32, #50 and #52 are approved and merged: replay only the S6, S7, S8 and S9 commits onto main in order (`local/s6-base` marks where S6 starts), confirm slice-only diffs, run the full integrated regression (below), then retarget the drafts. If #32 changes first, check the shared-API impact (`oc_position`, `oc_sample`), rebuild the base and replay.

**Outstanding team approvals (Kacper).** *(Updated in Stage 2A: IO_ERR approved in #52; the revised `oc_position` API approved by Alan; its use in the hub through S6 fusion awaits Kacper's review in the consolidated PR.)* Shared interfaces (`oc_sample` status 7 IO_ERR, `oc_position` API and defaults, its use in the hub); the provisional result storage format (emitters 3/4, manual = SYSTEM / origin NONE, 192-byte payload v1); SHARK DOCUMENTED status; the optional fourth BACK button (DESIGN.md); the `oc_input_inject` addition and the DIAGRESULT/DIAGHIST log additions. Restart-policy values and the control-channel byte layouts remain [REVIEW] (CLAUDE.md).

**Verification so far** (raw evidence per slice under `YL626/evidence/`): every slice ran its targeted unit tests, ASan/UBSan and Valgrind; S9.2 also ran the multiprocess UI suite (plain/ASan/Valgrind, 7/7) and the hub regressions (`test-fusion-mp`/`asan-fusion-mp`, `test-m3a`, `test-multiproc`, `test-live`, `test-ctl-child`). **Not yet run on the merged code:** `make test` / `make asan` / `make memcheck` including the S4 supervisor suites and `test_supervisor`, the full multiprocess Valgrind run (`memcheck-supervisor`), and a fresh-context review of the integrated base.

**Limitations and facts to keep.**
- Host-only: SIMULATED readers and a reader-less LIVE hub. Nothing is hardware-verified.
- The "storage failure" scenarios (S7 F6, S9 U3) inject **EFBIG via RLIMIT_FSIZE** (`--test-fsize-limit`): a file-size-limit failure, not ENOSPC. A real full disk (ENOSPC) has not been exercised end to end.
- **Supervised operation of the UI and the result store is mandatory before feature freeze** (#42): the supervisor does not forward `--ui` / `--store-dir`, and `--ui` is refused under `--supervised`. Until then the device is not integrated.
- Not implemented: PiTFT display backend (driver configuration, font, cell size) and GPIO button backend. The 20 x 10 grid and the 30 ms debounce are provisional / [MEASURE].
- SHARK is PROPOSED: DOCUMENTED approval, timing profile, group-gap band, applicability, optical isolation and device calibration outstanding. **Automatic LIVE diagnosis stays disabled** (`oc_dsess` refuses it).
- Measurements are host-only. Outstanding evaluation measurements: **p99 UI service latency** (only mean/max and a 5-bucket histogram exist), the start-up history scan and SD-card forced-sync latency on the Pi (host: median 542-610 ms and ~1 ms), loaded-CPU timing, RSS over the soak.
- DIAGRESULT prints `origin=?` for MANUAL results and for AUTO attempts cancelled before streams were bound (S7 log format; stored provenance and UI labels are correct).
- DP-1/DP-2 (section 10): queued datagrams are lost at a reader's exit; still open. Other open items: no offline history reader (no store opener lock), wall time not stored, per-attempt raw-sample persistence deferred, the F6/U3 hubs have no Valgrind verdict (covered by ASan).

**Remaining work.**
- #39 Mechanism E evaluation (supervisor vs single-process baseline, crash/hang detection latency, RSS/CPU).
- #40 Mechanism D evaluation (storage batching/fsync policy, recovery after interrupted writes).
- #41 Diagnostic accuracy evaluation.
- #42 Final integration and fault testing, including supervised UI and result store (mandatory before freeze).
- #43 Mandatory 48-hour unattended soak on live hardware.
- #44-#49 EVALUATION.md, as-built documentation, individual process evidence (prompt logs, reflections, transcripts), submission and defense.
- Hardware: physical installation, PiTFT and button bring-up (#36 hardware criteria), enclosure, optical shroud (#38), optical and distance calibration (#11, #12), shared-I2C coexistence (#13), real-controller timing.
- DP-1/DP-2 and the other documented integration defects above.

**Transcripts.** Session `cbd70a98-911a-4769-aa4b-27f3c32c9654` (S8-S9) is committed as evidence at this stop point; the original in `~/.claude/projects/` stays authoritative, and the closing turn after that snapshot exists only there until copied again. Session `01f71c22-...` (S6/S7) is committed complete.

## 24. S10.1: supervised application and result store (#42, host-tested, SIMULATED)

**Scope.** The minimum integration change agreed for #42: the supervisor forwards the result store and the UI to every hub instance. Branch `YL626-S10-integration`, stacked on `YL626-S9-app` (`e362d71`). Changed: `src/oc_role_supervisor.c` / `include/oc_role_supervisor.h` (options, validation, forwarding, storage claim, `SUPERVISOR_START store= ui=`), `src/oc_role.c` / `include/oc_role.h` (`--ui-in`, `--ui-out`; `--ui` allowed under `--supervised` only with both), `src/oc_role_hub.c` (opens and owns the endpoints, `UI_START keys= screen= stale= stale_capped=`, `UIINPUT ... stale_input= discarding=`), `src/oc_hub_ui.c` / `include/oc_hub_ui.h` (bounded discard of stale input). Tests: `tests/test_role_args.c`, `tests/test_hub_ui.c`, `tests/test_supervisor.c` (`e_parse` + four `e_sui_*` scenarios), `tests/test_ctl_child.c` (`s_hub_ui_live_disabled`). Not changed: `oc_store`, `oc_dsess`, `oc_fusion`, `oc_diag*`, `oc_app`, the control-channel protocol, IPC, the recovery policy. No new process, message or storage format.

**Design.**
- **Forwarding.** `--store-dir DIR` and `--ui cli|cli3 --ui-in P --ui-out P` are supervisor options appended to the hub's argv in `spawn_child`, which builds the argv for every spawn, so replacements get the same configuration. The supervisor checks the hub's rules itself (absolute paths; store excludes capture; store outside runtime and log dirs; UI endpoints distinct and outside the runtime dir; `--ui` excludes `--capture-dir`) so a bad configuration fails at start instead of as a hub restart loop. With a store the storage claim starts `unknown` (it was `n/a` unless `--capture-dir`), and only a `STORE_RECOVER` from the current hub instance makes it `ok` (S4.5C rule, unchanged).
- **Why not the inherited stdio.** Children inherit the supervisor's fds 0-2, i.e. the same open file descriptions. On a terminal those are usually one description: the CLI UI's `O_NONBLOCK` on stdin/stderr would also make the supervisor's and the readers' stdio nonblocking (and stay so after a SIGKILL), and keys typed while the hub is down would sit in the shared input for the replacement. Under the supervisor `--ui` therefore requires `--ui-in`/`--ui-out`, which the hub opens itself: `O_NONBLOCK | O_CLOEXEC | O_NOCTTY`, its own description, owned by the hub and closed at exit (the kernel closes them on SIGKILL). The unsupervised `--ui` on stdin/stderr is unchanged.
- **FIFOs only, for now.** `fstat` must show a FIFO. SCREEN lines are below `PIPE_BUF`, so a nonblocking FIFO write is whole or `EAGAIN`, never torn. Terminals (whose settings and input queue a separate `open` does not isolate), the PiTFT framebuffer and GPIO devices are deliberately not accepted: they are later backends chosen on the hardware. A screen FIFO without a reader fails the open with `ENXIO`.
- **Failure isolation.** Endpoint open failure: `UI_FAIL reason=open endpoint=in|out errno=N`, both endpoints closed, hub headless and READY. Display consumer gone: `EPIPE` (SIGPIPE is blocked in the hub by `oc_signalfd_open`), `UI_FAIL reason=display`, headless, sensing continues; no hub exit, so the supervisor records no failure. Input writer gone: EOF, `UI_FAIL reason=input` (S9.2 rule).
- **Stale input.** `oc_hub_ui_init` reads and discards input already pending, at most `OC_HUB_UI_DISCARD_MAX` (4096) bytes. If more remains, `discarding` stays set and each later pass discards at most `OC_HUB_UI_DISCARD_PASS` (256) bytes, reading even without a readiness hint, until a read returns `EAGAIN`; keys are accepted only after that. Continuous input can therefore delay navigation but never init, READY or a loop pass. EOF or a read error ends the discard and is handled by the normal read. This applies to every UI start (unsupervised too: input typed before the first screen was pressed against no screen).
- **Replacement hub.** It starts with a fresh `oc_dsess`, the app at the main menu, no pending command or confirmation and no capture; the only automatic command is the existing default controller selection (SHARK, refused as PROPOSED).
- **Single store owner.** `oc_recovery` returns SPAWN only from BACKOFF, entered only after the owned pid was reaped; a child that cannot be confirmed dead stays KILL_PENDING and is never replaced (S4.5A/5C). The new scenarios check this with the store: the replacement's `STORE_RECOVER` follows the old hub's `CHILD_EXIT`, and while the old hub is KILL_PENDING no second `STORE_RECOVER` appears. There is still no store lock (that would be an `oc_store` change; Kacper's area).

**Tests and verification on the final code** (raw output: `YL626/evidence/s10-1-integration/`):
- Fail-first (header stubs, no behaviour): `test_role_args` 4 failed checks, `test_hub_ui` 10, supervisor `e_parse` 3, `e_sui_*` 72 (that run was cut off by a session interruption before its last scenario; recorded in the file), `test_ctl_child` `s_hub_ui_live_disabled` 9.
- New tests: `test_role_args` `test_ui_endpoints`; `test_hub_ui` `test_stale_input_discarded` / `_bounded` / `_then_eof`; supervisor `e_parse` (store/UI cases), `e_sui_store_ui_recovery` (forwarding to hub only, fd flags and ownership via `/proc/<pid>/fdinfo`, the supervisor's stdin stays blocking, saved MANUAL result, hub SIGKILL, keys written during the downtime discarded (`stale=4`), reap -> RESTART_HUB -> SPAWN -> STORE_RECOVER order, store records kept, `DIAGHIST valid=1`, replacement idle with no FUSION_BEGIN and no new result, History shows the saved seq, only 3 keys accepted afterwards), `e_sui_store_kill_pending` (no second store opener while KILL_PENDING), `e_sui_endpoint_missing` (`ENXIO` -> `UI_FAIL reason=open`, nothing left open, no restart), `e_sui_display_full_then_gone` (4 KiB screen FIFO full: only whole lines, drops counted, resync; reader closed -> `EPIPE` -> `UI_FAIL reason=display`, hub alive, no DEGRADED); `test_ctl_child` `s_hub_ui_live_disabled` (supervised `--input live` hub: `[LIVE]`, no `[TEST]` controller, Diagnose "unavailable", no bind, no FUSION_BEGIN).
- Passed (exit 0): `make test-supervisor` (all 60 scenarios, 155 s), `test-ctl-child`, `test-roles`, `test-ui`, `test-ui-mp` (7/7), `asan-supervisor` (60), `asan-ctl-child`, `asan-roles`, `asan-ui`, `asan-ui-mp`, `memcheck-ui`, `memcheck-ui-mp`, `memcheck-supervisor` restricted to `OC_TEST_ONLY=e_sui` (4 scenarios, no Valgrind errors; timing-dependent assertions are relaxed under Valgrind as before). After the final comment-only header edits: rebuilt, `test-roles`, `test_hub_ui`, `e_sui_*`, `e_parse`, `test_ctl_child` rerun and passed. The four changed sources compile clean at `-O2 -Werror`.
- Not run, by agreement: `make test` / `make asan` / `make memcheck` as a whole, the full `memcheck-supervisor` (over an hour; batched at the integration milestone), mutation campaign, fresh-context review (one is due for the S10 slice group).

**Limitations.**
- Host-only, SIMULATED (one LIVE-configured hub without readers). Nothing hardware-verified; no PiTFT or GPIO backend.
- Endpoints are FIFOs only. A keys writer that closes ends input for that hub's lifetime (`UI_FAIL reason=input`, S9.2 rule); a test or front end must keep its writer open (e.g. `exec 3<>fifo`). A screen consumer must exist before the hub opens the FIFO, else `ENXIO` and the hub runs headless until its next restart (no reopen).
- `UI_FAIL` is on the hub's stdout (the supervisor's stdout under supervision), not in the fallback log: the control protocol was not extended.
- No store lock: single ownership rests on the supervisor's reap-before-replace rule, which the tests check.
- Under continuous input the UI never leaves `discarding` (navigation disabled, counted in `UIINPUT discarding=1`); there is no time bound by design.
- The start-up history scan still runs before READY and counts against the ready timeout; Pi SD-card timing is [MEASURE] (`--restart-ready-ms` / `--startup-timeout-ms` can be raised without code changes).

**Learning notes.**
- Separate `open()` calls separate *file status flags*, not terminal state: that distinction is why the endpoints are FIFOs now and terminals wait for a hardware decision.
- The first supervised run failed on `store_seq > 0`; seq 0 is the first record of a new store. The product was right and the assumption was wrong, the same pattern as the S9.2 key-timing scripts.
- A conservative `static_assert` on the child argv bound fired because it summed mutually exclusive option groups; the bound is now stated from the exclusions.

**Status (2026-12-02).** Approved by the team on the report; committed as `ab6627f` on `YL626-S10-integration`, pushed, draft PR #57 (https://github.com/YL626/OpenChair/pull/57) targeting `YL626-S9-app`, reviewer kacperm37, references #42 without closing it. Carried forward: FIFO-only endpoints; PiTFT and GPIO backends outstanding; `UI_FAIL` on the hub's stdout rather than the fallback log, so soak tooling must capture and preserve the supervisor's stdout; start-up history scan and forced-sync latency need Pi measurements; single store ownership relies on the verified reap-before-replace behaviour.

## 25. S10.2: data-plane end-of-stream fixes DP-1, DP-2 and the -O2 `now` warning (host-tested, SIMULATED)

**Scope.** Only the three corrections approved for S10.2, on `YL626-S10-integration` (uncommitted for review, base `26a5ca5`). Changed: `src/oc_ipc.c`, `include/oc_ipc.h`, `src/oc_hub.c` (one line in `service_slot`), `include/oc_hub.h` (comment). Tests: `tests/test_ipc.c`, `tests/test_hub.c`. Not changed: the wire format, the control channel, the readers, `oc_fusion`, capture, recovery, the supervisor, the Makefile and the default optimization level. No new message, process or option.

**Design.**
- **DP-1 (section 10).** `oc_ipc_recv` reads 0 bytes both for EOF and for a zero-length datagram. It used to call that EOF whenever `poll` showed `POLLHUP`/`POLLERR`, which on a peer that had already exited discarded every datagram queued behind the zero-length one. Now it is EOF only if the peer hung up **and** `ioctl(SIOCINQ)` reports 0 queued bytes; on `SOCK_SEQPACKET` SIOCINQ counts all queued bytes, not only the next datagram. That is the same rule `oc_ctl_msg` uses (section 9f). Otherwise the zero-length datagram is consumed and counted as malformed (`-EBADMSG`, one protocol strike in the hub as before), and the next call reads the queued data. If SIOCINQ fails on a hung-up socket the result is EOF, the previous behaviour. A zero-length datagram that is the very last item before the hangup cannot be told apart from EOF and reads as EOF; nothing valid is behind it.
- **DP-2 (section 10).** When the peer exits with our data unread (in practice, a reader killed with the hub's ACK or BYE unread), the first `recvmsg` fails with `ECONNRESET` although the peer's own datagrams are still queued. That error is reported once and cleared, which is why a second call delivered the data. `oc_ipc_recv` now records the reset (`conn.reset`, `st.rx_resets`) and retries once within the same call. The queue is then read normally and the connection ends with `-EPIPE` after it. `-ECONNRESET` is returned only if a second reset is reported in the same call; the hub's existing `-ECONNRESET` branch stays. `reset` is per connection (cleared by `adopt`); `rx_resets` is per object, like the other counters. In `service_slot` an `-EPIPE` on a connection that saw a reset ends with `OC_HUB_CLOSE_RESET`, so `SOURCE_DOWN reason=RESET` is reported as before, only now after the queued samples.
- **Bounded draining and loss attribution.** Draining still goes through the per-slot batch budget in `service_slot`, so a dying reader's queue is read over several steps and never stalls other slots (the hub test asserts at most `batch` deliveries per step). Samples queued behind the reset are now delivered, so `seq.lost` no longer counts them as lost. Real gaps in a reader's numbering are still reported as `gap`/`lost` as before. Endings the hub causes by design (SUPERSEDED, SHUTDOWN, ABUSE, data behind a BYE) still discard what is unread, as `oc_hub.h` documents; the loss counters do not mix the two cases.
- **Identity across replacement.** Samples are attributed to the connection that read them. A dead instance's queue is drained on its own slot and its SOURCE_DOWN precedes any sample of the replacement (`oc_hub_authorize`/HELLO path unchanged). While the incumbent is still draining, a replacement HELLO for the same source gets the existing retryable `DUPLICATE_SOURCE` (not in `permanent_reject`), so the longer drain cannot turn into a permanent reader failure.
- **Fusion and capture.** The section 14 argument (acceptance uses only delivered samples up to the closing one; per-source order, contiguous seq and non-decreasing time; a SOURCE_DOWN during a capture rejects) is unchanged. S10.2 only adds samples the reader really sent before dying, in order and still before the SOURCE_DOWN. So a capture interrupted by a reader's death is still rejected (F2/F4b), and no rejection rule was changed.
- **-O2 `maybe-uninitialized`.** With `-O2` GCC reported `now` possibly uninitialized at `oc_ipc.c` lines 41 and 62 (callers of `mono_now`). The cause was real: `mono_now` returned `-errno`, and if `clock_gettime` failed with `errno == 0` it returned 0 (success) without setting `*out`. It now returns `-EIO` in that case, so the success value is returned only with `*out` set. There is no suppression pragma, no dummy initializer and no change to the default `-O0`/`-g` build.

**Tests and verification on the final code** (raw output: `YL626/evidence/s10-2-dataplane/`):
- **Fail-first.** Run against the new header fields only, with no behaviour change:
  - `test_ipc`: 12 failed checks. DP-1 returned `-EPIPE` (-32) where `-EBADMSG` was expected; DP-2 returned `-ECONNRESET` (-104) where a sample was expected.
  - `test_hub`: 7 failed checks. DP-2 delivered 0 of 43 queued samples; DP-1 delivered 0 of 10.
  - The committed `oc_ipc.c` at `-O2 -Werror`: 3 `maybe-uninitialized` errors, exit 1.
  - The object-reuse check in `test_dp2_reset_keeps_queued_data` (flag cleared on the next connection) was added together with its `adopt()` fix, so it was not fail-first.
- **New tests in `test_ipc`.**
  - `test_dp1_zero_length_before_queued_data` covers three cases: zero-length + sample + close; two zero-length + two samples; zero-length last → EOF. EOF stays EOF.
  - `test_dp2_reset_keeps_queued_data` covers: unread hub datagram, then seq 7–9 all delivered in order, `reset` set, `rx_resets == 1`, then sticky EOF; a reset with nothing queued → EOF, still recorded; reuse of the object clears the flag but keeps the counter.
- **New tests in `test_hub`.**
  - `test_dp2_reader_killed_with_queued_samples` (batch 4, 43 samples queued behind an unread ACK, close): all delivered with seq 0..42 and instance 1, `lost == 0`, at most 4 per step, `SOURCE_DOWN reason=RESET` after the last sample. Replacement instance 2 then delivers 5 samples with instance 2, generation 2, `first_of_instance` only on the first, and `lost` still 0.
  - `test_dp1_zero_length_then_queued_samples`: all 10 samples delivered, malformed 1, `reason=EOF` after the last sample.
- **Passed (exit 0), one sequential script.** Plain: `test-ipc`, `test-hub`, `test-multiproc` (8/8), `test-stress` (2/2), `test-live` (6/6), `test-m3a` (5/5), `test-capture`, `test-fusion`, `test-fusion-mp` (7/7), `test-ctl-child`. ASan/UBSan: `asan-ipc`, `asan-hub`, `asan-multiproc`, `asan-fusion-mp` (7/7), `asan-m3a`, `asan-live`, `asan-ctl-child`. Valgrind: `memcheck-ipc`, `memcheck-hub`, `memcheck-multiproc`, `memcheck-m3a`.
- **Failed once: `memcheck-fusion-mp`** (exit 2; 6/7 scenarios, 1 failed check; no Valgrind errors, 20 of 20 process summaries `0 errors`).
  - The failed check is F4a `FUSSTAT state == REJECTED` (`tests/test_multiproc_fusion.c:246`). The decision itself was correct (`FUSRESULT verdict=REJECTED reason=LIGHT_LOST`); the FUSSTAT line the test held was still `state=CAPTURING`.
  - Mechanism, from code reading: `emit_periodic` prints the `SRC` lines before `FUSSTAT` in each `stat_ms` tick. The test waits for `reconn >= 1 && ready == 1`, and a pre-rejection FUSSTAT also has `ready=1`. If the rejection and the reconnect fall in the same tick, the wait can be satisfied between the two lines. This check is not guarded by `g_valgrind`, unlike F4a's other timing-dependent check, and the race exists in the committed test.
  - Follow-up, `f4a-valgrind-head-vs-s10-2.txt`: three alternating Valgrind runs each of committed HEAD and the S10.2 code, all 7/7 and all F4a `state=REJECTED`, with 0 Valgrind errors.
  - The failure did not reproduce, so the race explanation is from code reading, not a deterministic reproduction. The test was not changed; making it robust (wait for a FUSSTAT emitted after the FUSRESULT) is a separate test fix for review.
- **Strict optimized compile.** Every `src/*.c` and `src/ui/*.c` compiles clean at `-std=c23 -Wall -Wextra -Werror -pedantic -O2` (48 files; `o2-all-sources.txt` has 49 `ok` lines because the extra `-O3` line for `oc_ipc.c` is counted too; corrected in S10.3, earlier reports and the `11c413d` commit message said 49), and `oc_ipc.c` also at `-O3`. The default build (`make`) is clean and unchanged.
- **Not run, by agreement.** `make test` / `make asan` / `make memcheck` as a whole, `test-supervisor` / `asan-supervisor` / `memcheck-supervisor` (no supervisor or control-channel code changed; the supervisor sees DP changes only as later SOURCE_DOWN timing inside the hub), mutation campaign, fresh-context review (still due once for the S10 slice group).

**Addendum (after approval): F4a fresh-status test correction (test-only).** Source inspection established the race. In each tick `emit_periodic` prints the `SRC` lines before `FUSSTAT`. F1, F2 and F4b already require a FUSSTAT counted after the FUSRESULT (`fus_stat_n > n0`); F4a alone waited on `reconn >= 1 && ready == 1`, which a pre-rejection `state=CAPTURING ready=1` line also satisfies. F4a now records `n0 = fus_stat_n` after the FUSRESULT and also requires `fus_stat_n > n0`. The hub prints FUSRESULT before any later FUSSTAT and the harness reads lines in order, so that line reflects the terminal state. The expected behaviour (`state=REJECTED`, readiness back, reader alive) is unchanged; no product code changed. After the change, once each: `test-fusion-mp`, `asan-fusion-mp` and `memcheck-fusion-mp` 7/7, exit 0, no Valgrind errors (`f4a-fix-*.txt`). The original race was intermittent, so this correction has no deterministic fail-first run; the original failing output and the six comparison runs are kept unchanged.

**Limitations.**
- Host-only (WSL2, Linux 6.18) and SIMULATED. The SIOCINQ-on-SEQPACKET and once-reported ECONNRESET behaviour were observed on this kernel; they need re-checking on the Pi's kernel (the existing tests will do that when run there).
- A misbehaving reader's trailing zero-length datagram reads as EOF (not counted as malformed).
- The retry is once per call; a second reset report within one call still returns `-ECONNRESET` and ends the connection (not expected from AF_UNIX).
- A longer drain delays a replacement reader's acceptance (retryable `DUPLICATE_SOURCE`) by at most the steps needed to drain one socket buffer; this was not measured on the Pi.
- The F4a status-line race is corrected test-side (addendum); its effectiveness rests on the ordering argument, since the original failure could not be reproduced on demand.

**Learning notes.**
- On `SOCK_SEQPACKET`, "0 bytes" and `ECONNRESET` are both *reports*, not states. A zero-length datagram and EOF look the same, and a reset is reported once and then cleared. A correct end-of-stream test asks the kernel what is still queued instead of trusting the first signal. The control channel already did this; the data plane now matches it.
- The `-O2` warning was a real bug: `-errno` is not guaranteed nonzero, so an error path could return success with the output unset. Fixing the error contract removed the warning; initializing `now` would only have hidden it.
- One intermittent failure, a status line read too early, was investigated with an A/B run against the committed code before deciding what it was, and is reported as a failure rather than rerun until it passed.

**Status and dependency update (2026-12-03).**
- S10.2 was approved on the report, committed as `11c413d`, with the F4a test-only correction in `35bc65d`. It was pushed to `YL626-S10-integration` (draft PR #57). F4a under Valgrind stays a final-integration re-check.
- Kacper's PR #32 (VL6180X reader, `oc_position`) was merged into `main` by Alan: merge commit `b01ebb57a0b4d0c14cb2062bc032bdc0902d10ce`, PR head `2eff020bcea2c4d659005e5800e5b23e6e379643`, previous main `16afc6b`.
  - The head is four commits ahead of the old dependency `c9bf978`, on which `local/s6-base` (`1072a5c`) and the S6–S10 stack were built and verified. `c9bf978` is kept as the reproducibility reference for that stack.
  - The four commits: FACTORY offset provenance and SET-to-FACTORY behaviour; the `oc_position` input domain, arithmetic and invalid-window handling; `m3_demo.sh` exit-status propagation, CAPRESULT checks and cleanup; PROMPTLOG.
  - The three software review findings are resolved, and the revised `oc_position` interface is approved and compatible with S6. *(Wording corrected in Stage 2A: S6 fusion in the hub already uses it, on the SIMULATED fusion-test path; section 37.)*
  - Physical VL6180X verification on the Pi remains mandatory before feature freeze.
- The S6–S10 stack is **not** replayed or rebased. That waits until #50 and #52 are approved and merged; then S6..S10 are replayed onto the new `main` in order, followed by a full integrated regression.

## 26. S10.3: Mechanism E instrumentation and evaluation tools (#39, host-tested, SIMULATED)

**Scope.** This slice adds the minimum tooling needed to measure the Mechanism E rows of DESIGN.md §6. It is uncommitted for review, on `YL626-S10-integration` after `266f316`.
- C changes:
  - `include/oc_lathist.h`, `src/oc_lathist.c`: a new bounded latency histogram.
  - `src/oc_role_hub.c`: per-source latency intervals, SAMPLAT/SAMPLATB lines, and `hub_inst=` on SRC.
  - `src/oc_role_supervisor.c`, `include/oc_role_supervisor.h`: `--child-stat-ms`, which replaces the fixed `--stat-ms 0` in the child argv. No new argv slot.
- Tests:
  - `tests/test_lathist.c`;
  - `tests/mp_harness.h` (SAMPLAT consistency counters);
  - `tests/test_multiproc.c` (T9 latency checks);
  - `tests/test_supervisor.c` (`e_parse`).
- Makefile: `test-lathist`, `asan-lathist` and `memcheck-lathist` (also in `test`/`asan`/`memcheck`), plus `test-evaltools`.
- Tools: `tools/eval/` (Python standard library; `oclog`, `ocmon`, `ocinject`, `mech_e`, `mech_e_demo`, tests and README).
- Not changed: control protocol, IPC, recovery policy, store, readers, fusion. No new process, message or storage format.
- The course PDF could not be read on this host (no PDF tools). Scope follows DESIGN.md §6 and issue #39, which cite the spec.

**Design.**
- **One clock.** Every timestamp is CLOCK_MONOTONIC: the reader's `t_mono_ns`, the hub's per-sample `hub_rx_ns`, the fallback log's `mono`, and the Python tools' `clock_gettime_ns`. Comparisons are therefore valid only on one host and boot.
- **Latency in the hub.**
  - Every delivered sample adds `hub_rx_ns - t_mono_ns` to a fixed 200-bucket histogram for its source. An interval holds one (instance, generation).
  - An interval is reported and reset at the periodic tick, on an identity change, and at orderly exit, as one summary line plus sparse bucket lines. Nothing is written per sample.
  - Resolution, overflow, negative values and the nearest-rank upper-bound percentile are documented in `include/oc_lathist.h` and `tools/eval/README.md`. The result is never below the exact value and at most 12.5 % above it.
  - `iv` and `parts` make dropped routine lines detectable. `hub_inst` keys intervals and SRC counters per hub process, because counters restart in a replacement hub.
- **Supervisor.** `--child-stat-ms N` (default 0, unchanged behaviour) lets supervised children print their periodic lines. This was needed because under supervision children got `--stat-ms 0`, so the hub reported nothing during a run.
- **External tools.** The trial timeline is built from existing fallback-log events:
  - detect: `CONTROL_EOF`, `CHILD_EXIT` or `RECOVERY_STATE` reason CRASH/HANG;
  - then `SPAWN`, `CHILD_READY`, `PIPELINE_UP`, `SENSOR_VALID`.
  - Only `SENSOR_VALID` counts as recovery. For a hub fault, both readers must report `SENSOR_VALID` after the new hub's SPAWN.
  - Injections record id, kind, target PID and starttime, the instance from argv, and CLOCK_MONOTONIC immediately before the signal. The target must be the only live child with that role.
  - The `/proc` monitor keys processes by (pid, starttime). Missing, duplicate and inconsistent events produce explicit statuses or counts; nothing is filled in.
  - Policy backoff (`next_delay_ms`, `fails_in_window`) is recorded per trial, so recovery time can be split into policy delay and mechanism overhead.
- **Line lengths.** SAMPLAT is at most 433 bytes and SAMPLATB at most 466 (`static_assert` on the payload), both under `OC_RUNLOG_MAX` 480. SRC with `hub_inst` is 415 bytes with 10-digit counters.
  - Pre-existing, unchanged risk: with 20-digit counters SRC could reach 583 bytes (563 before this slice). That needs about 10^19 samples, so it is not a practical risk.

**Tests and verification on the final code** (raw output: `YL626/evidence/s10-3-mech-e-tools/`):
- **Fail-first:**
  - Supervisor `e_parse` (`--child-stat-ms` unknown): 1 failed check.
  - `test_multiproc` T9 against a build of `266f316` (no SAMPLAT): 6 failed checks, other scenarios passed.
  - `oc_lathist` is a new module. Its tests were written with it, and 4 targeted mutants were run: off-by-one bucket bound, no clamp to the maximum, floor instead of ceiling rank, negative values binned. All 4 were killed (`lathist-mutants.txt`).
- **Python:** `make test-evaltools`, 41 tests. They cover parsing, duplicate/conflict/gap handling, percentiles, histogram layout parity with C, interval validation, trial classification, the hub both-readers rule, windowing, policy backoff, loss classes, `/proc` parsing, PID reuse, steady-window growth, injector target choice and failed signals. 5 targeted mutants were run (spawn counted as recovery, any-reader hub recovery, no de-duplication, PID reuse merged, no C/Python percentile cross-check); all were killed (`evaltools-mutants.txt`).
- **First T9 run:** a check I wrote expected `why=final` on the last interval. Both sources were already idle by then, so their last intervals ended at a periodic tick. I replaced it with the correct check (known `why` value plus identity). The property that matters, that interval totals equal `cb_samples` exactly with complete parts and no gaps, held throughout.
- **Passed (exit 0), one sequential script:**
  - Plain: `test-lathist`, `test-evaltools`, `test-hub`, `test-roles`, `test-multiproc` 8/8, `test-stress` 2/2, `test-live` 6/6, `test-m3a` 5/5, `test-fusion-mp` 7/7, `test-ui-mp` 7/7, `test-ctl-child`, `test-supervisor` (full; justified because the argv of every child changed).
  - ASan: `asan-lathist`, `asan-roles`, `asan-multiproc`, `asan-ctl-child`, `asan-fusion-mp`, `asan-supervisor`.
  - Valgrind: `memcheck-lathist`, `memcheck-multiproc`.
  - Strict compile: all 49 sources at `-O2 -Werror` (48 earlier + `oc_lathist.c`; default build unchanged).
- **Host demonstration** (`demo/`; raw artifacts in `demo/raw/`, summary regenerated from raw by the final analyzer; `demo-console.txt` keeps the first analysis as printed). One run with 3 crashes per reader, 1 hang per reader, 1 hub crash, a 10 s idle window and a 10 s window under 12 busy-loop processes. All 9 trials RECOVERED.

  | Trial group | Detect (ms) | Valid service (ms) | Policy backoff (ms) | Valid − backoff (ms) |
  |---|---|---|---|---|
  | Reader crash (n=6) | p50 0.3, max 2.6 | 1033–4063 | 1000/2000/4000 | 32–65 |
  | Reader hang (n=2) | 2136, 2573 | 10204, 10609 | 8000 (4th failure in window) | 2204, 2609 (includes detection) |
  | Hub crash (n=1) | 0.3 | 1542 | 1000 | 542 |

  - Latency in µs, upper bounds. Idle: light p50 43, p99 55 (n=450); distance p50 43, p99 74 (n=180). Loaded: light p50 13, p99 175, max 246; distance p50 21, p99 1279, max 1924.
  - 125 intervals: 0 incomplete, 0 gaps, 0 C/Python percentile mismatches.
  - Fallback log: 295 events, 0 duplicates, 0 gaps.
  - Supervisor steady window: fd growth 0, RSS growth 0. Child fds constant across replacements: hub 9, readers 7.
  - Monitor: 155 rounds, 0 processes vanished mid-read.
  - Sample accounting: 105 drops while readers were disconnected (the hub outage), 0 backpressure drops, 0 hub sequence loss. `unaccounted` was −21 to +18 per instance (kill-boundary resolution, as documented).
  - The DESIGN targets that could be evaluated were met at these small n. That is a HOST-GENERATED SIMULATED demonstration only, with n far below the ≥30 trials and 100 restarts the plan requires.
- **Not run, by agreement:** `make test` / `asan` / `memcheck` as a whole, `memcheck-supervisor`, the restart campaign, the final benchmark campaign, a fresh-context review (still due for the S10 slice group) and a full mutation campaign.

**Findings worth carrying into the evaluation.**
- Time to valid service after a crash is dominated by the restart policy's backoff, which doubles within the 10-minute window. Successive faults on one child are not independent, so the campaign must either space trials beyond the policy window or report `valid_minus_backoff_ms` alongside raw recovery. Otherwise the "first valid sample p95 ≤ 5 s" target is a property of the backoff values, not of the mechanism. Example: the 4th failure gets an 8 s backoff, and the hang trials' 10.2–10.6 s recovery would miss the target if it applied to hangs.
- Hang detection was 2.1–2.6 s, not 3 s. Liveness counts from the last heartbeat received, so the phase of `SIGSTOP` relative to the 1 Hz heartbeat matters. The campaign needs ≥30 trials for a distribution.
- Under CPU saturation the median latency fell (43 → 13–21 µs) while the tail grew (p99 up to 1.3 ms). Plausibly the busy cores no longer enter deep idle states. This is host behaviour; the Pi must be measured.

**Limitations.**
- Host-only, SIMULATED; nothing is Pi evidence. CLOCK_MONOTONIC comparisons hold only on one host and boot.
- Latency covers reader-read-return to hub-receive, not the sensor's conversion time.
- A killed hub loses its open interval (≤ one `--child-stat-ms` tick). Reader and hub counters are as of each process's last line, so sample accounting at kill boundaries has that resolution.
- The fd counts are those of the running children (hub 9, readers 7). DESIGN's "post-exec set exactly {0,1,2,3}" is a different instant: right after exec, before the role opens its sockets. The existing spawn/supervisor tests check that; this monitor samples at 0.5 s and cannot.
- CPU resolution is `SC_CLK_TCK` (10 ms) over each process's sampled life. Short-lived processes give coarse percentages.
- `UI_FAIL` and the hub's report lines are on the supervisor's stdout, so soak tooling must keep stdout (carried from S10.1).
- No single-process baseline, no campaign, no loaded-CPU hang/crash runs, and no Mechanism D evaluation (Kacper's).

**Learning notes.**
- A spawned process is not a recovered service. The event log already separated SPAWN, READY, PIPELINE_UP and SENSOR_VALID; the tooling's job was to refuse to collapse them.
- Measuring exposed the policy, not just the mechanism: the backoff schedule, not process restart, sets the recovery numbers.
- Re-checking my own evidence found the "49 sources" error in the S10.2 report (the count included an extra `-O3` line). It is corrected in section 25, CLAUDE.md and the PR #57 description. The pushed `11c413d` commit message still says 49, and that cannot be changed without a force-push.

## 27. Resume point (2026-12-03): S10.1-S10.3 complete host-side

**Status.** Application stages S1-S9 and the integration and evaluation slices S10.1 (supervised UI and result store), S10.2 (DP-1/DP-2, `-O2`) and S10.3 (Mechanism E instrumentation and tools) are implemented, verified and approved, all host-side on SIMULATED input. Nothing is hardware-verified. S10.4 has not started.

**Branches, commits and PRs.**
- `YL626-S10-integration` (draft PR #57 → `YL626-S9-app`, reviewer kacperm37):
  - S10.1 `ab6627f`, docs `b982683`, transcripts `26a5ca5`;
  - S10.2 `11c413d`, F4a test fix `35bc65d`, docs `5d2845c`, transcript `266f316`;
  - S10.3 `a94c42a`;
  - followed by this resume commit and a transcript commit.
- Below it: #56 S9 → #55 S8 → #54 S7 → #53 S6 → `main`.
- `local/s6-base` `1072a5c` (local only, preserved) is old main `16afc6b` + #50 + #52 + #32@`c9bf978`. The S6–S10 stack was built and verified on it.

**Dependencies.**
- **#32** (Kacper: VL6180X reader, `oc_position`) was merged into `main` at `b01ebb5` (PR head `2eff020`). `c9bf978`, the head the stack was verified against, is kept for reproducibility. The revised `oc_position` interface is approved but not yet used by the hub. Physical VL6180X verification is mandatory before feature freeze.
- **#50** (S4 supervisor, `48a89ae`) and **#52** (S5 optical, `6e9a19e`) remain integration dependencies. On 2026-12-03 both were OPEN with no review decision. Re-check their GitHub status before acting.
- No replay, rebase, merge or force-push until #50 and #52 are approved and merged. Then replay S6..S10 onto `main` in order, run the full integrated regression and retarget the drafts.

**Corrections kept on record.**
- **Source count:** S10.2 compiled **48** C sources at `-O2 -Werror`; S10.3 compiles **49** (`oc_lathist.c` added). The `11c413d` commit message says 49. That is wrong and is deliberately not rewritten; it would need a force-push.
- **F4a:** the stale-FUSSTAT test race was corrected test-only (`35bc65d`, section 25 addendum). The original failing run (`memcheck-fusion-mp.txt`) and the six A/B Valgrind runs (`f4a-valgrind-head-vs-s10-2.txt`) are preserved in `YL626/evidence/s10-2-dataplane/`. F4a under Valgrind is to be re-checked at final integration.

**S10.3 verification and host limitations.** See section 26:
- All 20 targeted targets passed on the final code, including the full `test-supervisor` and `asan-supervisor`.
- The host demonstration recovered 9 of 9 trials.
- Limitations: host-only and SIMULATED; latency excludes sensor conversion; a killed hub loses its open interval; kill-boundary accounting has one-tick resolution; CPU resolution is 10 ms ticks; the monitor cannot see the post-exec fd set.

**Evaluation rules to preserve (from S10.3).**
1. **Backoff.** Restart backoff dominates recovery latency during repeated failures (1, 2, 4, 8 s within the 10-minute policy window; the demo's hang trials took 10.2–10.6 s because of an 8 s backoff).
2. **Trial design.** Evaluate isolated failures (spaced beyond the policy window, or with a fresh supervisor) and repeated failures separately.
3. **Reporting.** Report detection time, policy backoff and total time to valid service as separate quantities, each a distribution.
4. **No subtraction.** Never claim a recovery target is met by subtracting policy-imposed delays. `valid_minus_backoff_ms` is diagnostic only; targets are judged on total recovery time under the stated trial design.
5. **Latency at kills.** The last histogram interval can be lost when a hub is terminated abruptly (≤ one `--child-stat-ms` tick).
6. **Accounting at kills.** Sample accounting across abrupt termination is not yet exact (per-instance `unaccounted` was −21 to +18 in the demo).
7. **Uncertainty.** Keep uncertainty and missing observations visible. Never report "zero unexplained loss" when the method cannot show it.
8. **Latency scope.** Latency runs from the reader's read return to hub receipt; it excludes sensor conversion time.
9. **Evidence class.** Host results are not final Pi evidence. Final numbers come from the Pi on the integrated build.

**Remaining work.**
- S10.4: deployment, soak automation and verdict tooling (#43).
- S10.5: minimal single-process comparison baseline (#39).
- S10.6: ground-truth accuracy harness (#41).
- One focused fresh-context review of S10.1–S10.3 (outstanding).
- Final clean integration after the upstream merges (#42): replay, full `make test` / `asan` / `memcheck` including `memcheck-supervisor`, and the F4a Valgrind re-check.
- Physical display (PiTFT) and GPIO button adapters.
- Sensor calibration and physical validation: ALS-PT19/ADS1115, VL6180X (mandatory before freeze), SHARK timing, LED emulator path labelled as such.
- Final mechanism evaluations on the Pi: Mechanism E (#39, campaign of ≥ 30 trials per fault, 100 restarts, idle/loaded) and Mechanism D (#40, Kacper's).
- The mandatory 48-hour unattended soak on the final approved build (#43).
- Documentation and individual deliverables (#44–#49): EVALUATION.md, README deployment, PROMPTLOG/REFLECTION per partner, transcripts, submission and defense.

**Final integration acceptance gate.**
- **Status: RECORDED 2026-12-02 (local time), NOT YET SATISFIED.** The gate text was supplied by the user in the S10 session and replaces the earlier MISSING TEXT marker (that marker recorded a search of transcripts `fe3c255c`, `cbd70a98`, `01f71c22`, `29dcb133`, `37bfde3f` that found no copy). The text below is recorded verbatim. It is a mandatory future gate, **not authorization to integrate now**: the authorized development workflow continues until integration is explicitly approved.
- One earlier condition not spelled out in the gate is kept: issues stay open, without closing keywords, while their hardware acceptance criteria remain outstanding.

> **Mandatory Final Integration Acceptance Gate**
>
> This gate must be satisfied before final integration approval and feature freeze.
>
> **A. Git integration**
>
> After #50 and #52 are approved and merged:
> - Verify the latest main, including the merged #32 changes.
> - Preserve all original published branches and commit history.
> - Create a clean integration branch from updated main.
> - Inspect upstream changes since the original local/s6-base at 1072a5c.
> - Replay S6–S10 in dependency order.
> - Resolve conflicts semantically, not by blindly accepting either side.
> - Preserve both partners' functionality and meaningful development history.
> - Compare the integrated implementation against the original stacked development branch to identify accidentally omitted functionality.
>
> **B. Compatibility review**
>
> Explicitly verify:
> - Updated VL6180X driver and offset provenance.
> - Revised oc_position input validation and error contract.
> - Sensor fusion and capture rejection behavior.
> - Shared sample and control-message contracts.
> - Storage formats and existing result compatibility.
> - Supervisor recovery and single store ownership.
> - UI failure isolation and stale-input protection.
> - DP-1/DP-2 corrections.
> - Build rules, deployment options and measurement tooling.
>
> **C. Integrated software verification**
>
> Run and preserve evidence for:
> - make test
> - make asan
> - make memcheck
> - Full memcheck-supervisor
> - Strict optimized compilation
> - End-to-end diagnostic application tests
> - Reader and hub crash/hang recovery
> - Storage failure and recovery
> - F4a regression verification
>
> Perform a focused independent review of the consolidated implementation.
>
> Do not conceal intermittent failures, incomplete evidence or unresolved defects.
>
> **D. Physical device acceptance**
>
> Before feature freeze, verify:
> - Actual VL6180X register readback and distance behavior.
> - ADS1115 optical acquisition.
> - Shared I2C operation.
> - PiTFT display and physical buttons.
> - Supervised application and persistent result storage on the Pi.
> - Physical positioning and optical calibration.
> - Startup history scan and SD-card persistence latency.
> - Actual recovery behavior.
> - Controller documentation and timing validation.
>
> Automatic LIVE diagnosis must remain disabled unless the required controller timing and calibration evidence supports enabling it.
>
> An LED emulator does not establish real wheelchair compatibility.
>
> **E. Release approval**
>
> - Resolve release-blocking findings.
> - Document remaining limitations.
> - Identify the exact final build and configuration.
> - Do not merge the final integration branch without approval.
> - Do not begin the graded 48-hour soak until the final integrated build has passed acceptance review.
> - Preserve all raw verification evidence and transcripts.
>
> This is a mandatory future acceptance gate, not authorization to perform the integration now. Continue the currently authorized development workflow until integration is explicitly approved.


## 28. Fresh-context review of S10.1-S10.3 and corrections C1-C5 (host-tested)

**Review.** One focused fresh-context review (slice-reviewer, read-only, diff `e362d71..HEAD` at 1055f8f; no builds) of descriptor ownership, stale input, store ownership, DP-1/DP-2, `oc_lathist`, recovery measurement, evidence and instrumentation interference. No blocker. Findings and dispositions:

| # | Severity | Finding | Disposition |
|---|---|---|---|
| R1 | major (confirmed) | `mech_e.check_targets` read only pooled summaries: NOT_DETECTED / INCONSISTENT / INJECTION_FAILED trials were excluded, so a target could be "met" with failed trials; isolated and repeated failures were pooled | C1 |
| R2 | minor | UI FIFO endpoints are not reopened after EOF / ENXIO / EPIPE; isolation is correct, recovery needs a hub restart | C5 (documented; reopen deferred to the PiTFT/GPIO adapter design) |
| R3 | minor | `--child-stat-ms 1` accepted (1 kHz report lines) | C2 |
| R4 | minor | with `--child-stat-ms 0` a SIGKILLed hub loses its whole latency interval (unbounded, not "one tick") | C2 (evaluation and soak require nonzero) |
| R5 | minor | parser keys used hub instance without supervisor session | C3 |
| R6 | nit | injector chose a PID and signalled it by number | C4 |
| R7 | nit | `oc_store` has no lock; single ownership holds only in the supervisor's code paths | C5 (documented; launcher lock in S10.4; oc_store unchanged, Kacper's area) |
| R8 | nit | S10.3 evidence lacks `asan-ui`, `asan-ui-mp`, `memcheck-supervisor-sui` although `oc_role_hub.c` changed | C5 (recorded as deferred below) |

No issue was found in descriptor ownership and UI isolation, bounded stale-input discard, store forwarding and KILL_PENDING, DP-1/DP-2 draining and EOF ordering, `oc_lathist` buckets/ranks/merging, recovery identity and clock domains, or per-sample instrumentation cost. `sha256sum -c` passed for the s10-1, s10-2 and s10-3 evidence.

**C1 (`tools/eval/mech_e.py`).** `check_targets` works on the trials, not the summary. Each target row is per isolation class: *isolated* (`fails_in_window == 1` on the old instance's `RECOVERY_STATE to=BACKOFF`) and *repeated* (escalated backoff, not independent); a trial whose class is unknown (no BACKOFF observed, e.g. NOT_DETECTED, INCONSISTENT, INJECTION_FAILED) counts against both rows. A row is `met` only if it has at least one trial, every trial reached the stage the metric needs (detection targets: RECOVERED or NOT_RECOVERED with a detect time; recovery target: RECOVERED), none is unclassified, and the statistic is within the limit. Rows carry `trials`, `n` (eligible), `excluded` (by status), `unclassified` and `reason` (`no_trials`, `excluded_trials`, `no_data`, `over_limit`, `within_limit`); the value over eligible trials is still shown but never makes a row met. An empty isolated group is always emitted and never met; a latency window without data is never met. Summaries keep the pooled descriptive group and add `by_isolation`. Detection and recovery remain separate rows.

**C2 (`src/oc_role_supervisor.c`, `include/oc_role_supervisor.h`).** `--child-stat-ms` accepts 0 (normal: no periodic reports) or 100..60000 (`OC_SUP_CHILD_STAT_MIN_MS`). Evaluation and soak runs must use a nonzero value: `mech_e_demo.py` refuses < 100; the soak runner sets 60000.

**C3 (`tools/eval/oclog.py`, `mech_e.py`).** Child report lines carry no session, but every READY line does and all processes of one supervisor run share it; a line belongs to the session of the latest READY before it ("-" before any). Latency interval keys are `(session, hub_inst, src, iv)`, `iv_gaps` entries `[session, hub_inst, src, from, to]`, and loss-accounting keys include the session (rows gain `session`).

**C4 (`tools/eval/ocinject.py`).** Signals go through `pidfd_open` + `pidfd_send_signal`. After opening the pidfd, the target's starttime, parent, state and role are re-read; a pidfd names the process that held the PID at open time, so a match proves the signal reaches the chosen process. A mismatch, a changed root (`--root-starttime`), or a host without pidfd support fails closed (nothing signalled; the record says why). Supported on this WSL2 host (real-kernel test passed); **support on the Pi must still be checked** (Linux >= 5.3, Python >= 3.9; Raspberry Pi OS bookworm is expected to qualify, unverified).

**C5 (docs).** README: FIFO lifetime requirements (the hub opens endpoints once; the key writer must hold the FIFO open; a screen consumer must be attached before the hub starts; only a hub restart reopens) and the store-ownership limit. This section records the deferred checks.

**Verification run on the final C1-C5 code** (raw output in `YL626/evidence/s10-review-corrections/`):
- fail-first: `failfirst-c1.txt` (8 errors before the fix), `failfirst-c3.txt` (2 failures + the key-shape update), `failfirst-c4.txt` (6 errors), `failfirst-c2.txt` (2 failed checks: 1 and 99 accepted);
- `make test-evaltools`, `OC_TEST_ONLY=e_parse` of `test_supervisor` (plain and ASan/UBSan).
- one short SIMULATED `mech_e_demo.py` run (1 crash + 1 hang per reader, 1 hub crash; `c1c4-demo/`): all five injections `via=pidfd ok=true`, session-tagged accounting rows, and the new target rows. The demo's hangs follow a crash on the same reader within the policy window, so they are classified *repeated*, and the empty *isolated* hang row is reported `met=False (no_trials)`, as intended. HOST-GENERATED, SIMULATED; not Pi evidence.
- Existing tests changed only where the interface changed (C1 `test_target_rows` builds trials instead of summaries, same assertions; C3 key index and gap entry gain the session; C4 injector tests use a fake pidfd instead of `kill=`).

**Deferred (recorded, not run).** `asan-ui`, `asan-ui-mp`, `memcheck-supervisor-sui` for the S10.3 hub changes (R8), and the full `memcheck-supervisor`: batched to the integration milestone (acceptance gate C). No mutation campaign for C1-C5 (targeted fail-first tests only).


## 29. S10.4: deployment, soak runner and verdict (#43, #45; host-tested, SIMULATED)

**Scope.** Tooling and deployment files only; no application code changed. Decisions (approved 2026-12-02): the soak runner launches the supervisor directly; systemd is for ordinary deployment only; the graded schedule includes a hub SIGKILL; external `/proc` monitoring is sufficient for supervisor RSS (no new C logging); host rehearsals may run headless, the graded soak uses the integrated physical UI unless a deviation is approved and documented.

**Files.** `deploy/openchair-run.sh` (single launcher: validation, directories, instance `flock` inherited by the exec'd supervisor, no `--lifetime-ms`), `deploy/openchair.env.example`, `deploy/openchair.service` (minimal; `KillMode=mixed`, `Restart=on-failure`, exit 75/2 not restarted, no network dependency, hardware groups left to verification), `tools/soak/ocsoak.py`, `tools/soak/soak_verdict.py`, `tools/soak/buildinfo.sh`, `tools/soak/smoke.py`, `tools/soak/tests/`, `tools/soak/README.md` (procedure, evidence layout, criteria), Makefile targets `release`, `test-soaktools`, `soak-smoke`, `soakcheck RUN=` (replaces the NOT AVAILABLE placeholder), README deployment section (draft, not performed on the Pi), DESIGN.md section 4 correction (the fallback log rotates 4 x 4 MiB; the runner, not the log, keeps everything).

**Key rules** (full text in `tools/soak/README.md`):
- Graded duration = fallback-log `STARTUP_COMPLETE` -> `SUPERVISOR_STOPPING` on CLOCK_MONOTONIC of one boot; planned stop 48 h 30 min after `STARTUP_COMPLETE`; pass needs >= 48 h. The supervisor's 24 h `--lifetime-ms` maximum is never used.
- Faults (graded): 8 h light SIGKILL, 20 h distance SIGKILL, 32 h light SIGSTOP, 40 h hub SIGKILL; pidfd with verified identity; `ATTEMPT` fsynced before each injection, never repeated; postponement (system not complete or settling) and skipping recorded.
- Evidence: stdout/stderr appended directly to files by the supervisor; fallback-log inodes hard-linked every 5 s (same filesystem checked; one link per inode; link-by-name cannot attach a wrong file); a missed rotation is detected as a sequence gap (INCOMPLETE), not prevented; `SHA256SUMS` written once at finalization; derived output only in `derived/`.
- Resume: same boot ID and supervisor PID + starttime only; never relaunches; one runner per run (`runner.lock`); a recorded STOP is never re-sent; the exit status after a resume is recorded as unavailable and the verdict is INCOMPLETE.
- Concurrency: the launcher's instance lock (`OC_LOCK`) refuses a second instance (systemd or soak) on the same store with exit 75.
- Build identity: `make release` builds from scratch into `build/release/` and writes `BUILDINFO` (commit, dirty flag from the tree state before and after the build including untracked sources, compiler, flags, binary SHA-256); a graded run refuses a missing, dirty, stale (hash mismatch) or other-commit build.
- Disk guard: start needs `reserve + 2 x measured rate x duration`; every 60 s run-dir + store consumption, hourly growth and free space; warnings for projection shortfall and 10x rate spikes; below the reserve an orderly stop (FAIL). Mitigation, not a guarantee against ENOSPC.
- Verdict classes: course (3.4/12), project (ours), performance (warnings only); FAIL > INCOMPLETE > REVIEW > PASS; heartbeat and monitor coverage include both ends; rehearsals and non-LIVE runs are `REHEARSAL-...` only.

**Defects found while building it (fixed before the final runs).**
- Unit tests: `plan()` validated `OC_INPUT` as a path; `write_once` could replace an existing file through `rename` (now `link`, which fails with EEXIST).
- First smoke run (`smoke-1`, preserved): `cumulative_counts` FAILED on a real log because the hub's heartbeat `c4` is a status-bit level (include/oc_ctl_msg.h), not a count; the verdict now exempts it (test `test_hub_status_bits_may_drop`). The same run showed a smoke-script bug (collector records carry no `boot_id`).
- The storage rate was 0 for short runs (disk records only every 5 min); a `DISK_FINAL` record at finalization now gives the measured rate.

**Verification on the final code** (raw output in `YL626/evidence/s10-4-soak/`): `make test-soaktools`, `make test-evaltools`, `make soak-smoke` (final run `smoke-3`), `make release` (BUILDINFO, `dirty=1` correctly reported for the uncommitted tree), `sh -n` of the shell scripts. No C code changed in S10.4, so no C suites were run for it.

**Not done / hardware-dependent.** No one-hour rehearsal (needs approval of this report). Nothing installed or run on the Pi: pidfd support, `flock`, `systemd-run`, the service user's device permissions, SD-card write rate and latency, the LIVE storage rate, network-down operation and the physical UI configuration are unverified. The graded soak waits for acceptance gate E.

## 30. S10.4 fresh-context review and corrections (2026-12-02; host-only)

One focused independent review of S10.4 and C1-C5 (commits fe5a3b2, 94e3dbb). **No false-PASS path was found.** Areas reported sound: descriptor inheritance (the launcher's lock fd 9 reaches the supervisor by design and is closed in every hub/reader child by `oc_spawn.c` `close_from_4_except`, so the S4 "no orphaned fds across restart" guarantee holds; `runner.lock` is O_CLOEXEC and never reaches the launcher); log isolation (fresh `app-log` per run, more than one session FAILs); ATTEMPT-before-signal and never repeated; pidfd with starttime re-check for every signal; resume identity; exit-status handling; verdict aggregation; C1-C4.

| # | Severity | Finding | Action |
|---|---|---|---|
| R1 | major (reliability) | The runner loop had no exception handling: one OSError (e.g. ENOSPC on `runner.jsonl`, a failing `statvfs` or rename) ended the runner while the supervisor ran on, with no planned stop, no further collection and no finalization | Fixed: each loop step (collect, faults, monitor, disk, heartbeat, stop) is guarded separately; a failure is recorded as `RUNNER_ERROR` (best effort, at most 100 per generation, then counted) and the loop goes on, so the planned stop still happens. A disk measurement that fails is recorded and retried at the next check (no stop). The verdict lists runner errors (REVIEW) |
| R2 | minor | A planned STOP whose SIGTERM was not delivered (pidfd failure) was treated as sent; the runner then never finalized. No pidfd preflight | Fixed: STOP is recorded once and SIGTERM is retried every 5 s until delivered (`result=ok`); only a delivered signal starts the stop timeout. A resumed runner re-sends a recorded but undelivered STOP (`STOP_NOT_DELIVERED`), never a delivered one. `plan()` refuses any run on a host without pidfd |
| R3 | minor (plausible) | A runner killed between `link` and `rename` left `.tmp-<name>`; on resume it was unlinked, possibly the last link to a rotated inode (seq gap, INCOMPLETE) | Fixed: leftover tmp links are adopted under their final name at start-up, never unlinked blindly |
| R4 | minor | Build identity did not cover tracked files changed after `make release` at the same commit (launcher, runner, verdict) | Fixed: `build_problems` reports modified tracked files (graded runs refuse). `launcher_sha256` remains recorded |
| R5 | minor | `mech_e.check_targets` dropped latency rows for an absent window or reader | Fixed: idle and loaded rows always exist for light and distance; absent means `no_data`, not met |
| R6 | nit | Duration is CLOCK_MONOTONIC only (excludes suspend) | Kept and documented: Pi OS does not suspend; the wall field stays in the raw log |
| R7 | nit | `OPERATOR_STOP` was not visible in the verdict | Fixed: REVIEW in `runner_continuity_and_disk` |
| R8 | nit | Heartbeat lead and tail may each approach 1 h | Kept: meets "at least hourly" literally; the 2x-interval regularity check warns |
| R9 | nit | 60 s start-up timeout vs an unmeasured Pi history scan | Kept (fails closed as `STARTUP_MISSING`); re-check after the Pi measurement |
| R10 | nit | No SIGKILL escalation for a hung supervisor | Kept: the run stays INCOMPLETE (never PASS); a hung supervisor is a finding to investigate, not to mask |
| R11 | minor (found by the one-hour rehearsal, section 31) | Periodic DISK records were written only when a disk check fell in the same 0.2 s tick as the runner heartbeat: the rehearsal recorded only the start record and `DISK_FINAL` in one hour (verdict unaffected; the disk trace of a graded run would have been missing) | Fixed after the rehearsal: a DISK record on every decision change and at least every 5 min (`disk_record_due`, unit-tested fail-first). Not yet exercised in a process-level run |

**Fail-first.** `tools/soak/tests/test_review_fixes.py` (7 tests: 6 failures and 1 error before the fixes) and `test_mech_e.Targets.test_missing_latency_window_or_source_is_an_unmet_row` (failed before). `BuildIdentity` tests now use a private temporary git checkout, because the new check correctly flagged this working tree's own uncommitted edits.

**Verification on the corrected code** (`YL626/evidence/s10-4-review/`): `make test-soaktools` 66 OK, `make test-evaltools` 55 OK, `make soak-smoke`. No C code changed; no C suites run.

## 31. One-hour SIMULATED rehearsal (2026-12-02; host-only, REHEARSAL)

Authorized after the section 30 corrections. Raw evidence and full measurements: `YL626/evidence/s10-4-rehearsal/` (README). Never graded soak evidence; nothing ran on the Pi.

- **Build and configuration.** Clean committed tree at `5af8486`; `make release` BUILDINFO `dirty=0`, binary SHA-256 `15639aa7...111dcb`, `build_problems: []`, binary unchanged at the end. Isolated run directory, store, runtime directory and instance lock; independent of the systemd unit. `OC_INPUT=sim`, headless, `OC_HB_LOG_MS=60000`, `OC_CHILD_STAT_MS=60000`. Scaled schedule: light SIGKILL 600 s, distance SIGKILL 1500 s, light SIGSTOP 2400 s, hub SIGKILL 3000 s; stop 3600 s after `STARTUP_COMPLETE`.
- **Result: REHEARSAL-PASS**, every course and project check PASS, performance PASS, run `SHA256SUMS` verified (10 files, also after copying).
  - Duration 3600.145 s.
  - Heartbeats: 60 per component, maximum gap 60 s.
  - Faults: all four delivered once through a pidfd and recovered with visible degradation.

    | Fault | Detect | Valid service |
    |---|---|---|
    | Reader crash | 0.2–0.3 ms | 1.03–1.06 s |
    | Light hang | 2.6 s | 3.6 s |
    | Hub crash | 1.1 ms | 1.5 s, with store recovery |

    These times include the 1 s policy backoff.
  - Resources: RSS 2.3–2.5 MiB per process; mean CPU ≤ 0.18 % per process; supervisor descriptors constant at 10 with no RSS growth.
  - Sample-to-hub latency p99 71 µs.
  - Sample accounting: 0.10 % unaccounted, attributed to the abrupt kills and the final shutdown.
  - Orderly end: waitpid exit status 0.
- **Storage.** 514 kB/h measured, of which the monitor is 60 %, the stdout stream 22 % and the fallback log 16 %. That projects to about 25 MB for 48.5 h. This is preliminary host evidence under SIMULATED rates: not a Pi write rate or an SD-card requirement. The graded rate must come from a LIVE rehearsal on the Pi.
- **Finding R11 (section 30).** The run had only two DISK records. Fixed afterwards in `dec2f7d` (unit-tested); not yet exercised in a process-level run.
- **Limitations.**
  - Host x86_64 WSL2 with SIMULATED input and no UI.
  - The release uses the plain `-O0 -g` flags.
  - The latency windows (idle and loaded) were not defined, so the `mech_e` latency targets read `no_data`. This is by design: this was not an evaluation run.
  - One run, not a distribution.

## 32. S10.5: Mechanism E threaded comparison baseline (#39; host-only, SIMULATED)

**Carry-forward check first.** A 12-minute SIMULATED rehearsal on the final S10.4 code (`679fd63`, release `dirty=0`, same binary hash as the one-hour rehearsal) recorded DISK records at 0.2, 300.4 and 600.7 s plus `DISK_FINAL`, at the configured 300 s interval. That confirms the `dec2f7d` fix. Verdict REHEARSAL-PASS; evidence `YL626/evidence/s10-4-diskcheck/` (committed `0d30b08`).

**Carried forward from S10.4:**
- 263 unaccounted samples in the one-hour rehearsal, across abrupt termination and shutdown, so zero overall loss must never be claimed;
- occasional descriptor-count variation in single `/proc` samples;
- the final release optimization configuration is undecided (all builds so far are `-O0 -g`);
- the 25 MB storage projection is preliminary host evidence;
- LIVE Pi write rates and storage requirements are unmeasured.

**Scope.** Experiment tooling only, built outside `src/` (`bench/baseline/`), so the `openchair` executable is unchanged: plain build SHA-256 `15639aa7...111dcb`, identical to the accepted release. No production code was modified. Method, fault equivalence and exclusions: `tools/eval/BASELINE.md`.

**Files:**
- `bench/baseline/oc_bq.{h,c}`: a bounded per-source ring, mutex plus condvar, non-blocking drop-and-count producers.
- `bench/baseline/oc_baseline.c`: worker threads on `oc_reader_backend` (SIM) with the reader's tick rule, a hub thread using `oc_sample_validate`, `oc_seq` and `oc_lathist`, and a watchdog driving `oc_recovery`, the supervisor's policy module.
- `bench/baseline/test_bq.c` and `test_baseline_proc.py`.
- `tools/eval/baseline_compare.py`, `tools/eval/tests/test_baseline_compare.py`, `tools/eval/BASELINE.md`.
- Makefile targets `baseline`, `test-baseline`, `asan-baseline`, `tsan-baseline` (new `build/tsan` tree), `memcheck-baseline`, `baseline-compare`.

**Design choices** (none deliberately crippling):
- the same modules, rates, heartbeat, report interval, restart policy, build flags and line formats as MP;
- hang recovery by abandonment and replacement, because a thread cannot be killed safely;
- a contained thread exit restarts only that thread;
- a process-fatal fault ends every thread, so recovery needs an external restarter (the harness, using the policy's backoff sequence).

**Results (host demonstration; 5 isolated trials per kind, one repeated run per kind).** Full tables: `YL626/evidence/s10-5-baseline/README.md`.
- *Steady state:* MP 0.41 % CPU in total against BL 0.33 %. **Corrected by review F1 (section 34):** the summed MP figure is uncertain by ±0.074 % (4 processes × 1 tick over 54 s) and BL by ±0.019 %, so the 0.074-point difference is NOT resolved. Summed RSS 9.3 MiB against 2.4 MiB, but private memory 488 KiB against 528 KiB. Descriptors 32 against 3. Sample-to-hub p99 latency 59–63 µs against 43–47 µs; BL maximum about 2 ms against MP 0.4 ms. Accounting exact on both sides.
- *Process-fatal light fault:*
  - MP: the reader restarted, valid again after 1.03 s; distance and the hub never interrupted.
  - BL: everything died. The external restart made light valid after 1.02 s, but distance had a 1.05 s outage and the hub state and session were lost.
- *Hang:* detection was equivalent (MP 2.1–2.9 s, BL 2.2–3.0 s; same heartbeat rule, random phase), and distance was never interrupted. BL leaves one abandoned thread per hang until it returns.
- *Contained thread exit (BL only):* detected in 0.1 ms, valid after 1.02 s, distance unaffected.
- *Repeated faults:* both followed the 2 s and 4 s backoff. BL crashes interrupted distance every time (outages 2.05 s and 4.05 s).

**Benefits and overheads of process isolation, as measured.**
- *Benefit:* fault containment for process-fatal faults. The unaffected sensor and hub state survive and no external restarter is needed.
- *Cost:* no CPU difference resolved at this tick resolution (0.41 % ± 0.074 vs 0.33 % ± 0.019; the earlier "about 22 % more CPU" was withdrawn after review F1); more descriptors; higher, though still sub-0.1 ms, p99 latency from IPC; and RSS that looks 4x larger only because shared pages are counted per process (private memory is similar).
- *Equivalent:* recovery from hangs and contained errors when the threaded design has a watchdog.

**Verification** (`YL626/evidence/s10-5-baseline/`):
- `make test-baseline`, `asan-baseline`, `tsan-baseline` and `memcheck-baseline` all pass (rc 0; the process tests require empty stderr);
- `make test-evaltools` 60 OK;
- the baseline sources compile at `-O2 -Werror`.

The first harness run is preserved: it found fault times in phase with the BL heartbeat, which is now fixed with a seeded jitter shared by both architectures. No application or supervisor suites were rerun; no production code changed.

**Limitations.**
- Host x86_64, not the Pi 3B+.
- Idle CPU only (no loaded condition).
- Few trials.
- Cooperative stall instead of a real uninterruptible hang.
- The BL restarter is Python.
- Hub faults are not compared.
- Latency excludes sensor conversion.
- Accounting across kills is inexact on both sides.

## 33. S10.6: diagnostic-accuracy evaluation harness (#41; host-only, SYNTHETIC)

**Status:** implemented host-side, uncommitted for review. It is the last planned hardware-independent implementation slice. No production code changed (`src/`, `include/` and `tests/` are untouched), and no threshold, controller family or definition was added to the registry.

**What it is** (`bench/accuracy/`, outside `src/`; method in `bench/accuracy/ACCURACY.md`):
- **`oc_accuracy.c`, the C driver.**
  - It renders each scenario with `tests/optic_synth.h` plus a distance stream and hub events, and feeds them in receive order to a fresh production `oc_dsess` with default configuration. It prints one raw `RES` or `ERR` line per scenario.
  - Its only fixture is the controller definition: the registry's SYNTHETIC_TEST rev 1 profile copied at run time, with an eight-code table so that varied patterns can be looked up. Its status is SYNTHETIC, so SIMULATED input only and never DIAGNOSED.
  - `--list-codes` prints the fixture. `--schedules` prints the exact LED intervals per scenario, for an emulator.
- **`accuracy.py`.**
  - `generate` writes the scenarios and, separately, the ground truth from a seed. The ground truth is fixed by the documented contracts, never by the decoder.
  - `report` scores the raw output and writes the summaries; raw files are never modified.
  - `run` generates, runs, reports, and records `run.json` and `SHA256SUMS`.
- **Ground truth.**
  - 137 determinate trials: MATCH 32–35, UNKNOWN 17–20 (depending on the seed), REJECT 85. They span 27 families covering every requested category.
  - 35 band-edge trials (EDGE): a deterministic sweep that is not scored for accuracy. Near a band edge, the correct pattern and a rejection are both safe; a wrong pattern is unsafe.
  - "Within" and "beyond" tolerance keep a 60 ms margin (three light periods) from every band edge.
- **Metrics.** Explicit numerator and denominator; failed, refused and no-result trials stay in the denominators; an empty denominator is undefined, not 0. The report gives:
  - accuracy, incorrect acceptance, wrong pattern, lookup error, false rejection, correct rejection and inconclusive;
  - pattern recognition separately from table lookup;
  - rejection reason and outcome agreement;
  - a confusion matrix;
  - tables by signal condition, positioning condition and family;
  - unsafe outputs over all trials.

  Controller-specific diagnosis verification is reported as NOT EVALUATED, 0 trials.
- **`LED_EMULATOR.md`.** The physical procedure, which is not run.
  - It keeps three evidence classes apart: synthetic, led-emulator and wheelchair.
  - Its candidate light source is an on-board Pi LED through the LED class; every property of it must be verified first.
  - It records the analysis gap: there is no replay input yet, and a definition policy for recorded input must be decided. The `oc_dsess` refusal of synthetic definitions for LIVE/REPLAYED input is kept.

**Results (seeds 370 and 371, `YL626/evidence/s10-6-accuracy/`).** These figures hold for these two seeds only. The 60-seed battery of review F2 (section 34) found 2 false rejections in 3120 expected accepts.
- *Determinate trials:* 137/137 conform for both seeds.
  - Incorrect acceptance 0/85; wrong pattern 0/52; false rejection 0/52; inconclusive 0/137.
  - Rejection reason in the expected set 85/85.
  - UNKNOWN_PATTERN observed 17 and 20, all expected.
  - DIAGNOSED observed 0.
- *Unsafe outputs:* 0/172 for each seed.
- *Band edge* (the main finding). The effective acceptance window is narrower than the nominal profile bands. With no noise and no jitter:
  - on time is accepted at 160–340 ms against a 100–400 ms band;
  - flash gap is accepted at 420–440 ms and rejected at 460 ms and above, against a 500 ms band maximum;
  - group gap is rejected at 940 ms and below and accepted at 960 ms, against a 900 ms band minimum.

  Every edge trial was either accepted with the correct pattern (8) or rejected (27); none produced a wrong pattern. Real controller profiles will need band limits that account for this margin of about 40–60 ms (conservative interval envelopes at a 20 ms sample period). This is recorded, not changed.
- *Decision time from request.* Accepts: p50 18.7 s and maximum 28.7 s (seed 370); p50 20.3 s and maximum 29.3 s (seed 371). Optical rejections that time out take the full 60 s capture. Per seed, 54 trials were decided at 60.2 s: 27 of the 85 expected rejections and all 27 edge rejections. That is a usability observation for the UI phase, not a defect.

**Verification (final code).**
- `make test-accuracy`, `asan-accuracy` (including the full 172-trial run under ASan/UBSan) and `memcheck-accuracy`: 23 tests OK, exit 0. The Valgrind run skips the end-to-end test.
- A separate Valgrind run of the full scenario set was clean, and its output was byte-identical to the plain run. That separate run was on the binary before `--schedules` was added, whose scenario path is unchanged.
- `-O2 -Werror` compile clean.
- A rerun of seed 370 reproduced `scenarios.txt`, `expected.jsonl` and `raw_results.txt` byte for byte.
- **Targeted mutants.**
  - M1–M3 and M5–M7 (scoring, integrity, wrong-pattern detection, drift, alternate cycle, empty denominators) were killed.
  - M4 (hub `gap` not reported) first survived: `oc_position` independently rejects the seq break, with reason POSITION or COVERAGE_GAP. The end-to-end test now also requires reason agreement, and M4 is killed on recheck.
  - M1–M7 ran before `--schedules` and the reason assertion were added. Only M4 was rechecked afterwards.

**Limitations.**
- Synthetic signals only: a square-wave LED, uniform noise, an exact 20 ms period, an ideal distance stream. No ALS-PT19 response time, flicker, reflections or VL6180X behaviour.
- The ground truth is the designer's reading of the contracts.
- Few trials per family.
- One timing profile; the fixture codes exercise lookup only.
- The positioning thresholds are `[MEASURE]` placeholders.
- Hub delivery is idealised, and the multiprocess path is not exercised.
- The stale_light reason set was widened (to include OPTICAL_SILENT) after an exploratory development run. It follows the documented deadline order, and the expected class was unchanged; this is disclosed in ACCURACY.md.
- `run.json` records a dirty tree (uncommitted S10.6 files).

**Not done (out of scope).** Emulator tooling, replay input, physical runs, the full regression, new controller families and threshold changes.

## 34. Fresh-context review of S10.5 and S10.6 and corrections (2026-12-03; host-only)

One independent fresh-context review covered 49bb8c3 (S10.5) and 292f885 (S10.6). It found **no blocker**. `src/` and `include/` are untouched by both slices. Raw corrections evidence: `YL626/evidence/s10-6-review/`. The committed evidence directories of S10.5 and S10.6 are left unchanged.

**Confirmed and corrected.**
- **F1, important, S10.5: CPU claim.** "About 22 % more CPU" was not supported. Summed tick counts are uncertain by one tick per process: MP ±0.074 % (4 processes, 54 s), BL ±0.019 %, against a difference of 0.074 points. The claim is withdrawn in section 32 and BASELINE.md. `baseline_compare.py` now reports `cpu_total_uncertainty_pct`, with a fail-first test.
- **F2, important, S10.6: false rejections beyond the two seeds.** The "0 false rejections" result holds for seeds 370 and 371 only.
  - A 60-seed battery (100–159) gave 8218/8220 scored trials as specified, 2 false rejections in 3120 expected accepts (both `timing_within`, 2/720), 0 incorrect acceptances in 5100 expected rejections and 0 unsafe outputs in 10320 trials.
  - Cause: the effective flash-gap minimum is about 220 ms (no-jitter sweep) against the nominal 150 ms, more than the generator's 60 ms "within tolerance" margin. Jittered dark gaps of 214–217 ms broke cycle agreement.
  - The harness scored these correctly. The claims are now scoped to their seeds, and the ground truth was not retuned.
  - The band-edge sweep does not cover the flash-gap minimum or the cycle-gap edges.
- **F3, minor, S10.6: duplicates hid unsafe lines.** A duplicate result line replaced the first, which could hide an unsafe line (the integrity problem was still reported, with exit 3). Every duplicate is now kept, and an unsafe one counts as unsafe; fail-first test.

**Documented.**
- **F4:** headline accuracy counts any rejection of an expected rejection as correct; reason agreement is reported separately.
- **F5:** "never interrupted" cannot see a gap inside one 1 s SAMPLAT interval.
- **F6:** a detached abandoned worker (after 16) could race queue destruction; not reachable with the injected faults; commented.
- **F7:** `rel_ms_x1000` renamed `rel_us`; no behaviour change.

**Found sound by the review.**
- *S10.5:*
  - `oc_bq` condvar and close/drain ordering;
  - worker ownership, join and free;
  - retired-instance rejection;
  - fault jitter shared between MP and BL;
  - isolated and repeated trials separated;
  - backoff never subtracted;
  - every MP/BL functional difference documented;
  - the S10.5 figures cross-checked against `summary.json` (latency, RSS/PSS/private, descriptors, recovery, accounting).
- *S10.6:*
  - ground truth independent of the decoder;
  - reproducibility;
  - denominators;
  - MISSING, ERR, NO_RESULT, DUPLICATE and OTHER never score as correct;
  - wrong pattern, lookup error and DIAGNOSED/UNVALIDATED always unsafe;
  - EDGE trials excluded from the rates;
  - SIMULATED provenance checked;
  - the `oc_dsess` LIVE gate (synthetic definitions refused for LIVE/REPLAYED; DIAGNOSED never for synthetic) not weakened;
  - C driver bounds and arithmetic.

**Verification (final code, targeted).**
- `test-accuracy` 24 OK; `asan-accuracy` 24 OK; `test-evaltools` 61 OK; `test-baseline` 7 OK.
- Fail-first logs for F1 and F3 against the committed code.
- The final binary reproduces seed 370 byte for byte, and the corrected scorer gives identical metrics.
- No mutation campaign and no application regression were run (as instructed). `memcheck-accuracy` and `tsan/memcheck-baseline` were not rerun: the C changes are a rename and a comment.

**Evaluation limitations recorded at S10 close.**
- **Results:** 274/274 scored synthetic trials matched across two seeds; 0 incorrect acceptances in 170 expected rejections; 0 unsafe outputs across 344 synthetic trials (and the battery above).
- **Constructed scenarios, not real-world accuracy:** these are software evaluation scenarios, not real-world diagnostic accuracy.
- **Margins:** the timing margins are specific to the synthetic profile and this sampling configuration.
- **Slow rejections:** some optical rejections take about 60 s.
- **Emulator scoring:** not implemented.
- **Definition policy:** synthetic controller definitions are not to be enabled for LIVE or REPLAYED production input to make evaluation easier.
- **Physical provenance:** the physical evaluation path must keep actual acquisition provenance and keep emulator measurements apart from wheelchair-controller measurements.
- **No controller-specific diagnosis has been validated.**

## 35. S10 close and transition to physical integration and final delivery (2026-12-03)

**Development phase closed.** Application stages S1–S9 and all six S10 integration-preparation slices are implemented host-side:
- S10.1: supervised UI and store;
- S10.2: data-plane end of stream;
- S10.3: Mechanism E instrumentation;
- S10.4: deployment and soak tooling;
- S10.5: threaded baseline;
- S10.6: accuracy harness.

Everything is SIMULATED or SYNTHETIC; nothing is hardware-verified. There is **no further general-purpose hardware-independent development phase**. Future work is limited to:
- physical hardware operation;
- integration compatibility;
- confirmed defects;
- missing graded evaluation requirements;
- final deployment and submission.

None of these has started.

**Final S10 commits** (branch `YL626-S10-integration`, pushed; the stack is never rebased or force-pushed):

| Slice | Commits |
|---|---|
| S10.1 | ab6627f |
| S10.2 | 11c413d, plus the F4a test fix 35bc65d |
| S10.3 | a94c42a |
| Review corrections C1–C5 | fe5a3b2 |
| S10.4 | 94e3dbb, plus the review fixes 5af8486 and dec2f7d |
| S10.5 | 49bb8c3 |
| S10.6 | 292f885 |
| S10.5/S10.6 review corrections | 5cf15f2 |

Docs, evidence and transcript snapshots are committed separately.

**PR status (2026-12-03).**
- #57 (S10) is a draft, based on #56. Its title and body cover S10.1–S10.6 and reference #42, #39, #43, #45 and #41 without closing keywords.
- Drafts #53–#56 (S6–S9) are open, with no reviews.
- Upstream dependencies #50 (S4, 48a89ae) and #52 (S5, 6e9a19e) are **open, with no reviews submitted**.
- #32 is merged (main b01ebb5).
- Nothing was merged, rebased or force-pushed.

**S10.5/S10.6 review.** Section 34: no blocker. F1 (CPU difference unresolved) and F2 (false rejections beyond the two seeds, caused by the effective flash-gap minimum) are corrected in the claims. F3 (duplicate scoring) is fixed in code. F4–F7 are documented.

**Final integration acceptance gate.** Recorded 2026-12-02, verbatim in section 27, **not satisfied**. Gate A was amended for Strategy B (section 36.1); the rest is unchanged. It is a future gate, not an authorization to integrate:
- A. Git replay after #50 and #52 merge.
- B. Compatibility review.
- C. Integrated verification with preserved evidence.
- D. Physical acceptance before freeze.
- E. Release; no graded 48 h soak before the integrated build passes acceptance review.

**Remaining physical integration requirements (gate D).**
- *Pi set-up and the sensor bus:*
  - Pi OS set-up per README;
  - I2C enabled;
  - VL6180X register readback and distance (mandatory before freeze);
  - ADS1115 and ALS-PT19 acquisition;
  - the shared I2C bus.
- *Display and buttons:* PiTFT display and button adapters. Overlays, GPIO mapping and permissions come only after hardware verification.
- *The application on the Pi:*
  - the supervised application and persistent store on the Pi;
  - deployment through `deploy/` and the systemd unit, with group membership verified on the Pi;
  - measured current draw before the battery is chosen.
- *Calibration and measurements:*
  - positioning and optical calibration (shroud geometry, gain, sampling rate);
  - start-up history scan, SD forced-sync latency and p99 UI service latency;
  - actual crash and hang recovery.
- *Controller:* controller documentation and timing validation. SHARK stays PROPOSED, and automatic LIVE diagnosis stays disabled until timing and calibration evidence supports it.

**Outstanding evaluation and submission requirements.**
- *Integration and Mechanism D:*
  - clean integration (gate A–C) after #50 and #52 merge;
  - Mechanism D evaluation and comparison (Kacper).
- *Mechanism E on the Pi:*
  - latency distributions, idle and loaded;
  - CPU and RSS/PSS;
  - fault injection;
  - the threaded-baseline comparison, with a resolved CPU difference.
- *Domain metric:* LED-emulator accuracy needs the emulator tooling, a replay input and a definition-policy decision (`bench/accuracy/LED_EMULATOR.md`). Synthetic definitions stay refused for LIVE and REPLAYED input.
- *Soak:* a LIVE rehearsal, then the graded 48 h soak.
- *Documents:*
  - EVALUATION.md;
  - README clean-Pi instructions;
  - each partner's PROMPTLOG.md and REFLECTION.md.
- *Process:*
  - Claude transcripts at every milestone;
  - at least 40 meaningful commits with substantial authorship from both partners;
  - partner reviews of the open PRs.

**Carry forward.**
- Section 34's evaluation limitations.
- The S10.5 limitations (BASELINE.md).
- The rehearsal limitations: 263 unaccounted samples, descriptor-count variation, undecided release optimisation flags, the preliminary 25 MB projection, unmeasured LIVE Pi write rates.
- Awaiting Kacper: the provisional result storage format, SHARK DOCUMENTED status, the optional BACK button, and review of the control-message byte layouts and restart-policy values.

## 36. Strategy B consolidation, Stage 1: `YL626-integration` (2026-12-06; host-only, SIMULATED)

**Scope.** Stage 1 of the Strategy B consolidation of S6–S10: create the integration branch, merge `main` into it, resolve the conflicts semantically, record the Stage 2 correction backlog. No Stage 2 correction is made here. Nothing is pushed, no PR is opened or closed, nothing is merged into `main`.

### 36.1 Acceptance-gate amendment (Strategy B, approved 2026-12-03)

The gate in section 27 is quoted verbatim there and is not edited. Strategy B amends **gate A only**:
- *Replaced:* "Create a clean integration branch from updated main" and "Replay S6–S10 in dependency order".
- *By:* create `YL626-integration` from the final S10 tip (`578bf69`) and merge the updated `main` into it with a normal merge commit. No replay, rebase, cherry-pick or force-push. The original S6–S10 branches and draft PRs #53–#57 stay unchanged and open until the one consolidated PR is reviewed and merged; their GitHub status is then verified, not assumed.
- *Unchanged:* every other gate A line. That includes inspecting the upstream changes, resolving conflicts semantically, preserving both partners' functionality and history, and comparing the result against the original stacked branch. Gates B–E are unchanged.
- *Why:* the S6–S10 commits were developed and verified on top of the dev-only merges (36.3). Replaying them onto a different base would create unverified commits that were never tested in that order, and it would rewrite history that is already published in #53–#57. A merge keeps every verified commit as it was, and the conflict resolution happens in one reviewable place.

### 36.2 Ancestry (verified 2026-12-06 after `git fetch`)

- `main` = `aaf7fec` (merge of #52; parents `6808888`, `15652ae`). `6808888` = merge of #50 (parents `2fab879`, `59bfa6b`). GitHub: #50 MERGED (merge commit `6808888`, head `59bfa6b`); #52 MERGED (merge commit `aaf7fec`, head `15652ae`). Both used "Create a merge commit", so the original PR heads and their full histories are ancestors of `main`.
- `48a89ae` (S4), `6e9a19e` (S5), `c9bf978` (#32 head the stack was verified against) and `b01ebb5` / `2eff020` (#32 as merged) are all ancestors of `main`.
- Stack: `48956d6` (S6, #53) < `7dfae97` (S7, #54) < `864c4a1` (S8, #55) < `e362d71` (S9, #56) < `578bf69` (S10, #57). Local and `origin` heads agree; all five drafts are OPEN.
- `merge-base(578bf69, main)` = `6e9a19e`. `main` has 21 commits not in S10, and S10 has 42 commits not in `main`.
- Upstream content not in S10: #32 review fixes `706e9f3`, `dbb2185`, `a312258`, `2eff020`; #58 `e72cf58`; #59 `d472c67`, `a6c7ae0`; #50 review corrections `56b64ce` and the merge resolutions `fdc1ee5` / `b1d7c4b`; #52 merge resolution `b61e060`; evidence and transcript commits.

### 36.3 The three development-only merge commits

| Commit | Parents | What it integrated |
|---|---|---|
| `f83e877` | `16afc6b` + `48a89ae` | S4 (#50) at its then head |
| `d0fb8ea` | `f83e877` + `6e9a19e` | S5 (#52) |
| `1072a5c` (`local/s6-base`) | `d0fb8ea` + `c9bf978` | Kacper's #32 at `c9bf978` (then unapproved; development only) |

S6 needed S4's `oc_role_hub.c`, S5's optical analysis and #32's `oc_position`, none of which was merged at the time. These merges built that base locally, and every S6–S10 commit was developed and verified on it. Strategy B keeps them because removing them would mean rewriting published history: the S6–S10 branches and drafts #53–#57 contain them. The merged parents are now all ancestors of `main`, so after this merge they add no content beyond `main`. What `main` changed after those heads (the #50 corrections, #32's review fixes) wins wherever S6–S10 did not touch the file; where S6–S10 did, the conflict was resolved by hand (36.4). None of these commits is approval of the work it merged; approval came only through the PR reviews of #50, #52 and #32.

### 36.4 Merge `main` → `YL626-integration`: conflicts and resolutions

The #53-only simulation predicted 2 conflicting files. Merging `main` into S10 actually conflicted in **5 files (8 hunks)**. Five other files changed on both sides and merged automatically (`CLAUDE.md`, `DESIGN.md`, `src/oc_role_supervisor.c`, `include/oc_role_supervisor.h`, `tests/test_ipc.c`); each was checked (36.5).

1. **`src/oc_role_hub.c` (2 hunks: `hub_counters`, `hub_state`).** #50's R1 introduced one storage-health predicate `hub_store_fault()`, but only over the bounded capture. S10 had a separate inline test that also covered its persistent diagnostic store (`h->store`, `--store-dir`). The resolution keeps the two owners separate:
   - `cap_store_fault()` is #50's `oc_capture_storage_fault()` (failed open, latched failure, close, reopen, read-back);
   - `diag_store_fault()` reports the persistent store when its `oc_store` state is FAILED (`last_errno`, else EIO). This is the same condition S10 used;
   - `hub_store_fault()` combines the two; it drives the STORE_FAILED bit and DEGRADED;
   - `note_store_failure()` is restricted to `cap_store_fault()`. #50's version would have dereferenced `h->cap == NULL` once `hub_store_fault()` covered the persistent store. That is a crash this resolution avoids. The persistent store keeps its own STORE_FAIL path (`store_service`).
   - `store_open` is shared by both owners. That is sound only because the parser makes `--capture-dir` and `--store-dir` mutually exclusive (one store per hub). #50's clear at capture finish applies to the capture store only. The persistent store stays open until shutdown, and the final STOPPING heartbeat is sent before `oc_store_close`.
   - *Superseded (historical description of the Stage 1 merge):* Stage 2A separated the two owners. `store_open` became the capture-only `cap_store_open`, the persistent store has its own latched `store_errno`, and the persistent store is now closed **before** the final STOPPING heartbeat. See 37.2 for the corrected storage ownership and semantics.
   - Diff check: the merged file differs from `56b64ce` applied to S10 only in these lines.
2. **`tests/test_supervisor.c` (1 hunk, the RUN list).** Union: #50's `e_capture_end_clears_store_ok` and `e_capture_open_failure_reports_failed`, plus S10's four `e_sui_*` scenarios. The rest of `56b64ce`'s test changes, including `e_reconcile_dropped_pipeline_sensor_storage` at `--capture-ms 5000`, merged automatically. The S10→merged diff is line-for-line `56b64ce`'s test diff.
3. **`Makefile` (2 hunks, the `test` and `asan` prerequisite lists).** S10's lists are a strict superset of `main`'s (they add `test-fusion test-diag test-ui test-lathist` and the `asan-*` equivalents). The merged Makefile is byte-identical to S10's.
4. **`docs/IMPLEMENTATION_NOTES.md` (2 hunks).** §9o comes from `main` (S10 had no §9o, so the numbers don't collide; S10's sections are 10–35). The status paragraph is rewritten: both sides still listed "hub integration of the S5 optical analysis" as not implemented, although S6.2 (section 15) does it.
5. **`README.md` (1 hunk, "Build and test").** Both sides were stale: S10 said there is no supervisor, and `main` said there is no analysis or UI. The paragraph now states what exists host-side and what does not (a verified profile, the PiTFT/GPIO backends, deployment). The one false sentence in the status block ("What does not exist on this branch: optical analysis … the UI") was corrected the same way. A full README audit is Stage 2 item 9.

### 36.5 Structural and semantic checks against both parents

- Every path in the merged tree is in one of three classes: equal to S10 (1246 paths), equal to `main` (128), or changed on both sides (9). Every S10 path that `main` did not change is verbatim, including S10.2's IPC fixes (`src/oc_ipc.c`, `src/oc_hub.c`), `oc_fusion`, `oc_dsess`, `oc_hub_ui`, `tools/soak`, `bench` and `deploy`.
- Byte-identical to `main`: `kacperm37/` (PROMPTLOG), `evidence/` (#59 Pi evidence, unedited), the #32 contracts (`oc_vl6180x`, `oc_position`, `oc_distance`, `distance_probe`, `m3_demo.sh`, `docs/vl6180x.md`, `fake_vl6180x.h`, and their tests), `oc_capture` and its tests (#50 R1), `oc_ctl_msg.h`, `tests/test_ipc_msg.c` (#58), and the #50/#52 evidence directories. S6–S10 never changed these files after `1072a5c`, so taking `main`'s version drops nothing from S6–S10.
- Merged automatically, changed on both sides, checked hunk by hunk:
  - `tests/test_ipc.c`: #58's `same_sample()` replaces both padded `memcmp`s, and no new padded `oc_sample` `memcmp` remains;
  - `src/oc_role_supervisor.c` and `include/oc_role_supervisor.h`: #50's R1/R2 comments and the neutral `storage=unknown` RECONCILED line;
  - `CLAUDE.md` and `DESIGN.md`: Kacper's approved decisions (byte layouts, STORE_OK meaning, provisional values, restarter deferral);
  - the docs above.
- Approved shared-interface decisions are preserved: control layouts and status bits, STORE_OK = health, not durability; DISTANCE_VALID = fresh OK measurement; the `oc_position` revised interface (Alan, 2026-12-03); and IO_ERR, approved by Kacper in the #52 review (the stale "PENDING" wording is Stage 2 item 9).
- The new transcripts `08b197d2…` and `7ee4c7e7…` come from `main` only (absent in S10).

### 36.6 Kacper's physical findings from the #52 review (provenance and limits)

Source: Kacper's APPROVED review of #52 (GitHub, 2026-12-07T01:58Z UTC). He decoded a **copy** of the LIVE store in `evidence/m3/pi-2026-12-03/openchair-capture/` (the originals' checksums are unchanged) and replayed it through `oc_pulse`, labelled REPLAYED. The data: 5 LIVE runs, 6,779 light samples, Pi 3B+, unsupervised, idle CPU, **no LED**. The figures below are his; this branch has not re-derived them.
- **median3:** supported by LIVE data, not only a policy choice. VL6180X ranging adds excess light counts: a median of +668 within 2 ms before range completion and +438 at 2–6 ms (card at about 49 mm), only +3 to +6 counts at about 60 mm. Replay with `median3 = false` gave 72 one-sample false PULSEs; with the default, 0. Keep median3 on, and note this in the header.
- **Polarity (S5 decision 9): confirmed.** Room light reads about 2,600 counts; covered, about 740–860.
- **Sampling timing (preliminary):** p50 dt 20.03 ms, p99 about 28.6 ms, max 31.4 ms, 0 seq gaps, 0 non-OK samples, `overruns=0`, `bp_drop=0`, so `max_dt_ns` = 60 ms had about 2× margin. Loaded CPU is unmeasured. About 1.5% of samples arrive 24–31 ms after the previous one.
- **Noise:** 0–3 counts in steady light with median3, so `min_contrast` = 200 sets the gate. A handheld run gave 62.
- **Negative control:** replaying all five streams gave 0 RISE / 0 PULSE.
- **Timestamps:** `t_mono_ns` is taken after the read, so a sample describes about 8 ms *before* its timestamp. The lag is constant and cancels in durations; add a header line about it.
- *Limits:* one session, one geometry set, no LED, no controller, no shroud, idle CPU only, unsupervised. This is not optical-diagnosis or calibration evidence, and `[MEASURE]` defaults stay `[MEASURE]`.

### 36.7 Hardware validation obligation: VL6180X infrared interference

median3 removes the interference only while one range overlaps at most one 20 ms light sample. With a dark or low-reflectivity target, ranging can take up to the 49 ms maximum convergence, which spans 2–3 light periods. The expected result is fail-safe (the flash falls outside the profile band, so the attempt ends in RETRY), but at the cost of successful readings. **Obligation (gate D):** measure this on the real controller with the shroud, across target reflectivity and distance. Kacper suggested two options: pause ranging during the optical window, or drop light samples that overlap a range. **Neither is adopted.** Pausing ranging, discarding overlapping light samples or changing optical filtering requires a separate reviewed design decision backed by measurements (DESIGN.md update, both partners).

### 36.8 Stage 2 correction backlog (mandatory before feature freeze)

1. **Fusion domain validation.** Every distance sample that reaches `oc_position_push` must pass the domain check. Today the identity-change path (`common_checks` → IDENTITY_CHANGED, `distance_checks` skipped) and the discontinuity-restart path (`distance_checks` returns DISCONTINUITY before the range check) both push an out-of-range OK sample. Since #32 `dbb2185`, the push fails with `-EDOM` in a branch commented "unreachable": the window resets, a capture in progress gets terminal reason DISCONTINUITY instead of the reason that actually applies, and `out_of_domain` is not counted. The outcome is safe (no candidate), but it is misreported and untested. Fix it and test both paths, keeping the correct terminal reason (identity-change rejection first, where applicable) and counting `out_of_domain`.
2. **Shutdown-time storage-failure reporting.** The supervisor skips `reconcile_hub` while stopping, so a STORE_FAIL lost during shutdown is never recovered from the heartbeat bit. `mark_degraded` ignores causes while stopping, so a run can end with `degraded=0` and `storage=failed`. Historical degradation must be reported truthfully. *New in this merge:* a failing persistent-store `oc_store_close` at hub shutdown (after the final STOPPING heartbeat) is logged as `STORE_CLOSE rc=` but never reported as STORE_FAIL.
3. **Distance hardware-health classifier (Kacper, `oc_distance`).** Integrate it when he delivers it. It is not in current `main`; do not take over his driver work.
4. **Separate the three properties** hardware health, measurement validity and diagnostic readiness: in heartbeat bits, SENSOR_FAIL/SENSOR_VALID, SYSTEM_STATE and the UI. *Related, found in this merge:* a failed persistent-store open (`--store-dir`) leaves storage `unknown`, while #50 R1 makes a failed capture-store open FAILED. Decide on parity.
5. **Soak readiness and recovery semantics** (#50 R2(e), F5): `complete` cannot be reached by an idle device with no target, or after a clean bounded capture. Valid-measurement recovery must not depend on a target being present.
6. **`e_hub_storage_recovers`:** tighten the assertions with ordered `line_from` checks (`flog_has` matches lines from other phases).
7. **`test_determinism` (`tests/test_flash.c:822`):** replace the `memcmp` of two independently built `oc_flash_result`s with field comparisons (the #58 lesson, Kacper's #52 review). Also audit the other `memcmp`s over independently produced structs: `tests/test_diag.c:404`, `tests/test_diag_fmt.c:96`, `tests/test_diag_store.c:105-192`, `tests/test_fusion.c:1122`, `tests/test_dsess.c:102`. Fix any that rely on padding.
8. **`test_multiproc` T3** depends on file descriptors inherited from the launching environment (VS Code leaks fd 103). Close fds ≥ 3 in each child before `exec`, or compare against the harness's own baseline.
9. **Stale documentation:**
   - §9n and CLAUDE.md say the hub does not call `oc_position`, but S6 fusion does (on the SIMULATED fusion-test path);
   - the README `test-position` row says `oc_position` "awaits Alan's review", but he approved it on 2026-12-03;
   - superseded OPEN_FAILED wording in §9o (open failure is FAILED);
   - IO_ERR is still marked PENDING in `oc_sample.h` and §13, but Kacper approved it in #52;
   - CLAUDE.md "Build and test" and `make soakcheck` "unavailable" no longer match S10;
   - review markers for decisions already approved;
   - the median3 / polarity / timestamp-lag header notes (36.6).
10. **The full integration acceptance gate** (amended gate A, then B and C): `make test`, `make asan`, `make memcheck`, full `memcheck-supervisor`, strict `-O2`, end-to-end application and recovery suites (`test-fusion-mp` including F4a, `test-ui-mp`, supervised UI/store), storage failure and recovery, and a focused fresh-context review, all on the final Stage 2 code.

### 36.9 Stage 1 verification (on the merged tree, before section 36 was written)

- Clean strict build (`make clean && make`, `-std=c23 -Wall -Wextra -Werror -pedantic`): passes.
- Strict `-O2 -Werror` compile of every `src/**.c`: passes (S10.2 fixed the old `oc_ipc.c` failure).
- `make test`: exit 0 in 3 min 21 s on code identical to merge commit `3833674` (the only later change was one wording edit in this file before commit). Every suite reports all passed, including `test_multiproc` 8/8, `test_multiproc_live` 6/6, `test_fusion`, `test_diag*`, `test_app`, `test_hub_ui` and `test_supervisor`, which ran #50's `e_capture_end_clears_store_ok` / `e_capture_open_failure_reports_failed` and S10's `e_sui_*` scenarios. Raw log: `YL626/evidence/integration-stage1/`.
- `git diff --check`: clean outside raw evidence (#59's i2cdetect output has trailing spaces and stays unedited).
- **Not run (deferred to after Stage 2, by instruction):** `make asan`, `make memcheck`, `memcheck-supervisor`, the dedicated multiprocess suites (`test-fusion-mp`, `test-ui-mp`, …), mutation, benchmark and soak campaigns. Nothing in this stage ran on the Pi.

## 37. Strategy B consolidation, Stage 2A: integrated corrections (2026-12-06; host-only, SIMULATED; UNCOMMITTED for review)

**Scope.** Stage 2A of the Strategy B consolidation on `YL626-integration` (base `9f3ba69`): backlog items 1, 2, part of 4, 6, 7, 8 and 9 of 36.8, as corrections A1–A7. Left unstaged and uncommitted for partner review. Nothing pushed, no PR opened or closed, nothing merged into `main`. Kacper's storage engine (`oc_store`), `oc_position`, `oc_distance`, the optical filtering, the ranging cadence and the IR mitigation are unchanged. Provisional timing and calibration values are kept. Stage 2B (37.8) is not started. Raw evidence: `YL626/evidence/integration-stage2a/`.

### 37.1 A1: fusion domain validation on every path into `oc_position_push`

- *Defect (36.8 item 1).* `distance_checks` returned DISCONTINUITY before the range check, and the identity-change path skipped it. An out-of-range OK sample was therefore pushed after the window reset. Since #32 `dbb2185`, `oc_position_push` rejects it with `-EDOM` in a branch commented "unreachable". `out_of_domain` was not counted, and a capture in progress got the wrong terminal reason.
- *Fix (`src/oc_fusion.c`, `include/oc_fusion.h`).*
  - `distance_checks` is split into `continuity_check()` and `out_of_domain()`.
  - The domain check runs on every sample that would reach the push: the ordinary path (no earlier rejection), and the restart paths (new instance or identity change, gap, timestamp backwards), in every state.
  - On a restart the window is still reset, but the out-of-range value is never pushed.
  - Each sample increments `out_of_domain` at most once.
  - Precedence is unchanged. An earlier reason (identity change, discontinuity) remains the terminal reason; OUT_OF_DOMAIN is the reason only when nothing earlier applied.
  - Checks 1–2 (timestamp, backlog) are not domain-checked, because they never push.
  - A terminal result stays frozen.
  - The push-failure branch is kept, now labelled "defensive only". `oc_position` keeps its own validation.
- *Tests (`tests/test_fusion.c`).* `test_out_of_domain_restart_paths` covers IDLE, ARMING, CAPTURING, CLOSING and terminal states for identity change, gap and timestamp-backwards. It asserts:
  - the counters (`identity_changes` or `discontinuities`, plus `out_of_domain`, exactly once);
  - the reason precedence;
  - the frozen result;
  - `X.f.pos.rejected == 0`, meaning no rejected push. The existing `test_out_of_domain` cases now assert this too.

### 37.2 A2: storage-health consistency (hub)

- `store_open` is renamed `cap_store_open`. It belongs to the bounded capture only. The persistent store's health is `h->store` plus the new latched `store_errno`. One hub has at most one of the two stores (the parser keeps them mutually exclusive), and neither can overwrite the other's state. #50's `oc_capture_storage_fault` / `cap_store_fault` is unchanged.
- `diag_store_fault()` returns the latched `store_errno` first, then a FAILED `oc_store` state.
- `hub_store_ok()` (the STORE_OK bit) requires no fault AND an open owning store. `h->cap` is dereferenced only when it is non-null.
- `note_diag_store_failure()`: once per hub instance it latches the first persistent-store failure and emits the CRIT `STORE_FAIL` line plus the STORE_FAIL ctl event with the real errno (EIO if it exceeds the wire range). Three sites call it:
  - the run-time tick (`store_service`);
  - a failed open (`store_errno = -rc`, e.g. 13);
  - the close at shutdown.
- The persistent store is now closed **before** the final STOPPING heartbeat. A close failure (`crc`) is latched and reported twice: as STORE_FAIL, and through the STORE_FAILED bit in that last heartbeat. A clean close leaves neither bit set, so it makes no claim and is not a failure.
- Unsaved results keep their behaviour: they are shown, marked unsaved, and sensing continues. `diag_report`'s `serr` is now the real store errno, not a fixed `-EIO`. With no store requested it is 0, which is not a failure. The UI shows STORE_FAILED for a requested store that failed to open.
- `emit_store_recover` wording now distinguishes the capture store ("capture cannot run") from the persistent store ("results are shown unsaved").

**Storage state, final semantics (host-verified).**

| Situation | Hub bits | Supervisor `storage` | DEGRADED | `STORAGE_FINAL status` |
|---|---|---|---|---|
| No store (`--capture-dir`/`--store-dir` absent) | none | n/a | no | n/a |
| Capture or persistent open failure | STORE_FAILED (+ STORE_FAIL, real errno) | failed | yes (`store_fail`) | failed |
| Store open and healthy | STORE_OK | ok | no | open (if the final heartbeat says so) |
| Bounded capture finished cleanly | none | unknown (neutral RECONCILED) | no | closed |
| Persistent store closed cleanly at shutdown | none in the final heartbeat | unknown (neutral, `phase=stopping`) | no | closed (= "no failure and nothing open" in the final heartbeat; the hub's `STORE_CLOSE rc=0` line is the close evidence) |
| Run-time failure, or close failure at shutdown | STORE_FAILED (+ STORE_FAIL) | failed: never cleared by the same hub instance or while stopping (a hub death resets it to unknown; a replacement hub's own evidence may then report ok; `degraded=` stays historical) | yes; while stopping `restart=none phase=stopping` | failed |
| Final heartbeat missing, storage not failed | — | last value | — | unconfirmed (never "closed") |
| Evidence stream at its `max_segments` cap: a result append returns `-EDQUOT` (added at Stage 2B, 38.5) | STORE_OK (unchanged: the store is open and not failed) | ok | no | closed (if the close succeeds) |

*`-EDQUOT` (Stage 2B, Kacper's PR #61 review item 3).* Capacity exhaustion is not a store failure. `oc_store` refuses the record before any I/O and stays OK; nothing is rotated or deleted, because evidence is protected. The hub latches no STORE_FAIL and claims no durability for the refused result. Every refused result is reported as `DIAGRESULT saved=0 store_err=-122` and shown `[UNSAVED] session only`. The hub writes one `STORE_CAPACITY` warning per hub instance on its run log (stdout) and counts refusals in `STORE_CLOSE … diag_quota=`. The control protocol has no capacity event, so the warning does not reach the supervisor's fallback log (38.9).

STORE_OK remains a health indication (approved #50 semantics), never a durability claim. Record durability is still only what the capture result (durable/uncertain) or the store's sync state reports.

### 37.3 A3: shutdown-time storage failure (PR #50 review F1)

- `reconcile_storage_stopping()` is new. While stopping, the current hub instance's authenticated heartbeats keep their identity checks (`on_ctl_msg`, unchanged) and are reconciled for **storage only**: no pipeline or sensor claim is revived, and nothing is restarted. A STOPPING-state heartbeat sets `hub_final_hb`. FAILED is never cleared while stopping (outside shutdown, only a hub death resets storage to unknown, as before), and a transition to unknown logs a neutral `RECONCILED … phase=stopping`. So a STORE_FAIL lost at shutdown is recovered from the STORE_FAILED bit in the final heartbeat.
- `storage_failed()` is new. On a transition into FAILED (from the event or the bit, in any phase, including startup and stopping) it sets FAILED and marks degraded once.
- `mark_degraded` while stopping still ignores expected exits, EOFs and closures. It accepts only `store_fail`, logging `restart=none phase=stopping`, so historical `degraded=` includes a genuine shutdown-time storage failure.
- The running `reconcile_hub` had the same gap: a lost STORE_FAIL changed `storage` without degrading. A FAILED transition now goes through `storage_failed()`.
- `STORAGE_FINAL storage=… status=n/a|failed|unconfirmed|open|closed final_heartbeat=0|1` is new. It is a separate critical line before SUPERVISOR_COUNTERS, because SUPERVISOR_STOP (about 437 bytes) has no room under `OC_FLOG_LINE_MAX` = 512. Missing final evidence is reported as `unconfirmed`, never as success. `closed` is a health summary (the final heartbeat claimed neither failure nor an open store), not proof of a durable close. The hub's exit status does NOT reflect a storage failure: a failed close still exits 0, as in the base. Operators and the soak verdict must read `STORAGE_FINAL` and `STORE_FAIL`, not the exit code.
- Test seams (existing patterns only; no new framework):
  - `OC_FAKE_DROP_EVENTS=6` drops STORE_FAIL in the proxy.
  - The new `OC_FAKE_DROP_STOPPING_HB=1` drops the hub's STOPPING heartbeats in `tests/ctl_fake_child.c`.
  - `--test-fsize-limit 1000000` with a pre-populated store of about 1.4 MiB produces a real EFBIG (27) on the close footer, because recovery keeps the newest segment active and it is larger than the limit.

### 37.4 A4: `e_hub_storage_recovers`

The checks are rewritten as ordered evidence for hub instance 3 and then instance 4. Instance 3 must show STORE_RECOVER, then `storage=ok`, then unknown (capture end). Then come its death, the spawn of instance 4, its STORE_RECOVER with `records_kept>0`, RECOVERED, `storage=ok`, then unknown. No `storage=ok` may appear between the death and instance 4's STORE_RECOVER, and there must be no STORE_FAIL. `--capture-ms` is 5000. A mutant that skips instance 4's STORE_OK passes the old test and fails the new one (37.7).

### 37.5 A5: comparisons of padded structs

`tests/same_fields.h` (test-only) adds field-by-field comparators for `oc_flash_result`, `oc_fusion_result`, `oc_diag_result`, `oc_flash_profile` and their members. Integer arrays are compared with `memcmp`.
- *Value equality of independently produced objects* uses the comparators:
  - `test_flash.c` `test_determinism`;
  - `test_fusion.c` `test_determinism`;
  - `test_diag.c`;
  - `test_diag_fmt.c` (round-trip);
  - `test_diag_store.c` (4 sites);
  - `test_dsess.c` (profile).
- *"Output left untouched" checks* keep `memcmp`, but against a byte snapshot taken with `memcpy` of the same object instead of a separately initialised struct: `test_pulse.c`, `test_flash.c`, `test_fusion.c` (3 sites), `test_diag.c`, `test_diag_fmt.c` and `test_dsess.c`.
- Legitimate byte and wire comparisons are untouched.
- A byte-flip analysis (`A5-01`) shows that every byte the comparators skip is padding.
- *Limit:* the padding failure could not be reproduced on x86-64 GCC (the objects happened to compare equal), so there is no fail-first evidence for A5. The fix is by construction (the #58 lesson).

### 37.6 A6: `test_multiproc` T3 and inherited descriptors

`tests/mp_harness.h` calls `close_range(3, ~0U, 0)` in the child just before `execv`, on the exec path only. The in-process `fn` path keeps the harness's descriptors, and the descriptors meant to be passed (0–2) are kept. Test-build requirement: `close_range` needs glibc ≥ 2.34 and Linux ≥ 5.9 (Pi OS Bookworm meets both; Bullseye's glibc does not). On an older system the harness would fail to build, or the child would exit 127, so it fails visibly and never silently. Production code keeps using `oc_fd_sys_close_range`, which has a fallback. T3's exact fd-count assertions stay strict: hub 7, light and distance 5. So a real descriptor leak in a role still fails T3, while one inherited from the launching environment (VS Code's fd 103) no longer does.

### 37.7 Fail-first evidence (raw files in `YL626/evidence/integration-stage2a/`)

| Item | Against | Result before the fix | After |
|---|---|---|---|
| A1 | unmodified `oc_fusion.c` (`9f3ba69`) | `A1-01`: counter and precedence failures plus `pos.rejected` failures on every restart path | `A1-02`: test_fusion all passed (plain, ASan, Valgrind) |
| A2/A3 new scenarios | unmodified hub and supervisor (`9f3ba69`), test-only changes | `A23-01`: 23 failed checks (open failure: no STORE_FAIL/errno 13, not degraded, no STORAGE_FINAL; close failure: no STORE_FAIL errno 27 after stop, no degraded `phase=stopping`; …) | all `e_store_*` pass |
| A3 checks added to existing scenarios | supervisor at `9f3ba69` | `A23-02`: `e_reconcile_dropped_store_fail` 2 failed (no DEGRADED, `degraded=0`); `e_capture_open_failure_reports_failed` 2 failed | pass |
| A4 | mutant (instance 4 never reports STORE_OK) | `A4-01`: old test passes the mutant; new test fails (lines 1235, 1249) | mutant reverted (`cmp`-verified) |
| A6 | unmodified `mp_harness.h`, extra inherited fd 103 | `A6-01`: T3 fails (hub 8, light 6, distance 6) | `A6-02`: 8/8 with and without the extra fd |
| A5 | — | not reproducible on x86-64 (37.5) | suites pass (`A5-02`) |

### 37.8 Stage 2B dependencies (not implemented here; clarified at Stage 2A acceptance, 2026-12-06)

- **Hardware health is governed by Kacper's distance hardware-health classifier (`oc_distance`).** The classifier decides hardware-health reporting: the distance reader's SENSOR_FAIL / SENSOR_OK events and reader health in the supervisor. A transient "no target" or out-of-range reading must not count as hardware failure (#50 R2). The interface needed is a per-sample or per-window verdict that separates hardware failure (NACK, timeout, IO_ERR, persistent RANGE_ERR) from measurement invalidity.
  - *Corrected at Stage 2B (Kacper's PR #61 review, item 1):* "persistent RANGE_ERR" above is wrong. A RANGE_ERR, persistent or not, is not by itself a hardware failure. The delivered contract (#62, `oc_distance_health`) is per sample, with no memory, debounce or strike rule. RANGE_ERR with a scene code (6–8, 11–15) is NO_RANGE: a working sensor without a usable range. Persistent NO_RANGE is healthy idle operation; the real VL6180X reports NO_CONVERGE (7) on every attempt with nothing in front of it. RANGE_ERR with code 1–5, 9 or 10, and NACK, TIMEOUT or IO_ERR, are FAULT. A sample the classifier rejects (`-EINVAL`) is never healthy. Stage 2B integrates exactly this rule (38.2).
- **Measurement validity keeps its semantics.** DISTANCE_VALID (hub heartbeat) and SENSOR_VALID keep their approved "fresh usable measurement" meaning (#50 R2, settled). The classifier does not redefine them, and the heartbeat layout is unchanged, so no new bit is assumed.
- **Diagnostic readiness remains separate, in fusion.** Placement, stability and capture validity are decided by `oc_fusion` / `oc_position`. They are neither a hardware-health nor a measurement-validity status (36.8 item 4).
- **Healthy idle operation must not require a distance target.** An idle device with nothing in front of the sensor is healthy: not degraded and not failed, and able to reach soak `complete` (36.8 item 5; #50 R2(e), F5). The same applies after a clean bounded capture (storage `unknown`).
- **Controlled valid-measurement recovery experiments keep their stronger evidence requirements.** Where an experiment claims recovery of *valid measurement* (not only process or hardware health), it must still show fresh valid samples after recovery, with a target present. Relaxing idle health must not weaken that evidence.
- **VL6180X IR interference (36.7): obligation unchanged.** No mitigation was adopted.

### 37.9 Limitations

- Host-only, SIMULATED. Nothing ran on the Pi; storage and shutdown behaviour on the SD card is unverified.
- There is no end-to-end test of a capture-mode store failure at shutdown. The capture store is closed by `finish_and_report` before shutdown, and its failures follow #50's tested path.
- A storage failure at startup now marks the run degraded (historical). This is intentional (a failure is evidence), but it changes the `degraded=` of runs that previously reported 0 with `storage=failed`.
- `STORAGE_FINAL` relies on the hub's final heartbeat reaching the supervisor. If it is lost, the status is `unconfirmed`: honest, but not diagnostic.
- A5 has no fail-first evidence on x86-64 (37.5).
- Verification here is targeted per subsystem (37.10), NOT the full acceptance campaign (36.8 item 10, gates B–C). The full `make asan`, `make memcheck`, full `memcheck-supervisor`, strict `-O2`, mutation and benchmark campaigns are deferred to after Stage 2B.

### 37.10 Verification (targeted, host-only; raw logs in `YL626/evidence/integration-stage2a/regression/`)

- **Regression batch** (`00-index.txt`, 33 targets, all exit 0) on the Stage 2A code before the review fix:
  - `make test`;
  - `test-capture`, `test-stress`, `test-fusion-mp` (incl. F4a), `test-ui-mp`;
  - ASan: fusion, optic, diag, multiproc, live, capture, fusion-mp, ui-mp;
  - ASan supervisor groups: `e_store_`, `e_capture_`, `e_hub_storage_recovers`, `e_reconcile_dropped_store_fail`, `e_orderly_shutdown`, `e_sui_store`;
  - Valgrind: fusion, optic, diag, capture, multiproc, live, fusion-mp, ui-mp, and the same six supervisor groups (children traced, no errors).
- **Independent focused review** (fresh context, read-only): no blocker or major findings. Six minor/nit findings:
  1. *Fixed:* `diag_store_fault` now fails closed (EIO) if `oc_store_status` fails on a live store. Today that status call fails only on NULL arguments.
  2. *Docs corrected:* FAILED is cleared by a hub death (37.2, 37.3).
  3. *Docs corrected:* `closed` is a health summary, not close proof.
  4. *Docs corrected:* the hub exit code does not reflect a storage failure.
  5. *Documented:* the `close_range` test-build requirement (37.6).
  6. *Accepted:* `check_no_rejected_push` reads `oc_position` internals. This is not vacuous, since the counter survives resets.
  - The reviewer also confirmed field-complete comparators and no dropped assertions. IO_ERR approval was re-checked verbatim in Kacper's PR #52 review.
- **Post-review re-checks on the final code** (index lines 30–37, all pass):
  - `make test`;
  - `asan-optic`;
  - ASan supervisor `e_store_`, `e_sui_store`, `e_capture_`;
  - Valgrind supervisor `e_store_`;
  - `test-ui-mp`;
  - strict `-O2 -Werror` compile of the three changed sources.
  - The A7 header edits are shown comment-only, with token streams identical to HEAD (`A7-01`).
- **Deferred** (37.9): full `make asan` / `make memcheck`, full `memcheck-supervisor`, strict `-O2` over all sources, mutation campaign, Pi runs.

### 37.11 Acceptance obligations carried forward (recorded at Stage 2A acceptance)

1. **STORAGE_FINAL in the soak verdict.** `tools/soak` must read `STORAGE_FINAL` and treat its outcomes differently:
   - confirmed healthy closure (`status=closed` or `open` with `final_heartbeat=1`, and no STORE_FAIL);
   - failure (`status=failed`), which fails the verdict;
   - unconfirmed evidence (`status=unconfirmed`), which must never pass as clean;
   - `n/a` when no store was configured.
2. **Exit status 0 alone is not successful storage finalization.** The hub exits 0 after a failed store close, so a verdict or an operator must use `STORAGE_FINAL` / `STORE_FAIL` / `STORE_CLOSE rc=` instead.
3. **`close_range` compatibility** of the test harness (37.6) must be verified on the actual Raspberry Pi OS installation (glibc ≥ 2.34, Linux ≥ 5.9) before the test suites are used as Pi evidence.
4. **Limitation preserved:** there is no end-to-end test of a capture-mode store failure at shutdown (37.9). It stays documented until a test covers it, and must not be claimed as covered.

### 37.12 Resume point and outstanding obligations (2026-12-06)

- **State.** `YL626-integration` = Stage 1 (`3833674`, docs `c901ae0`, evidence `52d578c`, transcript `9f3ba69`) plus Stage 2A, accepted by Alan on 2026-12-06: corrections `955d871`, evidence `b3791ff`, then these resume notes and the session transcript snapshot. Not pushed. No consolidated PR yet. Drafts #53–#57 are open and untouched. Nothing is merged into `main`.
- **Next, in order:**
  1. Stage 2B, once Kacper's distance hardware-health classifier is available (37.8; 36.8 items 3–5). Do not implement it independently.
  2. The full integration acceptance campaign on the final Stage 2 code (36.8 item 10; amended gate A, then B–C).
  3. The one consolidated PR (mapped to #53–#57, explaining the dev-only merges), reviewed by Kacper.
  4. Physical acceptance (gate D) and release (gate E).
- **Outstanding obligations:**
  - 37.11 items 1–4: STORAGE_FINAL in the soak verdict; exit 0 is not storage finalization; `close_range` on the Pi OS; the capture-mode shutdown-test limitation.
  - The VL6180X IR-interference measurement (36.7).
  - The supervisor's own restarter decision before the 48 h soak.
  - The Pi measurements still open: p99 UI service latency, start-up history scan, SD forced-sync latency, restart-policy values.
  - The remaining evaluation and submission items in section 35.

## 38. Strategy B consolidation, Stage 2B: health and soak integration (2026-12-06; host-only, SIMULATED; UNCOMMITTED for review)

**Scope.** Stage 2B on `YL626-integration`, resumed from `1faf9b0` (the PR #61 head Kacper reviewed). It covers B1–B4 of the Stage 2B brief and items 1–9 of Kacper's PR #61 review (38.8). B1 is committed as a merge. Everything else is left unstaged and uncommitted for review. Nothing is pushed. #61 is not merged. The graded soak and the Stage 3 acceptance campaign are not started. There was no physical access to the Pi, so nothing in this section is hardware evidence.

**Unchanged, by instruction:** the provisional optical and positioning thresholds; the ranging cadence; the optical filtering; `oc_store`; hardware pin mappings (none implemented); the control-message and heartbeat byte layouts; the serialized capture and result formats. Raw evidence: `YL626/evidence/integration-stage2b/`.

### 38.1 B1: merge of `main`

`a52a47d` merges `main` at `fd31c8d` (#60: M3 Pi evidence; #62: `oc_distance_health`) into `YL626-integration` with a normal merge (no rebase, no force-push). There were no conflicts, as in Kacper's trial merge. Kacper's classifier, its tests, the replay evidence (`kacperm37/evidence/distance-health-2026-12-06`) and his PROMPTLOG are preserved unchanged. With #62, `oc_position` reports RANGE_ERR codes 9 and 10 as FAULT, following the classifier. The Stage 2A corrections (section 37) are preserved: A1 domain validation, A2/A3 storage health and STORAGE_FINAL, A6.

### 38.2 B2: reader hardware health (`src/oc_role_reader.c`, `src/oc_light.c`)

Four properties are kept apart:

| Property | Decided by | Reported as |
|---|---|---|
| Hardware health | the reader, per sample, by the source's classifier | ctl SENSOR_FAIL / SENSOR_OK; heartbeat READY / DEGRADED; supervisor `reader_l` / `reader_d` |
| Pipeline availability | the hub (source connected, samples arriving) | PIPELINE_UP / DOWN; `pipeline_l` / `pipeline_d` |
| Measurement validity | the hub (fresh OK measurement) | LIGHT_VALID / DISTANCE_VALID; SENSOR_VALID; `valid_l` / `valid_d` (semantics unchanged) |
| Diagnostic readiness | `oc_fusion` / `oc_position` | capture acceptance or rejection (unchanged) |

- **Distance:** `oc_distance_health` exactly as delivered in #62. MEASURED and NO_RANGE are healthy. FAULT, and any sample the classifier rejects (`-EINVAL`), are failures. The rule is per sample, with no debounce or strike rule (item 1).
- **Light (item 2):** the new `oc_light_health` follows the same pattern. OK is MEASURED. SATURATED is SATURATED and healthy: a working ADC whose input is at full scale, for example under strong light, is not an ADC hardware failure. NACK, TIMEOUT and IO_ERR are FAULT. Anything else, or a sample that fails `oc_sample_validate` or is not a light sample, is `-EINVAL` and never healthy.
- **SENSOR_FAIL / SENSOR_OK** are now hardware-health transitions. The event layout is unchanged. The heartbeat state is READY only when the reader is connected and its latest sample is hardware-healthy.
- **What is preserved:**
  - Every sample is still sent to the hub.
  - `non_ok` still counts every non-OK sample. A new `hw_fault` counter (a subset of `non_ok`) is added to STAT and SUMMARY.
  - A SATURATED or RANGE_ERR sample is still not a valid measurement and still cannot enter a capture (optical rejection unchanged).
  - Provenance is unchanged.
- **Test seam `--sim-invalid-after-ms N`** (readers, SIMULATED only; refused together with `--live`): after N ms the simulated distance source gives RANGE_ERR with aux `0x71` (NO_CONVERGE, the real no-target signature), and the simulated light source gives SATURATED. Injected faults still take precedence. This is a test input only, not a calibration.

### 38.3 B2: supervisor service and health evidence (`src/oc_role_supervisor.c`)

- SYSTEM_STATE gains `reader_l=` / `reader_d=` (`down|starting|ok|failing`), and `service=ok|partial` at the end of the line. Existing tokens and their order are unchanged, so `storage=ok complete` still matches. `complete` keeps its meaning: hub ready, both pipelines up, both measurements valid, storage healthy.
- **service=ok** means hub READY, both readers `ok`, both pipelines up, and storage `ok`, or storage `unknown` only after this hub instance's own clean capture close. It does not require valid measurements. It is the healthy-idle condition (#50 R2(e)).
- **Reader `ok`** requires a READY heartbeat from the current instance with attempted (c0) greater than 0. Stale, missing or previous-instance evidence cannot establish current health:
  - a reader is `starting` until its own first classified sample;
  - a replacement starts again from `starting`;
  - DEGRADED gives `failing`;
  - a SENSOR_FAIL event from the live instance gives `failing` immediately.
- **Storage `unknown` after a close:** `storage_closed_inst` records the hub instance whose OK→unknown capture close was observed. A new hub instance, or `unknown` without an observed close, does not count.
- **Historical `degraded=` is unchanged.** `service=` is the current-readiness signal. Losses of service are written immediately; improvements are coalesced as before.
- **Log texts:** SENSOR_FAIL now says "(hardware fault)". SENSOR_OK says "hardware healthy again … (not a valid-measurement claim)".

### 38.4 B3: soak workload, readiness, verdict and `mech_e`

- **Workloads** (`tools/soak/ocsoak.py`, `--workload`):
  - `fixed-target` is the graded workload. It is the default and is required for `--mode graded`. A fixed physical target is in front of the VL6180X, so both measurements stay valid.
  - `no-target` is for rehearsals only.
  - An unknown workload is refused. A run whose meta declares no workload is held to `fixed-target`.
  - The graded LIVE workload is therefore unattended: device idle in its fixture, fixed target present, scheduled fault injection, no operator.
- **Readiness for fault injection** no longer depends on `complete`. It uses the workload's whole-word tokens: `service=ok valid_l=1 valid_d=1` (fixed-target) or `service=ok valid_l=1` (no-target), plus the existing settle window. A no-target device is ready for a no-target workload. A `complete` line without `service=ok` is not ready.
- **Recovery levels** (`soak_verdict.py`, `mech_e.analyze_trial`):
  - Service recovery is the first `service=ok` after the replacement's PIPELINE_UP and CHILD_READY; for a hub fault, after both readers' PIPELINE_UP.
  - Service recovery is always required in the soak.
  - Valid-measurement recovery is additionally required for every reader the workload expects valid: both for fixed-target, light only for no-target.
  - Rows report `recovery_level` (`service`, `valid+service`), `service_ms`, `valid_ms` and `missing`. A distance fault in a no-target rehearsal recovers at `service` level and is never reported as a valid-measurement recovery.
  - The `mech_e` default criterion for Mechanism E experiments is unchanged: valid-measurement recovery, with a target present. Service timing is an additional field (`require_service=False` by default).
- **storage_finalization** (new verdict check, project class; obligation 37.11 items 1–2; review item 4):
  - **PASS** needs both pieces of evidence: the supervisor's summary (`STORAGE_FINAL status=closed|open final_heartbeat=1`, exactly once) and the hub's direct evidence (`STORE_CLOSE rc=0 … inst=N` in `raw/supervisor.stdout` from the same hub instance N as STORAGE_FINAL; a close by an earlier instance, or without `inst=`, is not evidence, per review finding 1 in 38.10).
  - **FAIL:** `status=failed`, `storage=failed`, any STORE_FAIL, a non-zero `rc` on any STORE_CLOSE line (an earlier instance's failed close is not masked), `n/a` with a configured store, or more than one STORAGE_FINAL.
  - **INCOMPLETE:** STORAGE_FINAL missing, `unconfirmed`, `final_heartbeat=0`, or no `STORE_CLOSE rc=0` from the final hub instance.
  - Refused results (`diag_quota`) are reported in the check's detail; capacity exhaustion is not a failure (38.5).
  - Exit status 0 is never sufficient. Shutdown exit semantics are unchanged.
- **Preserved:** `graded_configuration` now also requires the fixed-target workload. Continuity, duration, build identity, fault-injection and raw-evidence requirements are unchanged. No criterion was relaxed to obtain a pass.

### 38.5 Evidence capacity, `-EDQUOT` (review item 3)

See the 37.2 table row and paragraph. `src/oc_role_hub.c`:
- When a result append returns `-EDQUOT`, the hub writes one critical `STORE_CAPACITY origin=… errno=122 stream=evidence` line per hub instance.
- `diag_quota=` in STORE_CLOSE counts the refused results.
- Each refused result stays `DIAGRESULT saved=0 store_err=-122`, shown `[UNSAVED]`.
- No STORE_FAIL is latched, and `oc_store` is not changed. Nothing is rotated or deleted.
- Test `e_store_evidence_full_warns_once`: the store is filled to its real cap, then two manual entries are made. It checks: two unsaved results, exactly one STORE_CAPACITY, no STORE_FAIL, `storage=ok`, `degraded=0`, `STORAGE_FINAL status=closed final_heartbeat=1`, `STORE_CLOSE rc=0 diag_quota=2`, and that the store directory did not shrink.

### 38.6 Emitter IDs and result format v1 (review item 5); smaller items

- **Format v1 approval recorded:** Kacper approved diag result format v1 in his PR #61 review; `include/oc_diag_fmt.h` STATUS updated.
- **Emitter IDs** are now defined once in `include/oc_emitter.h`. It depends only on `<stdint.h>`, so there is no circular include. `oc_capture_fmt.h` and `oc_diag_fmt.h` include it. Values 1–4 are unchanged, and `test_diag_fmt` pins them. Serialized formats and provenance contracts are unchanged.
- **Item 6:** §36.4's historical `store_open` description now points to 37.2.
- **Item 7:** `tests/test_flash.c` takes the frozen snapshot with `memcpy` before the bytewise compare. The other `memcmp` snapshots in the tests were inspected; they already use `memcpy`. No assertion changed.

### 38.7 Fail-first evidence

| Item | Against | Before the change | After |
|---|---|---|---|
| Health scenarios (`e_health_*`) | supervisor and readers at HEAD, new tests | `B2-01`: no-target (status 5) and saturation (status 2) reported as SENSOR_FAIL, the no-target run degraded; no `service=` token; no `hw_fault` counter | pass |
| Health from zero evidence | HEAD | `B2-01b`: SYSTEM_STATE showed `reader_l=ok` from a reader with zero attempted samples (the HEAD `reader_health` did not require evidence) | pass |
| Evidence-full warning | HEAD, corrected fixture | `B2-01b`: no STORE_CAPACITY, no `diag_quota` (the first fixture left room for small records, `B2-01`) | pass |
| Soak tools | `tools/soak` at HEAD | `B3-01`: 6 failures, 13 errors | 89 OK |
| `mech_e` service stage | `tools/eval` at HEAD | `B3-02`: 6 errors | 67 OK |
| Review finding 1, verdict | `soak_verdict.py` before the fix | `B3-03`: 3 failures, 1 error (stale-instance close, close without `inst=`, masked earlier failure, `diag_quota` detail) | 93 OK (`60`) |
| Review finding 1, hub | `e_store_clean_close` with the hub's old STORE_CLOSE format | `B2-02`: the `inst=` check fails (line 1488) | passes (same file, after the fix) |

Unit additions (`test_light` health, `test_backoff` invalid reading, `test_role_args` seam options, `test_diag_fmt` emitter pin) are new API tests with no prior implementation to fail against.

### 38.8 Kacper's independent PR #61 review (head `1faf9b0`), as received

- **Conclusions:** no blockers. A clean-worktree `make test` on Fedora passed. A6 passed with an inherited fd 103. A trial merge of `main` `fd31c8d` succeeded without conflicts and passed `make test`.
- **Items and where they are handled:**
  1. Correct 37.8 on RANGE_ERR: 37.8 and 38.2.
  2. Light SATURATED: 38.2.
  3. `-EDQUOT`: 37.2 and 38.5.
  4. STORAGE_FINAL in the verdict, and the summary kept distinct from direct evidence: 38.4.
  5. Format v1 and emitter IDs: 38.6.
  6. 36.4 cross-reference: 38.6.
  7. `test_flash` memcpy: 38.6.
  8. Pi storage-latency obligation: 38.11.
  9. This record.
- **Limits of the review, preserved:** it is not formal approval of #61. It does not cover the entire UI, the Python tooling or the sanitizer campaign.

### 38.9 Verification (targeted, host-only; raw logs in `YL626/evidence/integration-stage2b/regression/`)

- **Regression batch** (`00-index.txt` lines 01–52, then BATCH_DONE). It ran on the Stage 2B code BEFORE the review fix for finding 1, which touches one hub log format string, the verdict, the synth fixture and two tests. Results:
  - `make test`; `test-multiproc`, `test-capture`, `test-live`, `test-stress`, `test-ctl-child`, `test-fusion-mp` (including F4a), `test-ui-mp`; `test-soaktools` (89), `test-evaltools` (67). All exit 0.
  - ASan/UBSan: light, roles, optic, diag, distance, position, multiproc, live, capture, ctl-child, fusion-mp, ui-mp. All exit 0.
  - ASan supervisor groups: `e_health_` (6 scenarios), `e_store_` (6), `e_reconcile_`, `e_validity_`, `e_stale_validity`, `e_flapping_sensor`, `e_orderly_shutdown`, `e_reader_crash_recovers`, `e_hub_sigkill_recovers`, `e_supervised_pipeline`, `e_live_without_hardware`, `e_sui_store`. All exit 0. The 0–1 s groups were checked to have run their scenario.
  - Valgrind: light, optic, diag, multiproc, live, capture; supervisor `e_health_`, `e_store_evidence_full`, `e_reconcile_degraded_reader`, `e_flapping_sensor` (children traced). All exit 0.
  - `soak-smoke` (SIMULATED, about 3 min): exit 0. `git diff --check`: clean.
  - `50-strict-O2`: exit 1, a **command error**. The 7 changed `src/` files and the C tests compiled clean. `tests/test_supervisor.c` failed only because my command omitted the Makefile's `-DOPENCHAIR_BIN/-DKILLSEAM_BIN/-DFAKE_CHILD_BIN` defines (`#error … must be defined`). The raw file is kept. It was rerun correctly as `64`.
- Before the batch, the full plain `test_supervisor` (74 scenarios) passed on the Stage 2B C code (`sup-full-plain-pre.txt`).
- **Post-review re-checks on the final code** (index lines 60–66, all exit 0):
  - `test-soaktools` (93 tests);
  - `e_store_` plain, ASan and Valgrind (6 scenarios);
  - strict `-O2 -Werror -pedantic` over the 7 changed `src/` files and the changed C tests, with the defines;
  - `soak-smoke`, where `storage_finalization` PASSES with the instance-tied close;
  - `git diff --check`.
- **Not rerun after the review fix:** the full `make test`, the multiprocess suites and the other ASan/Valgrind groups. The fix changes no logic they exercise: one format string gains a trailing ` inst=%u`, and no C consumer parses STORE_CLOSE beyond `rc=` and `diag_quota=` substrings.

### 38.10 Independent focused review (fresh context, read-only)

The reviewer read the reader, light classifier, supervisor, hub, sim seam, `mech_e`, `ocsoak` and `soak_verdict` diffs and `oc_emitter.h`. It built and ran nothing, and it did not inspect the C tests or the docs. It found no blocker or major issue. All findings were PLAUSIBLE.

1. *Minor, fixed:* the direct close evidence was not tied to the final hub instance. The verdict took the last STORE_CLOSE line, which carried no identity. That allowed two failures:
   - a stale `rc=0` from an earlier instance could pass a final hub killed after its STOPPING heartbeat but before closing;
   - an earlier non-zero rc could be masked by a later clean close.

   Fix: the hub appends ` inst=N` to STORE_CLOSE. The verdict requires `rc=0` from the STORAGE_FINAL hub instance and FAILs on any non-zero rc. Fail-first in `B3-03` and `B2-02`. Appending a trailing token to a run-log line is not a control-protocol change.
2. *Minor, documented (not changed):* a light sensor stuck at the rail (OUT shorted to 3.3 V, or a railed floating ADC input) reports SATURATED, which is classified healthy, so `reader_l=ok` and `service=ok` can persist. This follows the brief and Kacper's item 2. It is acceptable only because measurement validity still rejects it: `valid_l=0`, no capture, and the graded fixed-target workload needs `valid_l=1` for readiness and recovery, so a graded run would not become ready. A no-target rehearsal would not notice. A long-run SATURATED indicator is a possible future addition that would need agreement (38.11).
3. *Nit, accepted:* `storage_closed_inst` can be set by an ordering race, when a STORE_OK event is processed before an older heartbeat without the bit. The next heartbeat restores `ok`. `storage_closed_inst` is used only while storage is `unknown` for the same READY instance, and the reviewer found no path to a false `service=ok`. Not hardened, to keep the corrective diff small; noted for Stage 3 review.
4. *Nit, fixed:* capacity exhaustion was invisible to the verdict. The `storage_finalization` detail now reports `diag_quota` (summed over STORE_CLOSE lines). It remains not a failure.
5. *Nit, documented:* reader `ok` and `service=ok` are only as fresh as the last heartbeat, and SYSTEM_STATE is written on change. A long-lived `service=ok` line is not a liveness statement; hangs are caught by the restart policy (HANG / NO_HEARTBEAT). Recovery analysis takes the first `service=ok` after the replacement's PIPELINE_UP and ready stage, so this cannot produce a false RECOVERED.

The reviewer also confirmed these points as correct:
- valid-measurement semantics are unchanged;
- the first-sample race is covered;
- stale or previous-instance evidence cannot establish health;
- `-EINVAL` is never healthy;
- `complete` is unchanged;
- the EDQUOT path does not latch;
- workload spoofing and `n/a` cases are handled;
- the `mech_e` default criterion is unchanged;
- the seam is refused with live input;
- emitter values are unchanged;
- no thresholds, cadence, filtering or pin mappings changed.

### 38.11 Limitations and carried obligations

- **Host-only, SIMULATED.** Nothing ran on the Pi. The no-target behaviour is tested with the simulated NO_CONVERGE signature, plus Kacper's LIVE replay of the 2026-12-03 Pi samples through `oc_distance_health` (#62). The integrated reader and supervisor path has not seen a real VL6180X or ADS1115.
- **STORE_CAPACITY** reaches only the hub's run log (stdout). The control protocol has no capacity event, so the warning is not in the supervisor's fallback log. The UI store status still shows `[OK]` while results show `[UNSAVED]`. Changing either needs a protocol or UI decision with Kacper.
- **SATURATED is hardware-healthy** (finding 2). The validity gate, not health, catches a railed sensor.
- **Freshness** (finding 5): reader health is only as fresh as the last heartbeat.
- **The graded workload needs a physical fixed target** in the fixture. Its geometry and distance are not yet chosen and depend on positioning calibration (gate D). The graded LIVE soak is not started and must not start before Stage 3 acceptance (gate E).
- **Not run here:** the full `make asan`, `make memcheck`, full `memcheck-supervisor`, strict `-O2` over all sources, the mutation campaign and benchmarks. These belong to the Stage 3 acceptance campaign, which is deferred.
- **Pi obligation (Kacper's item 8):** on the Pi, measure the store's forced-sync latency (`append_ns_max` and its distribution, not only the maximum) against the supervisor's hub heartbeat deadline. During storage operations, also inspect sample loss (the hub's lost-sequence counters) and UI responsiveness. This joins the open Pi measurements: SD forced-sync latency, p99 UI service latency, start-up history scan, restart-policy values.
- Carried unchanged:
  - 37.11 item 3 (`close_range` on the Pi OS) and item 4 (no end-to-end capture-mode shutdown store-failure test). Items 1–2 are now implemented (38.4).
  - The VL6180X IR-interference measurement (36.7).
  - The supervisor's own restarter decision before the 48 h soak.

### 38.12 Stage 2B provisional acceptance: confirmations (2026-12-06)

Alan provisionally accepted Stage 2B on the report and asked for these points to be confirmed and recorded before the commit. No further implementation defect was found. One regression test was added (item 2).

1. **Fixed target is a graded-soak workload decision only.** It is not a hardware-health or normal-operation requirement:
   - `fixed-target` exists only in `tools/soak` (`ocsoak.WORKLOADS`, `graded_configuration`).
   - Nothing in the C system requires a target.
   - Persistent NO_RANGE is healthy and non-degraded operation. `e_health_no_target_is_healthy` checks `service=ok`, `reader_d=ok`, no SENSOR_FAIL, no DEGRADED event and `degraded=0` at SUPERVISOR_STOP.
   - The fixed target exists so that the graded soak can show valid-measurement recovery of both readers.
2. **No-target rehearsals relax distance validity only.**
   - `WORKLOADS["no-target"]` keeps `expect_valid=("light",)`, and its readiness tokens include `valid_l=1`.
   - A light fault in a no-target rehearsal still requires a valid light measurement after recovery. Service alone is not recovery.
   - New test `test_no_target_still_requires_valid_light_recovery`: when the replacement's SENSOR_VALID is dropped, it expects NOT_RECOVERED with `missing` containing `valid` and not `service`, `all_planned_faults` FAIL, and no REHEARSAL-PASS. It passes on the real code and fails on a mutant with `expect_valid=()` (`B3-04`).
   - Evidence rows keep the two levels apart: `recovery_level` is `service` or `valid+service`, with separate `service_ms` and `valid_ms`. A distance fault in a no-target rehearsal is reported at `service` level, never as valid-measurement recovery.
3. **`-EDQUOT` means evidence capacity exhaustion, not failed storage hardware.**
   - The store is open and healthy, and has refused a record at its `max_segments` cap before any I/O (37.2, 38.5).
   - Refused results stay visibly `[UNSAVED]` (`DIAGRESULT saved=0 store_err=-122`). The verdict reports the refused-result count (`storage_finalization` detail `diag_quota`).
   - Limitation accepted as is, with no protocol change and no UI redesign: the warning reaches only the hub's run log, and the UI store status reads `[OK]` beside unsaved results.
4. **Summary and direct evidence stay distinct.**
   - The supervisor's STORAGE_FINAL is a health summary from the final hub heartbeat.
   - The matching final hub's `STORE_CLOSE rc=0 … inst=N` is direct close evidence.
   - Both are required, and they must name the same hub instance.
   - Regression tests kept: `test_close_from_an_earlier_hub_instance_is_not_evidence`, `test_close_without_instance_is_not_evidence`, `test_earlier_failed_close_is_not_masked`, `test_refused_results_are_surfaced`, and the C check in `e_store_clean_close`.
5. **Verification status.**
   - The final targeted checks passed on the final code (38.9, index lines 60–66).
   - The full `make test` and the multiprocess campaigns (index lines 01–52) predate the review fix for finding 1. They will be rerun on the committed Stage 2B code during Stage 3.
   - After the item 2 test, `test-soaktools` was rerun (index line 67).
6. **Pi environment, as reported by Alan** (2026-12-06; not inspected by Claude; no project code has run there):

   | Item | Value |
   |---|---|
   | OS | Debian 13.7 "Trixie", aarch64 |
   | Kernel | Linux 6.18.50+rpt-rpi-v8 |
   | Compiler | GCC 14.2.0 |
   | C library | glibc 2.41 |
   | Device nodes | `/dev/i2c-1`, `/dev/gpiochip0`, `/dev/gpiochip1`; `/dev/fb0` and `/dev/dri/card0` present |
   | Free storage | about 25 GB |

   - **Display:** which node, if any, drives the PiTFT is NOT verified. No overlay, framebuffer or GPIO mapping is assumed from this list.
   - **`close_range` (37.11 item 3):** glibc 2.41 (≥ 2.34) and Linux 6.18 (≥ 5.9) support it. Actual execution of the test harness on the Pi is unverified, so the obligation stays open until the suites run there.
   - **Build:** GCC 14.2 accepts `-std=c23`, but the project has not been built on the Pi yet.

### 38.13 Resume point (2026-12-06)

- **State.** `YL626-integration` = `1faf9b0` (the PR #61 head) + merge `a52a47d` (B1) + the Stage 2B commits: implementation, tests and docs; raw evidence; session transcript. Not pushed. #61 is not merged. Drafts #53–#57 are closed as superseded.
- **Next: Stage 2C.** Its scope will be set by Alan. Then the Stage 3 acceptance campaign (gates B–C), which includes rerunning the full `make test` and the multiprocess, ASan and Valgrind campaigns on the committed code (38.12 item 5). After that come physical acceptance (gate D) and release and the graded soak (gate E).
- **Not authorized without approval:** pushing, updating or merging #61, the full acceptance campaign, calibration-threshold changes, the physical UI, and the soak.
- **Carried obligations:** see 38.11, plus `close_range` on the Pi (38.12 item 6).

## 39. Stage 2C: physical PiTFT UI and soak preparation (2026-12-07)

The 38.13 resume point is historical: Stage 2B was committed and pushed to #61 (`310bcd5`, `7a9e33f`, `435622c`).

### 39.1 Implementation

| Area | Change |
|---|---|
| `src/ui/oc_fbdev.c`, `include/oc_fbdev.h` | Linux fbdev backend for `oc_disp`. It validates `FBIOGET_V/FSCREENINFO`: 16 bpp TRUECOLOR, channel bitfields taken from the driver (not hard-coded RGB565), visible area inside the virtual area, `line_length` and `smem_len`. It renders with the public-domain font8x8 (`docs/third_party.md`) and writes dirty rows with `pwrite` (no mmap). On open it re-applies the mode (`FBIOPUT_VSCREENINFO` with `FB_ACTIVATE_NOW\|FORCE`) and unblanks (39.3). |
| `src/ui/oc_gpio_btn.c`, `include/oc_gpio_btn.h` | Button levels from the Linux GPIO uAPI v2 (the ABI libgpiod wraps; no link dependency, so the host, ASan and Valgrind builds are unchanged). Edge events are clamped into oc_input's time order, then the current values (`GET_VALUES`) are fed at `now` as the authoritative level. Debounce, held-at-start and no-repeat stay in `oc_input` (30 ms physical default). The mapping comes only from `--ui-gpio`. |
| `oc_input` | Read-only `oc_input_settle_deadline` so the hub wakes when a press settles. |
| `oc_hub_ui` | `PITFT`/`PITFT3` modes on the same `oc_app`. A GPIO error is an input failure and an fbdev error a display failure; either gives `UI_FAIL` with the UI headless while sensing and storage continue. |
| Roles, supervisor | `--ui pitft\|pitft3 --ui-fb DEV --ui-gpio SPEC`. SPEC is validated at parse time, BACK must be present with `pitft` and absent with `pitft3`, and both are forwarded to every hub instance. `UI_DEVICES` logs the layout, `activate_rc`, `unblank_rc` and the mapping. `UISTAT` now reports `ui=`/`origin=` instead of a hard-coded `host_only=1`. |
| Deploy | The launcher passes `OC_UI_FB`/`OC_UI_GPIO` for `pitft*`. The service now has `SupplementaryGroups=i2c gpio video`, from the observed device ownership. |
| Soak | A graded run refuses `cli`/`cli3` and needs `OC_UI_FB` and `OC_UI_GPIO`. New `physical_ui` verdict check: `UI_START mode=pitft*` for every hub instance and no `UI_FAIL`, else FAIL or INCOMPLETE. New `--expected-rate-basis measured\|upper-bound` (graded: required), recorded in `run.json`. |
| Tools | `tools/pitft_probe.c` (`make probe-pitft`): `info`, `draw` and `buttons` for bring-up. |

### 39.2 Physical evidence (Pi; reported by Alan; raw files on the Pi, to be imported)

- **Framebuffer.** `fb1` = `ili9341drmfb`, 320x240 visible and virtual, 16 bpp, RGB565 (red 11/5, green 5/6, blue 0/5), `line_length` 640, `smem_len` 155648, offsets 0, `FBLAYOUT rc=0`. Device access as `openchair` without sudo: `ACCESS_OK`.
- **Buttons.** `gpiochip0` offsets 17, 22, 23, 27, left to right. They idle `active` (high) with pull-up; a press is a falling edge. Mapping: UP=17, DOWN=22, ENTER=23, BACK=27, active-low, pull-up; mode `pitft`.
- **Integrated UI.** LIVE, supervised: checklist 9/9 (menu, UP, DOWN, ENTER, BACK, SHARK selection, manual lookup, `MANUAL ENTRY` + `Saved.`, History). Automatic LIVE diagnosis stays disabled, and SHARK stays PROPOSED.
- **Not yet supplied as raw files:** the `pitft_probe buttons` output, the integrated-run logs, the code chosen, and readback after restart.

### 39.3 Display activation finding

After boot the SPI connector was `disabled` (`/sys/class/drm/card0-SPI-1/enabled`) and the panel stayed white, although `pwrite` and a direct `os.write` of 153600 bytes succeeded. The console sits on `fb0` (HDMI), so nothing performed the initial mode set on `fb1`. Alan's troubleshooting made it work. The exact command is not recorded (`fb1/blank`, or `con2fbmap 2 1` plus `chvt 2`). Mapping the console onto fb1 is not acceptable for the soak: it draws over the UI and can blank it. Fix: `oc_fbdev_open` re-applies the mode and unblanks on every hub start. **Host-tested only; to be confirmed after a cold boot on the released build** (connector `disabled` before, `enabled` after, `activate_rc=0`).

### 39.4 Decisions and approved deviations (Alan, 2026-12-07)

1. **Outer restarter (final).** Nothing restarts the supervisor during the graded soak. `ocsoak` launches it directly through the launcher and systemd is not involved. A supervisor restart ends continuity. Child recovery stays with the C supervisor.
2. **Pre-soak one-hour LIVE rehearsal removed** from the schedule. This is an APPROVED DEVIATION, not a completed or passing rehearsal. CLAUDE.md asks for shorter soak tests well before the final run. Existing shorter runs: the host SIMULATED one-hour rehearsal (31), the Pi 60 s LIVE runs, and the Pi interactive UI runs. A 10-minute LIVE runner smoke on the Pi is recommended (39.6).
3. **`--expected-bytes-per-hour`** for the graded run is an upper-bound estimate (`--expected-rate-basis upper-bound`), not a measurement. Basis: 514 kB/h measured in the host SIMULATED rehearsal at the same 60 s reporting intervals (31), with margin. The value only drives disk warnings; the hard guard is the 1 GiB free-space reserve. The real LIVE rate is measured by the runner's DISK records during the soak.
4. **Deferred, not passed:** the mutation-verification campaign and the additional F4a Valgrind regression, until after the soak starts. Also deferred: the independent review (stopped at Alan's request), the ordinary systemd install, and #51 (the existing guidance already says "saturated", "weak contrast" and "noisy").
5. **Ownership.** No change to Kacper's storage, position or distance code.

### 39.5 Host verification (raw logs in `YL626/evidence/integration-stage2c/`)

See the `README.md` index there. It records exact commands and exit statuses, including the ASan `test_supervisor` timeout and its rerun, and the launcher-lock test race and its fix.

### 39.6 Limitations

- All adapter tests are host-only: a memfd stands in for the framebuffer and a fake seam for GPIO. Physical claims rest only on 39.2.
- The display activation fix is unconfirmed on the panel.
- `pitft_probe buttons` debounce, bounce and long-hold output not yet supplied raw.
- No rehearsal of the runner on the Pi: pidfd injection, monitor and disk guard have not run there.
- UI service latency on the Pi (`UISTAT svc_hist`) is not yet measured.

### 39.7 Release, runner smoke and evaluator hotfix (2026-12-07)

- **Application release.** Merge `dbec8f546b90c47b5dce30cc88bc59e1a8d39d79` (PR #61). Built on the Pi in a clean worktree, BUILDINFO `dirty=0`.
- **Release smoke on the Pi, reported by Alan.**
  - `activate_rc=0 unblank_rc=0` after a cold boot.
  - Physical UI started.
  - History readback after reboot: 2 valid records, 0 invalid.
  - `service=ok`, both sensors valid.
  - After a hub SIGKILL, service and both valid readings came back in about 3.904 s; the replacement hub started the UI with no `UI_FAIL`.
  - `exit=0`, `STORE_CLOSE rc=0 inst=4` matches `STORAGE_FINAL status=closed final_heartbeat=1 inst=4`.
- **12-minute LIVE runner smoke** (`/home/openchair/ocs-runs/s1` on the Pi).
  - Original verdict: REHEARSAL-FAIL. Course requirements PASS; every check passed except `all_planned_faults`.
  - That failure was f1 (light crash), INCONSISTENT with reason `order_valid_before_ready`. f2, f3 and f4 were RECOVERED.
  - Measured growth: 670,815.6 bytes/h, LIVE.
- **Evaluator hotfix** (`tools/eval/mech_e.py`, tooling only; the release binary and runner are unchanged).
  - The cause was in the evaluator. `CHILD_READY` (the replacement's own READY heartbeat) and `SENSOR_VALID` (the hub's identity-checked event for that instance's first OK sample) travel on independent control channels, so their order is not guaranteed.
  - Change 1: the ready-before-valid order rule is removed.
  - Change 2: the replacement must now always reach `CHILD_READY` to count as recovered.
  - Unchanged: detection before the replacement's spawn and every stage after it, current-instance identity, degradation, valid-measurement recovery and service recovery.
  - Fail-first and post-fix logs: `YL626/evidence/integration-stage2c/16-18`. The original `derived/` of s1 is preserved on the Pi as `derived.orig-REHEARSAL-FAIL` before re-evaluation.
- **`memcheck-supervisor` on `dbec8f5`, run alone.**
  - 0 Valgrind errors reported in every child log.
  - The suite **exited 2 (FAILED)** on two checks in `e_replacement_startup_failures`. Under Valgrind the fake child missed the unscaled 500 ms grace, so the supervisor killed it as NO_HEARTBEAT instead of NOT_READY. This is a timing artifact; it is not counted as a pass.
- **Graded-run reproducibility.** The application is `dbec8f5`; the verdict tooling is the hotfix merge on `main` (recorded in the PR and in the verdict output's checkout).
