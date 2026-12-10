# PROMPTLOG (Alan De Lira Martinez, YL626)

Eight annotated episodes from my OpenChair Claude Code sessions, from the M2 design document in
October to the LIVE Pi release on December 7. Each entry covers what I asked, what came back, and
my judgment call (accepted, revised or rejected) and why. Dates are local (Mountain). Session IDs
refer to the raw files in `YL626/transcripts/`, and `Lnnn` is a line number inside that `.jsonl`
file. Fresh-context reviewer runs are under `YL626/transcripts/<session>/subagents/`. Main commits:
`f3565b1`, `563ec44`, `88bf48f`, `48a89ae`, `91886e5`, `55d835c`, `49bb8c3`, `292f885`, `5cf15f2`,
`c901ae0`, `955d871`, `93c05cf`, `dbec8f5`, `0554279` (PR #63).

**How I worked, so the episodes are read correctly.** I used ChatGPT alongside Claude Code as a
separate planning and review assistant. Most of my longer prompts were developed with ChatGPT: we
discussed the requirement or plan, I gave Claude Code the resulting prompt, Claude explored,
implemented and tested in the repository, and I took Claude's report back to ChatGPT for a second
assessment before I approved, revised or continued. I also used ChatGPT for spec-compliance audits,
GitHub issue organization, PR review and hardware troubleshooting. Several prompts quoted below say
"ChatGPT independently checked..." because that is literally what happened. So when a correction in
these episodes came through a pasted prompt, it may have started as a ChatGPT recommendation rather
than my own independent analysis. Where I know where a point came from, I say so. My part was to
understand, evaluate and authorize the work, to decide when to stop or push back, and to run and
report every physical measurement on the Raspberry Pi. Nothing in the running product uses a model.

---

## 1. Rejected diff: Claude's DESIGN.md storage section sent back before commit on two technical points

**Prompt:** M2-01, session `37bfde3f` (Oct 23). After the architecture review I asked Claude to
draft DESIGN.md, then to revise it with "explicit proposed numerical evaluation targets wherever
possible, marking them as provisional" (L191). Claude wrote the revision to disk (`Write`, L226)
and summarized it at L256.

**What came back:** Two parts of that uncommitted diff were wrong for this project:
- **Failure semantics.** The draft said that after a failed `fsync`, `oc_store` "enters FAILED,
  counts the frames in the failed batch as lost, and reports it." A failed `fsync`/`fdatasync` does
  not prove the data is gone. Some or all of the batch may already be on the card, and calling it
  "lost" would let a later recovery disagree with what we had reported.
- **Power-loss target.** The evaluation table required ≥ 10 real power pulls alongside ≥ 1,000
  automated trials (Claude's summary at L256: "≥ 1,000 torn-write trials plus ≥ 10 real power
  pulls"). Neither problem was in the first draft (L168); both came in this revision. Ten real power pulls on our only SD card is risky, and the number would have
  read as a proof of crash consistency that a handful of cuts cannot give.

**Judgment: rejected those hunks; the rest of the diff was kept.** I copied Claude's summary out
(`/copy`, L264), reviewed it with ChatGPT, and sent back a correction prompt (L268). It required:
- a failed sync marks every not-yet-durable record **UNCERTAIN**, the store goes FAILED, it stops
  acknowledging records as durable, and recovery on the next open decides which records are valid;
- the "≥10 physical power pulls" requirement is removed, replaced by automated
  truncation/torn-write/bit-flip trials plus "a small number of controlled real power-loss
  experiments using backed-up or disposable storage";
- no claim "that one successful power-cut experiment universally proves crash consistency."

Claude's next `Write` (L290) replaced both hunks: "A failed `fsync`/`fdatasync` does not prove
records were lost..." and "(c) ≥ 3 cuts, each reported individually; supports but never proves
crash consistency." That wording is what was committed in `f3565b1` (DESIGN.md lines 75 and 104
at that commit).

This is a **documentation** diff, not a code diff, and the correction came from me and ChatGPT
reviewing Claude's output together. I am counting it as the rejected diff because Claude's
change was on disk, uncommitted, and specific hunks were sent back and rewritten before commit. No
tool call was denied in any of my preserved sessions (see the process-coverage note), so I have no
code-level rejected diff to show.

---

## 2. Supervisor slices: a concern I carried from Slice 1 became a real Slice 4 defect

**Prompt:** Session `29dcb133` (Nov 30–Dec 1), issue #16 (Mechanism E supervisor). I asked Claude
(typed myself, L59) to "break this into slices that we can work on and review bit by bit." Claude
proposed a seven-slice order and asked how to handle a reader stuck in the kernel; we approved its
KILL_PENDING idea ("do not restart a child until `waitpid` confirms termination", L208).

**What came back:** Slice 1 (`oc_spawn`, `563ec44`) passed its tests and its fresh-context review
(`29dcb133/subagents/agent-a7d44193b3e9751b6.jsonl`). When I approved it, I did not let one design
property slide (L614): "`oc_spawn` blocks while reading the exec-status pipe and has no timeout. A
child stuck before exec could therefore block the supervisor itself. Evaluate this during Slice
4/5 integration... Do not redesign Slice 1 now." Claude's report (L607) had listed "`oc_spawn`
itself has no timeout" under Limits, and the reviewer had flagged the missing `timeout` on the
spawn test targets. Neither of them drew the consequence that one stuck child could stall the whole
supervisor, and that was the part I asked to have tested.

Slice 4 introduced `oc_spawn_timed`. Its approval (L2489) carried the concern forward as one focused
check: "Inspect the remaining blocking `waitpid` path... Determine whether a child can retain control
indefinitely." Claude wrote a test first, and it went red as expected: "the test hung until `timeout`
killed it at 20 s, which is the indefinite block." A child that wrote its exec-failure record and
was then stopped before `_exit` left the supervisor stuck in a blocking `waitpid`. Two more paths
(an unreadable pipe, and after the status pipe closed) also ended in a blocking reap.

**Judgment: accepted the fix after the failing test showed the defect.** Every reap in timed mode
became deadline-aware (pidfd wait, or 10 ms polling where pidfd is unavailable). The regression
test now reaps the stopped child and returns after 301 ms against a 300 ms deadline, and a pid
that cannot be confirmed dead is handed over as KILL_PENDING instead of stalling the loop
(`88bf48f`; host tests). I kept the same standard for the rest of S4. When we revised the verification
strategy before 5D (L4504), I required the 39-mutant campaign to be reported as "37 detected, S19
equivalent, and V3 not deterministically verified. Do not classify V3 as equivalent," and the
earlier multiprocess Valgrind result as "zero reported memory errors... but one failed timing
assertion... not a passing verification of the final 5D code." The `/btw` discussion behind that
revised strategy is not in the transcript; only my resulting instruction is. That strategy is now
the standing convention in CLAUDE.md. Other S4 reviewer runs: `ab87363d9ce72abdd` (fallback log),
`af026a599941fb85f` and `a0c83c919d723306f` (control codec), `ad70e2a64199c65d3` (Slice 4),
`ae4da1637f6cef968` (Slice 5), `a7aca2e5c2bf9f999` (5D fixes), `ab9636996053bfc43` (shutdown).

---

## 3. Partner review of Kacper's PR #32 (VL6180X and `oc_position`): AI-assisted, and what it changed in my own code

**Prompt:** Before S4 started, I asked **ChatGPT** (not Claude Code) to inspect Kacper's PR #32,
explain its changes, identify outstanding concerns and recommend whether to approve it. That is why
the originating conversation is not in my Claude Code transcripts.

**What came back:** ChatGPT found three issues. I authorized it to submit them as a
CHANGES_REQUESTED review under my GitHub account (YL626, Nov 30 19:22, on PR #32):
1. `src/oc_vl6180x.c`: FACTORY mode skipped writing the offset register, so an offset from a
   `distance_probe --offset` run could silently stay in effect for the normal reader while the
   sensor stayed powered;
2. `src/oc_position.c`: OK samples with arbitrary int32 values were accepted, and `max - min` could
   overflow for extreme values;
3. `m3_demo.sh` printed the hub status but did not fail when the hub, a reader or the expected
   CAPRESULT failed.

Kacper answered with one commit per finding (`706e9f3`, `dbb2185`, `a312258`). For the offset he
chose to document rather than restore: the chip loads its factory offset only at power-on, so
setup now records `offset_origin` (NVM / INHERITED / SET / UNKNOWN). For the domain, out-of-range
OK samples now return `-EDOM`. **ChatGPT** re-reviewed the new head `2eff020`, found all three
findings addressed, and recommended software approval but physical verification "before merging."
I merged #32 on the evening of Dec 2 anyway, on the software review, and then told Claude
(`fe3c255c` L1587, two minutes after the merge) that physical VL6180X verification was "mandatory
before feature freeze" instead. Kacper's LIVE Pi evidence (#59) followed the next day.

**Where I was personally involved: the cross-boundary consequence.** My S6 fusion code
(`src/oc_fusion.c`, written by Claude in my sessions) had its own bug, and Kacper's `-EDOM` fix is
what made it show:
- **Dec 2–3, Strategy B dry runs (`08b197d2` L269).** Claude flagged a "possible defect (from reading
  the code, untested)": on the identity-changed restart path, `distance_checks` was skipped, so an
  out-of-range sample could reach `oc_position_push` on a line commented "unreachable." My approval
  carried it forward "for targeted investigation and testing."
- **Dec 6.** I asked Claude, in my own words (`7ee4c7e7` L1511): "#53 is a draft due to the
  amount of conflicts it has, review it." It corrected my premise: only two files conflicted, and
  the draft status came from the stacked local base. It also confirmed the finding (L1644). On
  the older #32 head that S6 had been tested against, the out-of-range value "would have entered
  the position window," so S6's own claim that such values are "never pushed" was already false.
  On Kacper's merged code the push fails with `-EDOM` in the "unreachable" branch; the capture
  was already rejected for the identity change, so the behaviour is safe, but the comment is
  wrong, `out_of_domain` is not counted, and no test covers it. Notes §37.1 adds that a capture
  could end with the wrong terminal reason.
- **Stage 2A A1.** We fixed it in my code, not Kacper's (`6e27e75c`, `955d871`). The domain check
  now runs on every path into the push, each sample is counted at most once, and the precedence
  of earlier rejection reasons is unchanged (host tests, SIMULATED input). A fail-first log is in
  `YL626/evidence/integration-stage2a/A1-01-failfirst-fusion.txt`. Reviewer:
  `6e27e75c/subagents/agent-aeed35d2119dca502.jsonl`.

**Judgment, and an honest limit.** I authorized the review, decided to merge on the software
findings while deferring physical verification, and directed the follow-up that found and fixed
the defect in my code that Kacper's fix exposed. The three original findings, though, came from
ChatGPT's inspection, not from my own reading of his source, and the re-review was also ChatGPT's.
§10.1 of the spec asks for a human review by the partner who did not write the code, separate from
the agent review. I am not sure this AI-assisted review fully meets that requirement on its own,
and I would rather say so than claim it. In the other direction, Kacper reviewed my PR #50 (changes requested Dec 3, approved Dec 6).
His storage-health finding was handled in `7ee4c7e7`, with ChatGPT again independently confirming
the defect before I authorized the fix.

---

## 4. Optical plan revised: a break must reject the whole attempt, and a pre-attempt sample did leak in

**Prompt:** Session `00807fa2` (Dec 1–2), issue #33 (pulse and flash-sequence detection, my
subsystem). I asked for "proposed files, API, state machine, timing assumptions, test strategy and
two-slice breakdown before implementation."

