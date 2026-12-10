# OpenChair

OpenChair is a handheld Raspberry Pi diagnostic reader for powered wheelchairs. It watches a wheelchair controller's diagnostic LED with a light sensor, and uses a distance sensor to confirm the reader is held in place before it accepts a reading. Its own C23 code decodes the flash pattern and shows an explanation on a small screen. An unclear or unrecognized reading never produces an invented diagnosis: the device offers retry or manual code entry instead. It runs fully offline.

## What works today (M5, feature freeze)

| Function | State |
|---|---|
| Both sensors read LIVE over I2C (ADS1115 + ALS-PT19, VL6180X) | LIVE on our Pi (raw evidence in `evidence/m3/`) |
| Four supervised processes; crash and hang recovery | LIVE-REPORTED on our Pi: killed and stopped readers and a killed hub recovered; raw files still being imported |
| Storage (`oc_store`) and result history | Recovery after a process kill (LIVE) and history readback after a reboot (LIVE-REPORTED); power loss untested |
| PiTFT screen and four buttons: menu, Status, Controller, Manual lookup, History | LIVE-REPORTED on our Pi (checklist 9/9) |
| Placement check (in range, stable) from the VL6180X | LIVE readings verified; capture gating tested on SIMULATED input |
| Flash-pattern decoding and automatic diagnosis | Implemented, SYNTHETIC tests only. **Disabled for LIVE input**: no controller's flash timing is verified (`docs/controllers/shark.md`) |

