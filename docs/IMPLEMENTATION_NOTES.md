# OpenChair Implementation Notes

Supplement to `DESIGN.md`. `DESIGN.md` is authoritative; if the two disagree, `DESIGN.md` wins and this file is corrected. These notes hold low-level detail removed from the design document. Everything here is **[REVIEW]**: the architecture is team-agreed, but byte-level and API-level details await technical review by the owning and consuming partner. **Implementation status.** Host-tested on Linux with SIMULATED inputs: the sample codec (S1), the ADS1115 light reader (S2, against a fake I2C bus), the IPC control codec and transport (S3A), and the hub receiver and per-source state machine (S3B), and a three-process SIMULATED run of hub plus two reader roles over real sockets (S3C, section 9a), and the SIMULATED hub-to-`oc_store` capture (M3-A, section 9b). The VL6180X reader and its adapter (host-tested against a fake sensor), and the LIVE input backends for both readers (M3-B, section 9c; host-tested against fakes only). Not implemented: the supervisor and control channel, storage integration beyond the M3-A capture, hub integration of the S5 optical analysis (sections 11-12; host-tested, synthetic only), the UI, and the assembled application. Nothing here has been measured or verified on the Raspberry Pi hardware; passing host tests shows logic only. **[MEASURE]** marks values that need hardware data.

## 1. oc_sample wire format

Raw counts only; derived values are never sent. A sample is 24 bytes, little-endian, produced and parsed by explicit encode/decode functions (never a struct `memcpy`) with a compile-time size assertion:

| Offset | Size | Field | Notes |
|---|---|---|---|
| 0 | 8 | `t_mono_ns` | `CLOCK_MONOTONIC` when the I2C read returns. The ADS1115 conversion finished earlier; the offset is bounded by the data rate **[MEASURE]** |
| 8 | 4 | `seq` | Per source and instance, from 0, +1 per sample attempt |
| 12 | 1 | `source` | 1 LIGHT, 2 DISTANCE |
| 13 | 1 | `origin` | 1 LIVE, 2 SIMULATED, 3 REPLAYED |
| 14 | 1 | `status` | 1 OK, 2 SATURATED, 3 NACK, 4 TIMEOUT, 5 RANGE_ERR, 6 STALE, 7 IO_ERR (**pending: awaiting Kacper's approval**) |
| 15 | 1 | reserved | Must be 0 |
| 16 | 4 | `value` | i32: signed ADC counts, or millimetres. 0 when `status` is not OK |
| 20 | 4 | `aux` | u32: ADS1115 config word, or raw VL6180X status code **[MEASURE]** |

Every IPC message has a 4-byte envelope: version u8, type u8, payload length u16. Types: HELLO, HELLO_ACK, HELLO_REJECT, SAMPLE, BYE. A SAMPLE message is 28 bytes. **Status 7, IO_ERR (S2, issue #14; shared change awaiting Kacper's approval).** A read failed for a reason that is neither a NACK nor a timeout (EIO, EBUSY, arbitration loss, config readback mismatch). Values 1-6 are unchanged. `OC_PROTO_VERSION` stays 1 during this development phase, so a decoder built without IO_ERR support rejects status 7 as malformed (`-EBADMSG`) and is incompatible with this sender; all builds must be updated together. A version bump is a team decision to revisit before any release or soak. As with every non-OK status, `value` must be 0.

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

**Authorization.** The supervisor runs in another process, so it will send the hub an authorization *command* over the control channel (not defined yet); the hub process then calls `oc_hub_authorize(source, instance)` locally. A HELLO is accepted only if its instance equals the authorized one (otherwise STALE_INSTANCE, whether lower or higher); an unauthorized source answers NOT_READY. Authorizing the same instance again is a no-op, a lower one than any authorized before is `-ESTALE`, instance 0 is valid. The tracker is reset only when the first HELLO of a new instance is ACKed (`generation` + 1); until then the old history stays readable.

**HELLO check order.** `oc_ipc_hello_check` (peer, session, source, origin), NOT_READY, STALE_INSTANCE, DUPLICATE_SOURCE, then ACK. Duplicate resolution is bounded: the incumbent connection is serviced only within its own remaining per-step budget; if it is then conclusively closed the newcomer is admitted, otherwise it is rejected with DUPLICATE_SOURCE and retries later. REJECT `detail` stays 0.

**Sequence accounting (per source and instance).** Sequence numbers count every sample *attempt*, so a failed acquisition arrives as a sample with a non-OK status and consumes its number; a sample the reader could not transmit leaves a gap. Comparisons use modular u32 distance `d = seq - (last + 1)`: `d = 0` in order; `0 < d < 2^31` GAP (accepted, `d` numbers added to `lost`); `seq == last` DUPLICATE; anything else behind REGRESSION. Rejected samples are counted and change nothing else. A first sample with a nonzero seq makes that many numbers `unobserved_prefix`, which is not confirmed loss (a restarted hub meets a running reader). A u64 `logical_last` extends the position across wraps so that `accepted + lost + unobserved_prefix == logical_last + 1` always holds.

**Timestamps.** For accepted samples only, a `t_mono_ns` smaller than the previous accepted sample's is flagged (`ts_backwards` in the callback, counted per instance); the sample is not altered or rejected and is not a strike. Equal values are not backward. The state resets with a new instance and survives a same-instance reconnect (`CLOCK_MONOTONIC` is system-wide). Analysis must reject any capture during which `lost`, `ts_backwards` or the generation changed.

**Abuse score.** Per connection: +1 for a malformed or oversized datagram, a sample whose source or origin differs from the HELLO, a duplicate or regressed seq, or a message type not allowed in the state; -1 (floor 0) per 64 valid datagrams; at 8 the hub sends BYE(ERROR) and closes. A gap, a non-OK status or a backward timestamp is never a strike. An unsupported version closes the connection at once with no reply.

**Scheduling.** Single-threaded `poll`. Each step reads at most `batch` datagrams per connection, starting at a rotating slot, so a noisy reader delays another by at most one batch; POLLHUP does not lift the budget, and for EOF/reset every queued datagram is read and delivered before SOURCE_DOWN (not for SUPERSEDED, SHUTDOWN, ABUSE, or data queued behind a BYE, which are discarded unread). ACTIVE means a valid connection, not that usable data is flowing: a reader restarted without a new instance has its samples rejected as regressions and is cut off after 8 strikes; `seq.regressions` and ABUSE closes are the evidence. A hub with no source authorized is not reported degraded. At most 4 connections wait for HELLO (each for `hello_timeout_ms`) and 2 are active; further connections are accepted and closed at once (shed). Callbacks run inside the hub's calls, may not call back into it (`-EDEADLK`), and are the only way samples leave: the hub keeps no queue and issues no diagnostic result.

## 4. Descriptor handling across fork and exec

- The supervisor opens every descriptor with `CLOEXEC`/`O_CLOEXEC`.
- For each child it creates a control `socketpair(AF_UNIX, SOCK_SEQPACKET|SOCK_CLOEXEC)`. After `fork`, the child `dup2`s its end onto fd 3 (which clears `CLOEXEC` on fd 3), closes all other descriptors above 3 (`close_range` where available, otherwise a `/proc/self/fd` sweep), then calls `exec`.
- A child therefore starts with exactly fds 0, 1, 2 and 3, and opens its own sensor, socket and file descriptors afterwards. The supervisor closes its end of the pair when it reaps the child.
- The control channel carries the 1 Hz heartbeat (RSS, counters, state) and events from child to supervisor.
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
- **Fallback log:** supervisor-owned plain text, independent of `oc_store` code. One line per event, appended with `O_APPEND`, `fdatasync`ed per line, rate-limited to 10 lines/s with a suppressed-count line, rotated at 4 MiB across at most 4 files. If writing fails the line goes to stderr. Lines carry the same provenance fields as store records, in text.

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

## 10. Open low-level review items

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

**Decisions agreed for S5 (Alan, with Claude Code) [REVIEW by Kacper in PR #52].**
1. Only count-coded flash groups are supported, provisionally, until verified controller documentation exists. Other protocols cannot always be identified from intensity alone (section 12).
2. Controller timing profiles are always supplied by the caller. No controller defaults exist in code.
3. Complete cycles that disagree cause a final rejection (CONFLICT). There is no majority vote and no "latest wins".
4. By default, two consecutive identical complete cycles are required. This is configurable (2-8) and marked [REVIEW].
5. Once an attempt has begun, any BREAK, or any change of session, instance or origin, rejects it. The pulse detector may resynchronise, but a new attempt is needed. Samples timestamped before the attempt start only feed the detector.
6. Edge timing keeps nominal and conservative bounds. Classification uses the conservative bounds, and an ambiguous value is rejected, never rounded.
7. Sampling resolution is checked twice: in the configuration (`on_min`, `gap_min` >= `min_samples` x nominal period) and at runtime (sample counts per flash and per dark gap). Aliasing that leaves no sample is a documented, test-pinned limitation.
8. Issue #51: a read-only quality view exposes existing values only (baseline, contrast, noise, saturation, continuity). No ambient-light algorithm is added. Flags are not interpreted as "too much ambient light" without measurements. The result's snapshot carries `quality_age_ns`.
9. Polarity: a larger ADC code means brighter light. This is taken from the breakout circuit and is [MEASURE].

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
- Kacper's review of PR #52. Its consumer-side assumptions about `oc_sample` include treating `IO_ERR` (status 7, itself still pending his approval) as a BREAK.
- Merging the optical tests into `make test`/`asan`/`memcheck` lands with PR #52.
- Raw Claude Code transcripts for this work are refreshed in `YL626/transcripts/` but not committed; they are committed at the next milestone.