**What came back:** A reasonable two-slice plan, with one rule I did not accept. The flash
recognizer's "Anomaly or BREAK" rule "throws away the current cycle and any agreement so far, then
goes back to SEEK." Within the same capture attempt, the recognizer could re-seek after a
sequence gap or a stream-identity change and still accept a pattern later.

**Judgment: plan approved with decision 5 revised (L141).** "Once a diagnostic capture attempt
begins, a BREAK or stream identity change must reject that attempt. The lower-level pulse detector
may resynchronize, but a new capture attempt is required. Do not silently accept a capture spanning
missing samples." The other decisions are on record too: count-coded groups only, "provisionally
approved pending verified controller documentation"; conflicting complete cycles give a final
rejection; two identical cycles by default, marked [REVIEW]. Like my other approvals, this one was
developed with ChatGPT. The reasoning I hold to is the project rule that an uncertain reading
returns RETRY or MANUAL ENTRY and is never guessed.

When 5.2 was done, I approved it only after one boundary check (L766): "Verify that
`oc_flash_begin` cannot accept a pulse, dark interval or cycle boundary originating before the new
capture attempt." The check found a real bug. Samples timestamped before `t_start` but delivered
after `begin` (for example, delayed by the hub) were counted in the attempt, so pre-attempt darkness
could establish a cycle boundary. The regression failed before the fix. S5.1 is `91886e5`, S5.2 is
`55d835c`. All of this is SYNTHETIC input: no real controller timing has been validated, SHARK is
still PROPOSED, and automatic LIVE diagnosis stays disabled.

