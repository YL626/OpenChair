# REFLECTION (Alan De Lira Martinez, YL626)

**Where Claude was the MOST reliable:** reasoning about software it could run, and about hardware
once I gave it measurements. On the host it planned in reviewable slices, wrote fail-first tests,
and found error paths I would not have looked for. Its test for a child stopped before `_exit`
hung the supervisor until `timeout` killed it at 20 s, which proved the defect before any fix
(PROMPTLOG Episode 2). On the Pi it was most useful when I pasted exact output. When the PiTFT
stayed white, I gave it the framebuffer ioctl values, my direct 153600-byte write to `/dev/fb1`,
dmesg, and the SPI connector reading `disabled`. It concluded that nothing had done the initial
mode set on `fb1`, and warned that the console mapping I may have used would draw over the UI
during the soak. Its fix made activation part of our own open path, and my cold-boot run recorded
`activate_rc=0 unblank_rc=0` (Episode 7).

**Where Claude was the LEAST reliable:** whenever the right answer depended on how the real system
behaves rather than on how the code reads. Its revised DESIGN.md draft said a failed `fsync` meant
the batch was "lost" (Episode 1). Its "about 22 % more CPU" was no larger than the measurement's
own tick uncertainty (Episode 5). The host suite passed every UI test against a memfd framebuffer
while the real panel was white. Host tests showed that our logic was consistent. They could not
show that the Pi, the driver or the timing would behave the way the code assumed.

**A bug Claude introduced:** the soak evaluator's ordering rule. In S10.3 Claude wrote
`tools/eval/mech_e.py` (`fe3c255c`, commit `a94c42a`). It required a restarted reader's
`CHILD_READY` to be logged before its `SENSOR_VALID`. Those events arrive on two independent
control channels, the reader's own heartbeat and the hub's report, so their order is not
guaranteed. Every host test and SIMULATED rehearsal passed. It surfaced when I ran the final
release through a 12-minute LIVE rehearsal on the Pi: REHEARSAL-FAIL, with f1 INCONSISTENT on
`order_valid_before_ready`. I did not accept "just relax the check." I asked whether the order was
a real protocol guarantee, and required identity, degradation, valid-measurement and service
recovery to stay checked. Claude traced the two log points in `oc_role_supervisor.c` and
volunteered that a SIMULATED log it had seen earlier already showed the same order. The fix
(PR #63) was tooling-only and fail-first, kept the original failed verdict, and did not touch the
release binary. The soak went ahead on that diagnosis and those tests, not on a re-run verdict,
which I don't have. A second Claude bug is in Episode 3: S6 fusion skipped its range check on one
restart path while its comment called the branch "unreachable." What I took from both: passing in
simulation can just mean simulation never reached the case.

**Understanding instead of accepting.** On Nov 9 (`5ee50374`) I asked Claude to "help me do this
in a way that I will actually understand." It traced one simulated light sample (seq 7) from
`acquire_sim` through `oc_ipc_send_sample`, the hub's two validation layers and into
`oc_capture_on_sample`. That is how I learned where SIMULATED is chosen and why a failed read is
still an honest sample with a status rather than an error. Those files came from my Oct 28 M3
commits, whose sessions I can no longer find, so the trace was also how I re-checked my own code.

**Using ChatGPT as a second reviewer.** I planned with ChatGPT, gave Claude Code the resulting
prompts, and brought Claude's reports back to ChatGPT before deciding. That loop produced the
storage corrections in Episode 1, checked GitHub facts before Strategy B, and found the three
issues in my PR #32 review. The limits are just as real. Two models agreeing is not a measurement:
neither caught the evaluator's ordering assumption, and the Pi did. The PR #32 review was
ChatGPT's inspection submitted under my name, so I describe it as AI-assisted and I am not certain
it meets the human-review requirement on its own. My job was to understand, question and authorize
the work, and to make every hardware measurement myself.

**How my practice changed:** my approvals got more specific. Early prompts approved whole drafts.
By S4 they approved a slice "subject to one focused check," named the failure path to test, and
required exact reporting. For example, mutant V3 is "not deterministically verified," not
"equivalent," and a Valgrind suite with "zero reported memory errors" that exited 2 is not a pass.
For a device that has to run unattended away from my laptop, I now trust a measurement on the
target over a green host suite, and a withdrawn claim over an impressive one.
