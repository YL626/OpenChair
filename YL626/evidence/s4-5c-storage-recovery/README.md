# S4.5C storage recovery across a hub restart (raw evidence)

**SIMULATED input on a WSL2 development host. This is not hardware evidence.** Pi measurements remain outstanding.

- **Purpose:** evidence for the Mechanism E evaluation (hub crash, recovery, re-authorization of surviving readers) and the Mechanism D evaluation (`oc_store` reopened and recovered by a replacement hub, then new writes read back).
- **Code:** commit `7d26857` (S4.5C), built with `make` into `build/plain/openchair`.
- **Run:** 2026-12-01, started 08:05Z UTC. The command is in `command.txt`; the runtime socket directory was under `build/` and was removed after the run.
- **Injected fault** (`injection.txt`): SIGKILL of the first hub process (instance 3), about 3.5 s after the start, after its first capture window.
- **Files.** All are raw and unedited: `log/fallback.log` (supervisor fallback log), `stdout.txt`, `stderr.txt`, `exit_code.txt`, and `cap/` (the oc_store directory, both streams). `SHA256SUMS` covers every raw file.
- **What the raw files show:**
  - first hub: `STORE_RECOVER trace_kept=0`, then `CAPRESULT verdict=PASS` for store seq 0-69;
  - hub crash counted for the hub only;
  - replacement hub instance 4: `STORE_RECOVER trace_kept=70` (supervisor: `RECOVERED level=storage records_kept=70`);
  - both readers re-authorized with fresh auth_seq values, same pids and instances;
  - second `CAPRESULT verdict=PASS` for store seq 70-139, read back on the same handle and after reopen;
  - supervisor exit 0, no suppressed log lines.