---

## 5. Evaluation claims withdrawn: a CPU difference smaller than its measurement error

**Prompt:** Session `f248c867` (Dec 2). After the S10.5 threaded-baseline comparison (`49bb8c3`)
and the S10.6 accuracy harness (`292f885`), I asked for "one fresh-context review of S10.5 and
S10.6," with CPU, RSS and private-memory accounting and the accuracy headline as named priorities.

**What came back:** The reviewer
(`f248c867/subagents/agent-ae90a50ff348e9bbd.jsonl`) found no blocker, but two of our headline
claims did not hold:
- **CPU.** "About 22 % more CPU" for the multiprocess design was unsupported. The reviewer
  showed the difference was only about 4 ticks of 0.019 % each. The corrected record (notes §34)
  puts the summed-tick uncertainty at ±0.074 % for MP (4 processes, 54 s) and ±0.019 % for the
  baseline, against a total difference of 0.074 points: no larger than the MP uncertainty alone.
- **Accuracy.** "0 false rejections" held only for seeds 370 and 371. The reviewer's run over seeds
  100–159 showed about 2 false rejections in 720 `timing_within` trials and said "I did not
  isolate it." The follow-up recorded in §34 gave the full battery (2 false rejections in 3120
  expected accepts, 0 incorrect acceptances in 5100 expected rejections, 0 unsafe outputs in 10320
  trials). It also found the cause: an effective flash-gap minimum of about 220 ms against the
  nominal 150 ms, more than the generator's 60 ms tolerance margin.