`EVALUATION.md` gives the evidence class of each claim. The graded 48 h soak is running on release `dbec8f5` (PR #61); its results are pending. Later commits change documentation and evaluation tools only.

## Hardware

- Raspberry Pi 3 Model B+, 32 GB microSD, regulated 5 V / 2.5 A micro-USB supply (no battery).
- Adafruit PiTFT 2.2" 320x240 HAT Mini Kit (#2315), on a 2x20 stacking header. It uses hardware SPI (CE0/CE1) and GPIO25. Its four tactile switches are GPIO 17, 22, 23, 27.
- Adafruit ADS1115 ADC on I2C bus 1, address `0x48` (ADDR to GND), powered at **3.3 V**. Adafruit ALS-PT19 light sensor at 3.3 V, OUT to ADS1115 **A0**.
- Adafruit VL6180X time-of-flight sensor on the same I2C bus, address `0x29`, at **3.3 V**.
- Wiring (breadboard through a GPIO breakout): sensors' SDA to GPIO2 (pin 3), SCL to GPIO3 (pin 5), VIN to 3.3 V (pin 1), GND to GND.

**Safety:** Pi GPIO is 3.3 V only. Check the rails with a multimeter, and wire only with the power off.

## Clean Pi to running system

Steps 1–6 reproduce the configuration of our Pi. **They have not yet been repeated on a freshly flashed card**, and the systemd install (step 8) has never been run.

**1. OS.** Flash Raspberry Pi OS 64-bit (Debian 13 "Trixie"). Ours reports Debian 13.7, kernel 6.18.50+rpt-rpi-v8, aarch64, GCC 14.2.0. Then:

```
sudo apt update && sudo apt install -y build-essential git python3 i2c-tools gpiod
```

`python3` must be 3.9 or later: the soak tools use pidfd.

**2. Boot configuration.** Add to `/boot/firmware/config.txt`; these are the lines observed on our Pi. Then reboot.

```
dtparam=i2c_arm=on
dtoverlay=pitft22,rotate=90,drm
```

Our Pi also had `dtoverlay=nospi10`. Keep `dtparam=spi` commented out, because the PiTFT overlay owns SPI. Do **not** map the console onto the PiTFT (`con2fbmap`): it draws over the UI.

**3. User and device access.** Run OpenChair as an ordinary user that belongs to the device groups, never as root:

```
sudo adduser openchair && sudo usermod -aG i2c,gpio,video openchair
```

Log in again as `openchair`, then check:

```
ls -l /dev/i2c-1 /dev/gpiochip0 /dev/fb1; test -w /dev/i2c-1 && test -w /dev/gpiochip0 && test -w /dev/fb1 && echo ACCESS_OK
i2cdetect -y 1          # must show 29 and 48
cat /sys/class/graphics/fb1/name   # ili9341drmfb
```

**4. Build.**

```
git clone https://github.com/YL626/OpenChair.git && cd OpenChair
make release            # build/release/plain/openchair + BUILDINFO (commit, dirty=0, SHA-256)
make test               # optional: host-logic tests (passed on our Pi at commit 3a80f9a, M3; long-running)
```

**5. Bring-up probes** (read-only, a few seconds each; default device `/dev/i2c-1`):

```
make probe probe-light probe-pitft
./build/plain/distance_probe          # VL6180X readback + distances (docs/vl6180x.md)
./build/plain/light_probe             # ADS1115 raw readings (docs/light_probe.md)
./build/plain/pitft_probe info /dev/fb1    # FBLAYOUT rc=0 ... xres=320 yres=240 bpp=16
./build/plain/pitft_probe draw /dev/fb1 10 # test screen
```

The full button and display check, including how to find the button order, is in `docs/stage2c_pi.md`.

**6. Run.** The verified button mapping on our PiTFT:

```
GPIO=/dev/gpiochip0:UP=17,DOWN=22,ENTER=23,BACK=27:active-low:pull-up
mkdir -m 700 -p ~/oc/run ~/oc/log ~/oc/store
./build/release/plain/openchair --role supervisor --input live --i2c-dev /dev/i2c-1 \
    --runtime-dir ~/oc/run --log-dir ~/oc/log --store-dir ~/oc/store \
    --hb-log-ms 60000 --child-stat-ms 60000 --ui pitft --ui-fb /dev/fb1 --ui-gpio "$GPIO"
```

The other way to start it is the launcher used by the soak runner. It adds an instance lock: `cp deploy/openchair.env.example ~/oc/openchair.env`, set absolute paths and the `OC_UI*` lines, then run `deploy/openchair-run.sh ~/oc/openchair.env`.

**Stop:** Ctrl-C or `kill -TERM <supervisor pid>`. The supervisor stops the readers, then the hub, closes the store and exits 0. A second signal skips the grace period. Exit 4 means a child had to be force-killed.

**7. Check it is healthy.**

```
grep -h SYSTEM_STATE ~/oc/log/fallback.log | tail -1     # service=ok valid_l=1 valid_d=1 (target in place)
```

**8. Boot-time service (not yet tested on the Pi).**
1. Install to `/opt/openchair`.
2. Copy `deploy/openchair.env.example` to `/etc/openchair/openchair.env` and adjust it.
3. Run `sudo cp deploy/openchair.service /etc/systemd/system/ && sudo systemctl daemon-reload && sudo systemctl enable --now openchair`.

The unit runs as user `openchair` with groups `i2c gpio video`. Stop it before any soak; the shared lock refuses a second instance (exit 75).

## Using the device

- **Buttons.** UP/DOWN move the `>` marker, ENTER selects, BACK goes back. Every screen also has a `Back` item, so `--ui pitft3` works with three buttons.
- **Main menu.**
  - **Diagnose:** a position-gated automatic reading. With LIVE input it reports "Automatic reading unavailable" until a controller table with verified timing exists.
  - **Manual lookup:** choose a code from the selected table. The result screen shows `MANUAL ENTRY` and is saved. An unapproved (PROPOSED) table shows no meaning.
  - **History:** saved results, newest first, kept across restarts and reboots.
  - **Status:** light, distance and storage health, live.
  - **Controller:** choose the table (currently SHARK, PROPOSED).
- **Text fallback (no PiTFT).** `--ui cli` or `cli3` with `--ui-in KEYS_FIFO --ui-out SCREEN_FIFO`. Keys are `u/d/e/b`; the screen is printed as `SCREEN` lines. The screen consumer must be attached before start, and the key writer must keep the FIFO open (`exec 3<>keys`).

## Supervision and recovery

The supervisor starts the hub and both readers and checks them with 1 Hz heartbeats.
- A crashed child (exit, `kill -9`) is detected at once. A hung one is detected after 3 missed heartbeats.
- A failed child is restarted after a 1–30 s backoff. After 5 failures in 10 minutes it stays down, and the system reports itself degraded.
- A missing or failing sensor shows up as `SENSOR_FAIL` and `service=partial`, and on the Status screen. Manual lookup keeps working.
- A failing display makes the hub run headless (`UI_FAIL`); sensing and storage continue.
- Everything is logged to `LOG_DIR/fallback.log*` (rotates within 4 × 4 MiB). `HB_SUMMARY` heartbeats every `--hb-log-ms` record liveness, RSS and counters.

## Soak and evaluation tooling (Python 3, standard library; measures only)

| Command | Purpose |
|---|---|
| `python3 tools/soak/ocsoak.py start --env ENV --run-dir RUN --graded --workload fixed-target --expected-bytes-per-hour N --expected-rate-basis measured\|upper-bound` | 48 h 30 min graded run with 4 injected faults; `stop RUN`, `resume RUN` (`tools/soak/README.md`) |
| `make soakcheck RUN=<dir>` | Offline verdict into `RUN/derived/` (raw files never modified) |
| `python3 tools/eval/mech_e.py --flog ... --stdout ... --injections ... [--monitor ...] [--window name:from_us:to_us] --origin LIVE --out-json J --out-text T` | Recovery timelines, latency, sample accounting, resources (`tools/eval/README.md`) |
| `python3 tools/eval/mech_e_demo.py --exe build/plain/openchair --out DIR [--load-s S --load-procs N]` | Short Mechanism E run with idle and loaded windows (SIMULATED readers) |
| `make baseline-compare OUT=<new dir>` | Processes vs. threaded baseline, about 15 min (SIMULATED; `tools/eval/BASELINE.md`) |
| `make accuracy-eval OUT=<new dir> [ACC_SEED=370]` | SYNTHETIC decoder accuracy (`bench/accuracy/ACCURACY.md`) |
| `make bench-hist` | History scan and forced-sync latency over a full store |

## Development build and tests (Linux/WSL2 or the Pi)

The systems core is C23, `-std=c23 -Wall -Wextra -Werror -pedantic`; warnings fail the build.

| Target | Behavior |
|---|---|
| `make` | `build/plain/openchair` |
| `make test` | Unit, storage, multiprocess, supervisor and UI suites (SIMULATED/SYNTHETIC/fakes) |
| `make asan` | The same under ASan/UBSan in `build/asan/` |
| `make memcheck` | The plain suites under Valgrind (errors and leaks fail) |
| `make memcheck-supervisor` | Full multiprocess Valgrind run (over an hour; timing-sensitive under Valgrind) |
| `make test-<module>` / `asan-<module>` | Per-module suites: store, sample, ipc, hub, light, distance, position, optic, fusion, diag, ui, ui-mp, fusion-mp, live, capture, m3a, multiproc, roles, stress, spawn, flog, ctl, ctl-child, supervisor, recovery, lathist, baseline, accuracy. Most also have `memcheck-<module>` (not roles, stress or ctl-child) |
| `make test-evaltools`, `make test-soaktools`, `make soak-smoke` | Evaluation and soak tool tests |
| `make release` | Clean build in `build/release/` with `BUILDINFO` |
| `make clean` | Remove `build/` |
| `make run` | Not available (prints a message, exits nonzero); use step 6 |

Host tests use SIMULATED, SYNTHETIC or fake-device input and are never hardware evidence.

## Repository

```
src/, include/        C23 systems core (src/ui/: fbdev, GPIO buttons, display model)
tests/                unit, fault-injection and multiprocess suites, fakes
tools/                bring-up probes (C), tools/eval (Mechanism E), tools/soak (runner, verdict)
bench/                baseline (threaded comparison) and accuracy harness; never part of openchair
deploy/               launcher, env example, systemd unit
docs/                 IMPLEMENTATION_NOTES.md, oc_store.md, vl6180x.md, stage2c_pi.md, controllers/
evidence/, YL626/evidence/, kacperm37/evidence/   raw evidence (labelled LIVE/SIMULATED/SYNTHETIC)
YL626/, kacperm37/    per-partner PROMPTLOG.md, REFLECTION.md, raw transcripts
PROBLEM.md DESIGN.md EVALUATION.md CLAUDE.md
```

## Troubleshooting

- **PiTFT stays white.** After boot the SPI connector can be `disabled` (`/sys/class/drm/card0-SPI-1/enabled`). The hub re-applies the mode and unblanks on start; check `UI_DEVICES ... activate_rc=0 unblank_rc=0` on stdout.
- **`UI_FAIL`.** Wrong `--ui-fb` or `--ui-gpio`, or missing `video`/`gpio` group. The hub runs headless and keeps sensing.
- **Reader exits 3.** The I2C device is missing or unreadable (`ls -l /dev/i2c-1`, `i2c` group, `i2cdetect -y 1`).
- **`service=partial`.** A reader's hardware is failing (`SENSOR_FAIL` in the log). With no target in front of the VL6180X, `valid_d=0` is normal and healthy.
- **Launcher exits 75.** Another instance holds the lock (systemd or a soak).
- **Button presses missed or doubled.** Check the mapping with `pitft_probe buttons "$GPIO" 20`.

## Known limitations

- No automatic LIVE diagnosis: the only controller table is PROPOSED.
- Optical gain, rate and shroud are uncalibrated.
- The LIVE distance rate is about 6.7 samples/s.
- Mains power only.
- The systemd service and a fresh-card install are untested.
- See `EVALUATION.md` §7 and `DESIGN.md` §9.