**Judgment: accepted, and the claims were withdrawn rather than the test retuned.** The CPU claim
was withdrawn in notes §32 and `tools/eval/BASELINE.md`, and `baseline_compare.py` now reports
`cpu_total_uncertainty_pct` (fail-first test). The accuracy claims are scoped to their seeds and the
ground truth was not adjusted to make the battery pass. A duplicate-result scoring hole that could
hide an unsafe line was fixed fail-first (`5cf15f2`). The limits I carry into EVALUATION.md come
from this episode: the S10.5 CPU difference is unresolved, the run was host-only, idle and 5 trials,
and the synthetic accuracy numbers are constructed software scenarios, not real-world diagnostic
accuracy.

---

## 6. Revised integration plan: the recorded acceptance gate amended to "Strategy B"

**Prompt:** Session `08b197d2` (night of Dec 2–3). On Dec 2 I had recorded a mandatory
final-integration gate whose part A said to "replay S6–S10 in dependency order" onto a clean
branch from updated main. By then S6–S10 were five stacked drafts built on a local base containing
unmerged #50, #52 and an older #32. My prompt, developed with ChatGPT, listed facts ChatGPT had
checked on GitHub and asked Claude to verify them. It then asked for a comparison of two options
we had already framed, **A** (replay) and **B** (a new branch from the S10 tip, merging updated
main into it), without touching any published branch. Strategy B was our option, not Claude's
invention.

**What came back (L269):** "The ChatGPT facts are all correct." Claude added that the real conflict
set was narrower than it looked: only the Makefile and IMPLEMENTATION_NOTES conflict, while README
and CLAUDE.md merge automatically. It also showed that the published S6 branch already contained
S4, S5 and all three local base merges, which is why #53 looked mergeable. Dry runs in a throwaway clone showed that A and B give an **identical final tree**. A meant 39
cherry-picks with new hashes, which would leave 63 hash citations in IMPLEMENTATION_NOTES and 20 in
CLAUDE.md (plus evidence and transcripts) pointing at commits not on main. B hit one Makefile
conflict and kept every hash. Claude also named a cost of B: three "local... unapproved;
development only" merges would enter main's history. It recommended against a shortcut "option C"
that would have left those merges unreviewed.

**Judgment: plan revised; I amended my own gate instead of following it.** The approval (L273,
just after midnight on Dec 3)
changed gate A to "merging updated main into a new branch from the final S10 tip," kept every other
acceptance requirement, required normal merge commits ("Create a merge commit" only, no rebase or
force-push), resolved #50 and #52 separately first, and carried the `-EDOM` restart-path suspicion
forward (Episode 3). The amendment and merge resolution are recorded in `c901ae0` (notes §36). I
count this as the plan I revised. The plan was mine and was already written into CLAUDE.md as a
gate, and the evidence changed it before anything was replayed.

---

## 7. Real-hardware debugging loop: the PiTFT stayed white while every write succeeded

**Prompt:** Session `e948409e` (Dec 7), Stage 2C, the physical PiTFT UI. I ran the build on the Pi
and pasted the raw output back (L983).

**What came back, and what I measured.** These are the steps I took on the Pi, as reported in
L983. I used ChatGPT for troubleshooting suggestions while doing them, so not every command idea
below was my own:
- **Framebuffer metadata (pass).** `pitft_probe info /dev/fb1` reported `ili9341drmfb`, 320x240,
  16 bpp RGB565 (red 11/5, green 5/6, blue 0/5), `line_length=640`, `smem_len=155648`,
  `FBLAYOUT rc=0`, and `ACCESS_OK` without sudo.
- **First draw.** `pitft_probe draw /dev/fb1 30` returned `rc=0 rows_drawn=10 writes=20`, but the
  panel stayed completely white. There was no device under `/sys/class/backlight/`.
- **Ruling out our code.** Before anyone changed OpenChair, I wrote 153600 bytes of red straight
  to `/dev/fb1` with a one-line Python `os.write`. It returned `153600` and the panel stayed white.
  The failure was therefore not in OpenChair's renderer.
- **Kernel and DRM evidence.** dmesg showed `ili9341 spi0.0: [drm] fb1: ili9341drmfb frame buffer
  device` and vc4 on `fb0`. Both connectors read `connected`, but
  `/sys/class/drm/card0-SPI-1/enabled` read `disabled` while HDMI read `enabled`. `throttled=0x0`.
- **Recovery.** After troubleshooting (`echo 0 > /sys/class/graphics/fb1/blank`, and possibly
  `con2fbmap 2 1` plus `chvt 2`), the test pattern appeared. **I did not record which command made
  the difference**, and I asked Claude not to claim one. No OpenChair source change was needed to
  get the panel drawing.
- **Buttons (pass).** `gpiomon` showed falling-then-rising edges on gpiochip0 lines 17, 22, 23 and
  27, left to right, idle high with pull-up. Mapping: UP=17, DOWN=22, ENTER=23, BACK=27,
  active-low. The integrated UI checklist then passed 9/9, still before any Claude change.

Claude's analysis (L1085): with the SPI connector disabled while writes returned 153600, "nothing
had performed the initial mode set on `fb1`. The Linux console sits on `fb0`, so it never did." It
also warned that if `con2fbmap` was the fix, the console would now be drawing on the PiTFT and
"could overwrite the UI and blank the screen during the soak." Its fix: `oc_fbdev_open` re-applies
the current mode (`FBIOPUT_VSCREENINFO` with `FB_ACTIVATE_NOW|FORCE`, as `fbset` does) and unblanks
on every hub start, logging `activate_rc`/`unblank_rc` as non-fatal. It gave me a cold-boot test with
an explicit stop condition: "If the screen stays white, send me these lines and stop."

**Judgment: accepted as an application change, confirmed only on the Pi.** To be precise about what
the loop did: Claude's change did not make the display work the first time (my manual troubleshooting
did). It made activation survive a cold boot and every hub restart without depending on whatever
I had typed. The loop with Claude was one round: my pasted evidence, its analysis and fix, then my
cold-boot confirmation. The host tests could not have caught this. They use a memfd in place of the framebuffer, and they all passed while the real
panel was white. On the released build after a cold boot, I recorded `activate_rc=0
unblank_rc=0` with the physical UI started, and after a hub SIGKILL the replacement hub
re-initialized the UI without `UI_FAIL` (L1572, notes §39.7). The raw Pi files for this
investigation are still on the Pi; the pasted outputs in `e948409e` and notes §39.2–39.3 are the
record.

---

## 8. LIVE rehearsal said REHEARSAL-FAIL: the evaluator's ordering assumption, not the application

**Prompt:** Session `e948409e` (Dec 7). Before the graded soak I ran the final release (`dbec8f5`,
BUILDINFO `dirty=0`) through a 12-minute LIVE runner rehearsal on the Pi and pasted the result
(L1572). Every check passed except `all_planned_faults`: f2 (distance crash), f3 (light hang) and f4
(hub crash) were RECOVERED, but f1 (light crash) was INCONSISTENT, reason
`order_valid_before_ready`, with `detect_ms=0.93`, `valid_ms=1182.5`, `service_ms=2130.1`. I asked
Claude to investigate `tools/eval/mech_e.py` and whether `CHILD_READY` and `SENSOR_VALID` can
legitimately arrive out of order. I also said: "Do not weaken the requirement for current-instance
identity, valid measurement recovery, observed degradation and full service restoration," and "Do
not modify application code unless the evidence establishes an actual application defect."

**What came back (L1727):** The rule was wrong, and Claude had written it. (At L1731 I accidentally
pasted that reply back as a message, and Claude did not treat the paste as approval, L1742.) `analyze_trial` required
the replacement's `CHILD_READY` to be logged before its `SENSOR_VALID`. That ordering line came
from Claude's own `Write` of `tools/eval/mech_e.py` in S10.3 (`fe3c255c` L2397, commit `a94c42a`).
The two events travel on independent control channels. `CHILD_READY` is logged when the reader's
own first READY heartbeat arrives (`src/oc_role_supervisor.c:768`). `SENSOR_VALID` is logged when
the hub reports the reader's first OK sample, after a current-instance check (`:830`). A reader can
deliver OK samples before its first heartbeat. Claude added that a SIMULATED supervisor log it had
looked at earlier in the session already showed `SENSOR_VALID ... inst=2` before `CHILD_READY ...
inst=2`.

**Judgment: approved a tooling-only fix; the release binary stayed untouched.** The ready-before-valid
rule was removed. To make up for it, a replacement must now always reach `CHILD_READY` to count as
RECOVERED (before, a never-READY replacement could pass). Detection-before-spawn, identity,
degradation, valid-measurement and service recovery were unchanged. Four new `AsyncOrdering` tests
were added; the first two failed before the fix, and afterwards 71 eval and 102 soak-tool tests
passed (`YL626/evidence/integration-stage2c/16-18`). My approval (L1746) required that the original
REHEARSAL-FAIL verdict and raw evidence be preserved, and that the isolated `memcheck-supervisor` run
on `dbec8f5` be recorded as it was: "zero reported memory errors, but the test suite exited
nonzero... Do not characterize the entire suite as passing." It exited 2 on two timing checks in
`e_replacement_startup_failures`, because the fake child missed a 500 ms grace period not scaled
for Valgrind. The hotfix merged as PR #63 (`0554279`, merge `cf7fa30`), and only the evaluator,
its tests, evidence and notes changed. **Not in my preserved evidence:** the raw f1 event lines from
the Pi and a re-evaluated rehearsal verdict. Claude requested both (Pi steps A and B), but the
transcript ends before any result. The diagnosis here therefore rests on the original failure, the
source code, the earlier SIMULATED log and the fail-first tests. The graded 48-hour soak is
still running at the time of writing; I make no claim about its result.

---

## Note on process coverage

**What the mandatory categories rest on.** The **revised plan** is Episode 6, with Episode 4 as a
second. The **rejected diff** is Episode 1, a documentation diff whose hunks were sent back before
commit. No tool call was denied in any preserved session (I searched all of them, including the
recovered subagent runs), so there is no code-level rejected diff to show. The
**real-hardware tool-output loop** is Episode 7, with Episode 8 as a second loop driven by LIVE Pi
output. The **partner review** is Episode 3, with the caveat stated there: the three findings and
the re-review came from ChatGPT working on my behalf. My own part was the decision to merge and the
follow-up that fixed my code. Whether that satisfies the human-review clause of §10.1 on its own is
for the grader to judge.

**Understanding the code, not only approving it.** On Nov 9 (`5ee50374`) I opened
`src/oc_reader_backend.c` and asked Claude to "help explain what this file does," then "help me do
this in a way that I will actually understand," tracing one simulated sample through the system.
Claude followed light sample seq 7 (value 1448 from the triangle-wave simulator): how SIM is chosen
once in `oc_reader_backend_open`, how `do_tick` sends it with `oc_ipc_send_sample` (a 28-byte
SEQPACKET datagram, `MSG_DONTWAIT`, counted as `bp_drop` on `EAGAIN`), the hub's two validation
layers in `oc_ipc_recv` and `handle_sample`, and the hand-off to `oc_capture_on_sample`. That
session contains no accept/reject decision, which is why it is not an episode, but it is the
clearest record of me working to understand code I am responsible for.

**Transcript coverage.** Preserved: `37bfde3f` (Oct 23), `5ee50374` (Nov 9), the Nov 30–Dec 7
sessions (`29dcb133`, `00807fa2`, `01f71c22`, `cbd70a98`, `fe3c255c`, `f248c867`, `08b197d2`,
`7ee4c7e7`, `6e27e75c`, `857e67c0`, `e948409e`), their 16 subagent reviewer runs, the Dec 9 export
session `bcba138d`, and this documentation session. Several were recovered on Dec 9 from my other
computer's archive and verified as byte-for-byte supersets of earlier snapshots. **Coverage gap:**
I have not found my M0 (Sep 23), M1 (Oct 10) or M3 (Oct 28) sessions on either computer I
audited, in the recovered archive or in the submission archives I checked. The M3 gap covers my
sample protocol, IPC, hub and ADS1115 reader commits (`e825006`, `820bfb5`, `d285986`, `03847ad`,
`0e85a4d`, `9589e82`), which are therefore corroborated by commits only. I did not raise
`cleanupPeriodDays` early, and the spec warns about exactly this loss.
